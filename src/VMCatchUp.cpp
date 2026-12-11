#include "VMCatchUp.h"

#include "CallSiteFinder.h"
#include "CatchUpPolicy.h"
#include "HookDiagnostics.h"
#include "NativeClassification.h"
#include "QueueOrder.h"
#include "SlowFrameReport.h"
#include "StatsLine.h"
#include "StretchReport.h"

#include "RE/F/FunctionMessage.h"

#include <Windows.h>
#include <algorithm>
#include <format>
#include <intrin.h>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    using Clock = std::chrono::steady_clock;
    using JobList = RE::BSJobs::JobList;
    using VirtualMachine = RE::BSScript::Internal::VirtualMachine;
    using JobsFn = void(JobList*);
    using SubmitFn = void(JobList*, JobList*, std::uint64_t);

    std::uint64_t Nanoseconds(Clock::duration elapsed) noexcept
    {
        if (elapsed < Clock::duration::zero()) {
            return 0;
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    }

    // Address Library IDs (SE 1.5.97, AE 1.6.x) for the gameplay VM job and queue functions.
    constexpr auto vmUpdateJobID = REL::RelocationID(38118, 39074);
    constexpr auto skyrimVMUpdateGameID = REL::RelocationID(53115, 53926);
    constexpr auto jobScopeCtorID = REL::RelocationID(67997, 69360);
    constexpr auto jobScopeDtorID = REL::RelocationID(67998, 69361);
    constexpr auto jobsSubmitID = REL::RelocationID(67991, 69352);
    constexpr auto jobsWaitID = REL::RelocationID(67992, 69353);
    constexpr auto jobsResetID = REL::RelocationID(67994, 69355);
    constexpr auto updateBudgetSettingID = REL::RelocationID(510638, 383725);
    constexpr auto vmUpdateID = REL::RelocationID(98044, 104767);
    constexpr auto attemptFunctionCallID = REL::RelocationID(98130, 104853);
    constexpr auto returnFromLatentID = REL::RelocationID(98131, 104854);
    constexpr auto drainFuncQueueID = REL::RelocationID(98134, 104857);
    constexpr auto retrySuspendedID = REL::RelocationID(98135, 104858);
    constexpr auto popFuncMessageID = REL::RelocationID(98155, 104879);
    constexpr auto queueFuncCallID = REL::RelocationID(98125, 104848);
    constexpr auto prepareArgsID = REL::RelocationID(98492, 105148);
    constexpr auto codeTaskletRunID = REL::RelocationID(98520, 105176);
    constexpr auto codeTaskletResumeID = REL::RelocationID(98548, 105204);

    struct ImageRange
    {
        std::uintptr_t begin{};
        std::uintptr_t end{};

        [[nodiscard]] bool Holds(std::uintptr_t address) const noexcept { return address >= begin && address < end; }
        [[nodiscard]] bool HoldsRange(std::uintptr_t address, std::size_t size) const noexcept
        {
            return address >= begin && address <= end && size <= end - address;
        }
    };

    ImageRange ImageOf(std::uintptr_t base)
    {
        if (base == 0) {
            return {};
        }
        // PE headers: e_lfanew at +0x3C; SizeOfImage at +0x50 of the NT headers.
        const auto headers = base + *reinterpret_cast<const std::int32_t*>(base + 0x3C);
        return { base, base + *reinterpret_cast<const std::uint32_t*>(headers + 0x50) };
    }

    // Returns the code of an engine function from its start to the end of its x64 .pdata entry
    // (capped by `limit`). Empty unless `address` is where a .pdata entry begins, so a wrong ID or a
    // function without unwind data is never scanned and the hooks stay off.
    std::span<const std::uint8_t> FunctionCode(std::uintptr_t address, std::size_t limit)
    {
        const auto image = ImageOf(REL::Module::get().base());
        if (!image.Holds(address)) {
            return {};
        }
        DWORD64 imageBase = 0;
        const auto* entry = RtlLookupFunctionEntry(static_cast<DWORD64>(address), &imageBase, nullptr);
        if (!entry || static_cast<std::uintptr_t>(imageBase) + entry->BeginAddress != address) {
            return {};
        }
        const auto end = static_cast<std::uintptr_t>(imageBase) + entry->EndAddress;
        if (end <= address || end > image.end) {
            return {};
        }
        return { reinterpret_cast<const std::uint8_t*>(address), std::min<std::size_t>(end - address, limit) };
    }

    CallSiteFinder::Bounds GameBounds()
    {
        const auto image = ImageOf(REL::Module::get().base());
        return { image.begin, image.end };
    }

    // Whether `size` bytes at `address` are committed memory that may be read.
    bool Readable(std::uintptr_t address, std::size_t size)
    {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) != sizeof(info)) {
            return false;
        }
        constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0 || (info.Protect & readable) == 0) {
            return false;
        }
        const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        return address >= reinterpret_cast<std::uintptr_t>(info.BaseAddress) && size <= end - address;
    }

    // The file name of the loaded module that holds `address`; empty when none does.
    std::string ModuleName(std::uintptr_t address)
    {
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(address), &module) || !module) {
            return {};
        }
        // A full buffer means the path was cut off; mod managers make paths longer than MAX_PATH.
        std::wstring path(MAX_PATH, L'\0');
        DWORD length = 0;
        for (;;) {
            length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
            if (length == 0) {
                return {};
            }
            if (length < path.size()) {
                break;
            }
            if (path.size() >= 32768) {
                return {};
            }
            path.resize(path.size() * 2);
        }
        const std::wstring_view full(path.data(), length);
        const auto slash = full.find_last_of(L"\\/");
        const auto name = slash == std::wstring_view::npos ? full : full.substr(slash + 1);
        return SKSE::stl::utf16_to_utf8(name).value_or(std::string{});
    }

    // Names the code a redirected call leads to, for the log: a call another plugin hooked through
    // SKSE's trampoline goes to a stub outside any module, and the stub jumps into that plugin.
    // Follows at most three stubs; "another plugin" when the owner cannot be named (a hook made
    // with another library's stub, for one).
    std::string HookOwner(std::uintptr_t call)
    {
        constexpr std::size_t stubBytes = 14;
        constexpr int maxStubs = 3;
        if (!Readable(call, 5) || *reinterpret_cast<const std::uint8_t*>(call) != 0xE8) {
            return "another plugin";
        }
        auto target = CallSiteFinder::CallTarget(call);
        for (int hop = 0;; ++hop) {
            if (auto name = ModuleName(target); !name.empty()) {
                return name;
            }
            if (hop == maxStubs) {
                break;
            }
            const std::size_t size = Readable(target, stubBytes) ? stubBytes : Readable(target, 5) ? 5 : 0;
            if (size == 0) {
                break;
            }
            const auto next = HookDiagnostics::StubTarget(target, { reinterpret_cast<const std::uint8_t*>(target), size });
            if (!next) {
                break;
            }
            target = *next;
        }
        return "another plugin";
    }

    // For the log when a hook site cannot be verified: where the function is and what stands before
    // each call to the wanted target, so that a log from a runtime without a local executable shows
    // what differs from the checked ones.
    std::string DescribeSite(std::uintptr_t function, std::span<const std::uint8_t> code, std::uintptr_t target)
    {
        constexpr std::size_t shownCalls = 4;
        constexpr std::size_t bytesBefore = 24;
        const auto base = REL::Module::get().base();
        if (code.empty()) {
            return std::format("function +{:X} does not start an unwind entry inside the game", function - base);
        }
        const auto hits = CallSiteFinder::FindCallsTo(function, code, target);
        auto text = std::format("function +{:X} ({} bytes), target +{:X}, {} call(s) to it", function - base, code.size(),
            target - base, hits.size());
        const auto bytesAt = [&](std::size_t call) {
            const std::size_t start = call > bytesBefore ? call - bytesBefore : 0;
            return HookDiagnostics::HexBytes(code.subspan(start, call - start + 1), bytesBefore + 1);
        };
        for (std::size_t i = 0; i < hits.size() && i < shownCalls; ++i) {
            text += std::format("; +{:X} after [{}]", hits[i], bytesAt(hits[i]));
        }
        if (hits.empty() && code.size() >= 5) {
            // No call to the target is left: the calls that lead out of the game are the ones another
            // plugin redirected, among them most likely the wanted one. (An E8 inside another
            // instruction can show up here too; the bytes before it tell.)
            const auto image = GameBounds();
            std::size_t shown = 0;
            for (std::size_t i = 0; i + 5 <= code.size() && shown < shownCalls; ++i) {
                if (code[i] == 0xE8 && !image.Holds(CallSiteFinder::CallTargetInBuffer(function, code, i))) {
                    text += std::format("; call leaving the game at +{:X} ({}) after [{}]", i, HookOwner(function + i), bytesAt(i));
                    ++shown;
                }
            }
        }
        return text;
    }

    // The owners of those calls that no longer lead to their stock target, each named once.
    std::string HookOwners(std::initializer_list<std::pair<std::uintptr_t, std::uintptr_t>> callsAndStockTargets)
    {
        std::vector<std::string> owners;
        for (const auto& [call, stock] : callsAndStockTargets) {
            if (CallSiteFinder::CallTarget(call) == stock) {
                continue;
            }
            auto owner = HookOwner(call);
            if (std::ranges::find(owners, owner) == owners.end()) {
                owners.push_back(std::move(owner));
            }
        }
        std::string text;
        for (const auto& owner : owners) {
            text += text.empty() ? owner : ", " + owner;
        }
        return text.empty() ? std::string("another plugin") : text;
    }

    // Verifies the empty scope pair around TasksToJobs inside the "VM update" job:
    // ctor is `mov rax, rcx; ret` (48 8B C1 C3) and dtor is `ret 0` (C2 00 00) or `ret` (C3).
    bool IsEmptyJobScope(std::uintptr_t ctorAddress, std::uintptr_t dtorAddress)
    {
        const auto image = ImageOf(REL::Module::get().base());
        if (!image.HoldsRange(ctorAddress, 4) || !image.HoldsRange(dtorAddress, 3)) {
            return false;
        }
        constexpr std::array<std::uint8_t, 4> emptyCtor{ 0x48, 0x8B, 0xC1, 0xC3 };
        const auto* ctor = reinterpret_cast<const std::uint8_t*>(ctorAddress);
        const auto* dtor = reinterpret_cast<const std::uint8_t*>(dtorAddress);
        const bool dtorEmpty = dtor[0] == 0xC3 || (dtor[0] == 0xC2 && dtor[1] == 0x00 && dtor[2] == 0x00);
        return std::memcmp(ctor, emptyCtor.data(), emptyCtor.size()) == 0 && dtorEmpty;
    }

    // SkyrimVM::UpdateGame gives VirtualMachine::Update 0.9 of the 0.9 game share of
    // fUpdateBudgetMS when its event processing finishes immediately, never below 0.1 ms.
    constexpr float stockUpdateShare = 0.81f;
    constexpr float minimumUpdateMS = 0.1f;
    constexpr float maximumUpdateMS = 10.0f;
    // A loaded save runs its OnInit/OnPlayerLoadGame burst first; single calls in it took ~40 ms.
    constexpr auto settleAfterLoad = std::chrono::seconds(10);
    // A frame whose extra work overran the limit this much pauses catch-up so a burst cannot repeat it.
    constexpr double overrunFactor = 2.0;
    constexpr auto overrunPause = std::chrono::seconds(3);

    REL::Relocation<JobsFn*> originalReset;
    JobsFn* submitAddress{};
    JobsFn* waitAddress{};
    const float* updateBudgetMS{};

    std::mutex stateLock;
    CatchUpPolicy policy;
    VMCatchUp::Settings settings;
    VMCatchUp::GateFn* gameplayGate{};
    VMCatchUp::Stats stats{};
    WorkTiming::Accumulator scanWork;
    WorkTiming::Accumulator frameWork;
    Clock::time_point previousCycle{};
    // Since when RunExtraCycles has found the gate closed, in how many VM updates, and whether
    // ReportClosedGate has said so.
    Clock::time_point closedSince{};
    std::uint64_t closedUpdates{};
    bool closedReported{};
    Clock::time_point nextLog{};
    // The current stretch of extra cycles, for the lines that say when they start and stop.
    StretchReport::Tracker stretch;
    Clock::time_point settleUntil{};
    Clock::time_point pausedUntil{};
    // Written by the load message without stateLock, which the hook holds while it waits for jobs.
    std::atomic<Clock::rep> loadedAt{ 0 };
    std::atomic<std::uint64_t> loadGeneration{};
    // A loading screen clears marks, but only a save load or a new game can replace the queue.
    std::atomic<std::uint64_t> saveGameGeneration{};
    Clock::rep appliedLoad{ 0 };
    bool frozenRestoreReported{};
    std::atomic_bool cyclesAllowed{ true };
    bool installed{};

    CatchUpPolicy::LoadGenerations ReadLoadGenerations()
    {
        return { loadGeneration.load(std::memory_order_acquire), saveGameGeneration.load(std::memory_order_acquire) };
    }

    // Decides which queued script calls an extra cycle may run. Two modes:
    //
    // carried: only calls still waiting in the native queue when this frame's stock VM update
    //   finished, in queue order. A call queued during this frame's tasklets waits for the next
    //   stock update, so a script's delayed calls stay at least one frame apart. Such a call now runs
    //   after this frame's tasklets instead of in the next frame's update, so the order in which it
    //   observes other scripts' work can still differ from the stock game.
    // accelerate (experimental): also a script's next call in the same frame when every native it ran
    //   this frame left game state alone (the reviewed reads of NativeClassification.h, auto-property
    //   getters, and side-effect-free helpers) and it existed before this frame. Natives are judged both
    //   when the queue runs them and when a tasklet calls them directly. This removes the game update
    //   between two of its calls, which some scripts may depend on.
    //
    // In both modes the front of the queue is never skipped: an extra cycle starts only when the front
    // call may run, and stops when a call that may not run reaches the front. Extra cycles skip the
    // suspended-stack retry pass. Hooks only observe or act in a frame that began with the gate open
    // and the smoothed frame rate below the engage rate; otherwise they pass every call straight through.
    //
    // The rules above cover queued calls only. The tasklet half of an extra cycle is the stock
    // TasksToJobs, which runs every tasklet in vmTasks: the scripts the cycle's calls resumed, and
    // also tasklets the engine put back when they reached the per-run op limit (ID 105176 re-adds
    // the tasklet to vmTasks). Those continue one more slice in the same frame whatever their script
    // did; their next queued call still waits under the mode's rule.
    namespace Chain
    {
        using Stack = RE::BSScript::Stack;
        using Function = RE::BSScript::IFunction;
        using Message = RE::BSScript::Internal::FunctionMessage;
        using QueryPtr = RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>;
        using FunctionPtr = RE::BSTSmartPointer<Function>;
        using DispatchFn = std::uint64_t(VirtualMachine*, Stack*, const QueryPtr*, bool);
        using ReturnFn = std::uint64_t(VirtualMachine*, Stack*, std::uint64_t, std::uint64_t);
        using PrepareFn = std::uint64_t(FunctionPtr*, void*, void*, std::uint64_t);
        using AttemptFn = std::uint64_t(VirtualMachine*, Stack*, void*, bool);
        using QueueFn = std::uint64_t(VirtualMachine*, Stack*, void*);
        using PopFn = bool(VirtualMachine*, Message*);
        using RetryPassFn = void(VirtualMachine*, float, std::uint32_t*);
        using UpdateGameFn = void(RE::SkyrimVM*, float);
        using Mode = VMCatchUp::Mode;

        // Fallback byte prefixes ending in 0xE8, used only when another plugin already hooked the
        // target E8 call via SKSE trampoline (so its rel32 no longer points at the stock callee)
        // or when a host function calls the same callee multiple times (queueCallPrefix).
        using PatternByte = std::int16_t;
        constexpr PatternByte W = CallSiteFinder::kWildcard;

        // "VM update" job (SE 38118 / AE 39074): calls SkyrimVM::UpdateGame (hooked by carried only).
        constexpr std::array<PatternByte, 11> updateGamePrefix{
            0x0F, 0x57, 0xC9, 0x48, 0x8B, 0x0D, W, W, W, W, 0xE8
        };
        // Its tail (+0x50 on SE 1.5.97 and AE 1.6.1170, byte for byte apart from the call
        // displacements): the gameplay JobList in rdi, TasksToJobs through the VM's vtable (slot 0x12)
        // inside an empty scope pair, then submit(jobs, 0, 0), wait(jobs) and reset(jobs). The extra
        // cycles repeat exactly this on the list that reset receives, so the whole sequence is
        // compared, as 0.3.0 did, and not only the calls.
        constexpr std::array<PatternByte, 74> jobTailPattern{
            0x48, 0x8B, 0xF8, 0x48, 0x8B, 0xD0, 0x48, 0x8D, 0x4C, 0x24, 0x48, 0xE8, W, W, W, W,
            0x90, 0x4C, 0x8B, 0x03, 0x48, 0x8B, 0xD7, 0x48, 0x8B, 0xCB, 0x41, 0xFF, 0x90, 0x90, 0x00, 0x00,
            0x00, 0x90, 0x48, 0x8D, 0x4C, 0x24, 0x48, 0xE8, W, W, W, W, 0x45, 0x33, 0xC0, 0x33,
            0xD2, 0x48, 0x8B, 0xCF, 0xE8, W, W, W, W, 0x48, 0x8B, 0xCF, 0xE8, W, W, W,
            W, 0x48, 0x8B, 0xCF, 0xE8, W, W, W, W, 0x90
        };
        constexpr std::size_t tailScopeCtor = 0x0B;
        constexpr std::size_t tailScopeDtor = 0x27;
        constexpr std::size_t tailSubmit = 0x34;
        constexpr std::size_t tailWait = 0x3C;
        constexpr std::size_t tailReset = 0x44;
        // VirtualMachine::Update's retry pass (SE 98044 / AE 104767): RetryPass writes the count of
        // suspended entries through r8, so the instructions that set r8, xmm1 and rcx must be there.
        constexpr std::array<PatternByte, 12> retryPassPrefixSE{
            0x4C, 0x8D, 0x45, W, 0x41, 0x0F, 0x28, 0xCB, 0x49, 0x8B, 0xCF, 0xE8
        };
        constexpr std::array<PatternByte, 11> retryPassPrefixAE{
            0x4C, 0x8D, 0x45, W, 0x0F, 0x28, 0xCF, 0x48, 0x8B, 0xCE, 0xE8
        };
        // The suspended-stack retry (SE 98135 / AE 104858) calling AttemptFunctionCall.
        constexpr std::array<PatternByte, 14> retryDispatchPrefixSE{
            0x45, 0x33, 0xC9, 0x4C, 0x8D, 0x45, W, 0x48, 0x8B, 0xD7, 0x49, 0x8B, 0xCF, 0xE8
        };
        constexpr std::array<PatternByte, 15> retryDispatchPrefixAE{
            0x45, 0x33, 0xC9, 0x4C, 0x8D, 0x44, 0x24, W, 0x48, 0x8B, 0xD7, 0x48, 0x8B, 0xCE, 0xE8
        };
        // AttemptFunctionCall (SE 98130 / AE 104853): argument setup call (SE 98492 / AE 105148).
        // Identical 19-byte prefix on SE 1.5.97 and AE 1.6.1170; chains with Papyrus Tweaks NG's
        // bImproveValidateArgsLogs hook on this exact call.
        constexpr std::array<PatternByte, 20> preparePrefix{
            0x41, 0xB9, 0x00, 0x04, 0x00, 0x00, 0x4C, 0x8D, 0x45, 0x10, 0x48, 0x8D, 0x55, 0x98, 0x48, 0x8D,
            0x4C, 0x24, 0x50, 0xE8
        };
        // Tasklet callers of AttemptFunctionCall pass the calling stack in RDX:
        // - CodeTasklet::Resume (SE 98548 / AE 105204) always calls AttemptFunctionCall.
        // - CodeTasklet::Run (SE 98520 / AE 105176) inlines one direct call on AE 1.6.x, while on
        //   SE 1.5.97 it delegates through CodeTasklet::Resume instead.
        constexpr std::array<PatternByte, 20> taskletCallPrefix{
            0x45, 0x0F, 0xB6, 0xCE, 0x4C, 0x8D, 0x85, 0x00, 0x09, 0x00, 0x00, 0x48, 0x8B, 0x56, 0x10, 0x48,
            0x8B, 0x4E, 0x18, 0xE8
        };
        constexpr std::array<PatternByte, 17> resumeCallPrefix{
            0x41, 0xB1, 0x01, 0x4C, 0x8D, 0x44, 0x24, 0x50, 0x48, 0x8B, 0x51, 0x10, 0x48, 0x8B, 0x49, 0x18,
            0xE8
        };
        // Used when Settings::observeQueuedCalls is enabled (automatic for the skip rule's read-only
        // overtake, and in test builds for SetHoldChangeCalls). AttemptFunctionCall has three calls
        // to QueueFuncCall (SE 98125 / AE 104848); this 10-byte prefix uniquely selects the tasklet
        // queueing site where the resolved function sits at [rsp+0x50].
        constexpr std::array<PatternByte, 10> queueCallPrefix{
            0x4D, 0x8B, 0xC4, 0x48, 0x8B, 0xD3, 0x48, 0x8B, 0xCE, 0xE8
        };
        constexpr std::size_t resolvedFunctionOffset = 0x50;
        // Native-call drain (SE 98134 / AE 104857): two calls to PopFuncMessage (SE 98155 / AE 104879),
        // one call to AttemptFunctionCall, one call to ReturnFromLatent (SE 98131 / AE 104854).
        constexpr std::array<PatternByte, 9> popPrefix{
            0x48, 0x8D, 0x54, 0x24, 0x28, 0x48, 0x8B, 0xCE, 0xE8
        };
        constexpr std::array<PatternByte, 17> drainDispatchPrefix{
            0x45, 0x33, 0xC9, 0x4C, 0x8D, 0x44, 0x24, 0x38, 0x48, 0x8B, 0x54, 0x24, 0x30, 0x48, 0x8B, 0xCE,
            0xE8
        };
        constexpr std::array<PatternByte, 15> drainReturnPrefix{
            0x45, 0x33, 0xC9, 0x41, 0xB0, 0x01, 0x48, 0x8B, 0x54, 0x24, 0x30, 0x48, 0x8B, 0xCE, 0xE8
        };
        // The retry pass reports this sum of suspended entries before it resumes anything (identical
        // offsets on SE 1.5.97 and AE 1.6.x).
        constexpr std::size_t queueEntriesOffset = 0x810;
        constexpr std::size_t arraySizeOffset = 0x10;

        REL::Relocation<UpdateGameFn*> originalUpdateGame;
        REL::Relocation<PrepareFn*> originalPrepare;
        REL::Relocation<PopFn*> originalFirstPop;
        REL::Relocation<PopFn*> originalNextPop;
        REL::Relocation<DispatchFn*> originalDrainDispatch;
        REL::Relocation<ReturnFn*> originalDrainReturn;
        REL::Relocation<DispatchFn*> originalRetryDispatch;
        REL::Relocation<RetryPassFn*> originalRetryPass;
        REL::Relocation<AttemptFn*> originalTaskletCall;
        REL::Relocation<AttemptFn*> originalResumeCall;
        REL::Relocation<QueueFn*> originalQueueCall;
        // Set when the queue call of AttemptFunctionCall is patched (skip rule or test builds): the
        // address that call returns to, which tells its hook that AttemptFunctionCall is the caller.
        std::uintptr_t queueCallReturn{};

        Mode mode{ Mode::kCarried };

        // Every call this module patched, with the target it wrote. If another plugin later
        // rewrites one without passing through, the checks could stop seeing calls, so extra cycles
        // turn themselves off instead.
        struct Patched
        {
            std::uintptr_t call;
            std::uintptr_t target;
            const char* name;
        };
        std::vector<Patched> patched;
        // Set for the rest of the session when a patched call changed or a rule violation was seen.
        std::atomic_bool disabled{};

        // True when the previous frame ended with the gate open and the smoothed frame rate below the
        // engage rate. Only then do the hooks collect anything, and only then may this frame run
        // extra cycles.
        std::atomic_bool frameActive{};

        // Leaf lock: never held while calling into the engine. The pop hooks take it while the
        // engine holds funcQueueLock, and nothing takes funcQueueLock while holding it.
        std::mutex lock;
        // carried: scripts whose queued message was still waiting after this frame's stock update.
        // A script waits on at most one message; its entry is removed when that message runs.
        std::unordered_set<RE::VMStackID> carried;
        // accelerate: scripts that ran a state-changing native this frame, queued or direct.
        std::unordered_set<RE::VMStackID> changedThisFrame;
        // accelerate: stacks from this ID on were created during this frame. IDs only grow.
        std::atomic<RE::VMStackID> frameFirstStack{ 0 };
        // Messages an extra cycle ran although the mode's rule says they must wait. Expected zero;
        // the first one turns extra cycles off for the session.
        std::atomic<std::uint64_t> violations{};
        // Messages extra cycles dispatched (calls and returns).
        std::atomic<std::uint64_t> extraCalls{};
        // accelerate: state-changing natives called directly from tasklets while active.
        std::atomic<std::uint64_t> directChanges{};
        // Test control; see VMCatchUp::SetDirectJudgement.
        std::atomic_bool directJudgement{ true };
        // Test control; see VMCatchUp::SetExclusionList.
        std::atomic_bool exclusionList{ true };
        // Test control; see VMCatchUp::SetReadRule.
        std::atomic<VMCatchUp::ReadRule> readRule{ VMCatchUp::ReadRule::kReviewed };

        // The reviewed reads of NativeClassification.h, by implementation. Filled once by Install,
        // before any hook runs, and only read afterwards.
        ImageRange gameImage;
        // Empty unless SKSE is the version whose natives were reviewed.
        ImageRange skseImage;
        // The callback address of each entry of reviewedReads; zero for SKSE entries.
        std::array<std::uintptr_t, reviewedReads.size()> reviewedCallbacks{};
        // Whether ReportRejected has logged an entry of reviewedReads; the last three are the helper
        // classes Math, StringUtil and Debug.
        std::array<std::atomic_bool, reviewedReads.size() + 3> rejectionReported{};
        // The game's native function objects and SKSE64's keep the callback at this offset: the
        // game's registration code stores it with `mov [object+0x50], rax` (ID 55394) or through a
        // constructor that does (IDs 54821, 54822, 54833), and skse64 declares m_callback there.
        constexpr std::size_t nativeCallbackOffset = 0x50;
        // Function objects of the game that report GetIsNative() but are not native function objects
        // and hold no callback: the getter and the setter of an auto property and the stub of a
        // native that is not bound (primary vtables, SE 302644/302645/302696, AE 252795/252797/252808;
        // slot 8 of each is `mov al, 1; ret`). Nothing past their vtable pointer may be read.
        constexpr std::array<std::pair<std::uint64_t, std::uint64_t>, 3> accessorVtableIDs{ {
            { 302644, 252795 },
            { 302645, 252797 },
            { 302696, 252808 },
        } };
        std::array<std::uintptr_t, accessorVtableIDs.size()> accessorVtables{};
        // The first of them, the getter of an auto property, is a read: its Call (ID 105248) copies
        // the script variable into the stack's return value and writes nothing else of the script,
        // its type or the function object (verification/ReadList-Review.md). The VM builds a new
        // getter object for every access (ID 105232) and the setter comes from the same allocator, so
        // it is told apart by its vtable on every call, never by its address. A property with a
        // hand-written Get function is a ScriptFunction and does not come here at all.
        constexpr std::size_t propertyGetterIndex = 0;
        // Test control; see VMCatchUp::SetPropertyReads.
        std::atomic_bool propertyReads{ true };
        // Test control; see VMCatchUp::SetHoldChangeCalls.
        std::atomic_bool holdChangeCalls{ false };
        // Queued-call hook (installed for the skip rule and for test builds' SetHoldChangeCalls):
        // - pendingChangeCall: test control SetHoldChangeCalls (scripts whose queued call is a change).
        // - pendingReadCall: whitelist for read-only overtake (scripts whose queued call was proven to
        //   be a reviewed/helper/auto-property read native at QueueFuncCall). Anything not in this set
        //   (state-changing calls, unverified calls, other queue paths, latent returns) never overtakes
        //   a waiting call. Both guarded by `lock`.
        // - hasPendingQueue: fast-path flag so normal frames above EngageBelowFPS pay zero lock cost in
        //   DrainDispatch/RetryDispatch/DrainReturn/FrontState when both sets are empty.
        std::unordered_set<RE::VMStackID> pendingChangeCall;
        std::unordered_set<RE::VMStackID> pendingReadCall;
        std::atomic_bool hasPendingQueue{ false };
        constexpr std::size_t maxPendingReadEntries = 4096;
        std::atomic<std::uint64_t> changeCallHolds{};
        // The skip rule; see VMCatchUp::SetSkipBlocked, its only writer.
        std::atomic_bool skipBlocked{ false };
        std::atomic<std::uint64_t> frontSkips{};
        std::atomic<std::uint64_t> orderRebuilds{};
        // Test control; see VMCatchUp::SetCensus.
        std::atomic_bool census{ false };
        std::mutex censusLock;
        // Keyed by "class.name": function objects are not stable keys, because the accessors of auto
        // properties are created and released again and their addresses get reused.
        std::unordered_map<std::string, VMCatchUp::CensusEntry> censusCounts;
        // Census only, both guarded by `lock`: the native that marked each script this frame, and how
        // often each reason kept the call at the front of the queue waiting.
        std::unordered_map<RE::VMStackID, std::string> markedBy;
        std::unordered_map<std::string, std::uint64_t> blockerCounts;

        thread_local bool inExtraCycle{};
        thread_local std::uint64_t extraCycleLoad{};
        thread_local bool blockedInCycle{};
        // Skip rule: scripts whose waiting/non-read call this extra cycle moved behind the
        // others. `movedBehind` preserves move order for RestoreQueueOrder; `movedBehindSet`
        // keeps membership checks O(1) under funcQueueLock (pre-reserved outside that lock).
        thread_local std::vector<RE::VMStackID> movedBehind;
        thread_local std::unordered_set<RE::VMStackID> movedBehindSet;
        thread_local unsigned dispatchDepth{};
        // Set while AttemptFunctionCall holds a reference to the function; the function object may
        // be released as soon as that call returns, so only the classification is kept.
        enum class Prepared : std::uint8_t { kNone, kRead, kChange };
        thread_local Prepared prepared{ Prepared::kNone };
        // Set while a tasklet's call goes through AttemptFunctionCall on this thread.
        thread_local std::optional<RE::VMStackID> taskletStack;
        // Census only: "class.name" of the native that made `prepared` a change.
        thread_local std::string preparedBy;

        bool ExtraCycleLoadIsCurrent()
        {
            return CatchUpPolicy::SameLoadGeneration(extraCycleLoad, loadGeneration.load(std::memory_order_acquire));
        }

        void Record(std::uintptr_t call, const char* name)
        {
            patched.push_back({ call, CallSiteFinder::CallTarget(call), name });
        }

        // Returns false once any patched call no longer reaches this module.
        bool HooksIntact()
        {
            if (disabled.load(std::memory_order_relaxed)) {
                return false;
            }
            for (const auto& site : patched) {
                if (*reinterpret_cast<const std::uint8_t*>(site.call) != 0xE8 ||
                    CallSiteFinder::CallTarget(site.call) != site.target) {
                    disabled.store(true, std::memory_order_relaxed);
                    SKSE::log::warn("VM catch-up turned off: the {} call was changed by {} after installation", site.name,
                        HookOwner(site.call));
                    return false;
                }
            }
            return true;
        }

        bool Active()
        {
            return frameActive.load(std::memory_order_acquire);
        }

        // carried ---------------------------------------------------------------------------

        void RecordCarried()
        {
            // This also runs on the load-generation early return, after both locks and waiting are released.
            struct ScanTimer
            {
                Clock::time_point start{ Clock::now() };
                std::uint64_t linked{};
                std::uint64_t overflow{};

                ~ScanTimer() noexcept
                {
                    scanWork.Add(Nanoseconds(Clock::now() - start), linked, overflow);
                }
            } timing;
            const auto snapshotLoad = loadGeneration.load(std::memory_order_acquire);
            auto* vm = VirtualMachine::GetSingleton();
            std::vector<RE::VMStackID> waiting;
            if (vm) {
                RE::BSSpinLockGuard guard(vm->funcQueueLock);
                for (auto* node = vm->funcMsgQueue.head; node; node = node->next) {
                    ++timing.linked;
                    if (const auto* stack = reinterpret_cast<const Message*>(node->elem)->stack.get()) {
                        waiting.push_back(stack->stackID);
                    }
                }
                timing.overflow = vm->overflowFuncMsgs.size();
                for (const auto& message : vm->overflowFuncMsgs) {
                    if (const auto* stack = message.stack.get()) {
                        waiting.push_back(stack->stackID);
                    }
                }
            }
            const std::lock_guard guard(lock);
            // A load can reset the carried marks between taking and publishing the snapshot.
            if (!CatchUpPolicy::SameLoadGeneration(snapshotLoad, loadGeneration.load(std::memory_order_acquire))) {
                return;
            }
            carried.clear();
            carried.insert(waiting.begin(), waiting.end());
        }

        void UpdateGame(RE::SkyrimVM* skyrimVM, float budget)
        {
            originalUpdateGame(skyrimVM, budget);
            // The stock drain of this frame is over and this frame's tasklets have not run yet.
            if (Active()) {
                RecordCarried();
            }
        }

        // accelerate ------------------------------------------------------------------------

        void PrepareReviewedReads()
        {
            gameImage = ImageOf(REL::Module::get().base());
            std::size_t gameEntries = 0;
            std::size_t skseEntries = 0;
            for (std::size_t i = 0; i < reviewedReads.size(); ++i) {
                const bool game = reviewedReads[i].origin == NativeOrigin::kGame;
                if (game) {
                    // Every ID was checked present for the runtimes Plugin.cpp accepts; a missing one
                    // would end the game in CommonLibSSE-NG rather than return 0.
                    reviewedCallbacks[i] = REL::RelocationID(reviewedReads[i].seCallbackID, reviewedReads[i].aeCallbackID).address();
                    ++gameEntries;
                } else {
                    reviewedCallbacks[i] = 0;
                    ++skseEntries;
                }
            }
            for (std::size_t i = 0; i < accessorVtableIDs.size(); ++i) {
                accessorVtables[i] = REL::RelocationID(accessorVtableIDs[i].first, accessorVtableIDs[i].second).address();
            }
            const auto runtimeVersion = REL::Module::get().version();
            const auto skseVersion = SKSE::GetSKSEVersion();
            const bool reviewedSKSE = runtimeVersion == SKSE::RUNTIME_SSE_1_6_1170 && IsReviewedSKSEVersion(skseVersion);
            skseImage = reviewedSKSE ?
                ImageOf(reinterpret_cast<std::uintptr_t>(REX::W32::GetModuleHandleW(L"skse64_1_6_1170.dll"))) : ImageRange{};
            if (skseImage.end != 0) {
                SKSE::log::info("VM catch-up reads: {} game natives and {} SKSE natives count as reads", gameEntries,
                    skseEntries);
            } else {
                SKSE::log::info("VM catch-up reads: {} game natives count as reads; SKSE natives (StringUtil included) do not on Skyrim {} / SKSE {:08X} (reviewed: 1.6.1170 with SKSE 2.2.6 or 2.2.8)",
                    gameEntries, runtimeVersion.string(), skseVersion);
            }
        }

        bool IsAccessor(std::uintptr_t vtable)
        {
            return std::ranges::find(accessorVtables, vtable) != accessorVtables.end();
        }

        // Math, StringUtil or Debug; `className` passed IsHelperNative.
        std::size_t HelperClass(std::string_view className)
        {
            const char first = NativeClassificationDetail::Lower(className.front());
            return first == 'm' ? 0 : first == 's' ? 1 : 2;
        }

        // A native with a listed name whose implementation is not the reviewed one counts as a
        // change, and every script that calls it waits for the next frame. That costs catch-up
        // effect without any other sign outside a test build's census, so the log says it: once per
        // reviewed native, and once per helper class with the first function it happened to.
        void ReportRejected(std::size_t slot, std::string_view className, std::string_view name, const char* reason)
        {
            auto& reported = rejectionReported[slot];
            if (reported.load(std::memory_order_relaxed) || reported.exchange(true, std::memory_order_relaxed)) {
                return;
            }
            SKSE::log::warn("VM catch-up reads: {}.{} counts as a change, because {}{}", className, name, reason,
                slot < reviewedReads.size() ? "" : " (further functions of this class are not reported)");
        }

        // Whether this native is one of the reviewed reads: the implementation that was read, not
        // merely a native of that name. `function` reports GetIsNative().
        bool IsReviewedRead(const Function* function, std::string_view className, std::string_view name)
        {
            // Only the vtable pointer, which every function object has, is read at this point.
            const auto* object = reinterpret_cast<const std::byte*>(function);
            const auto vtable = *reinterpret_cast<const std::uintptr_t*>(object);
            if (vtable == accessorVtables[propertyGetterIndex]) {
                return propertyReads.load(std::memory_order_relaxed);
            }
            if (IsAccessor(vtable)) {
                return false;  // the setter of an auto property, or the stub of an unbound native
            }
            const bool helper = IsHelperNative(className, name);
            const auto* entry = helper ? nullptr : FindReviewedRead(className, name);
            if (!helper && !entry) {
                return false;  // most natives end here; nothing past the vtable pointer is read
            }
            // From here on the name is a listed one, so a "no" is reported (ReportRejected).
            const auto slot = entry ? static_cast<std::size_t>(entry - reviewedReads.data()) :
                reviewedReads.size() + HelperClass(className);
            const bool game = gameImage.Holds(vtable);
            const bool skse = !game && skseImage.Holds(vtable);
            if (!game && !skse) {
                // Built by another plugin: its implementation was not read, whatever it is called.
                // With SKSE not the reviewed version its own natives end here as well; Install has
                // reported that, and the two cannot be told apart. A listed game native never comes
                // from SKSE, so for those the report holds on every runtime.
                if (skseImage.end != 0 || (entry && entry->origin == NativeOrigin::kGame)) {
                    ReportRejected(slot, className, name, "another plugin registered it");
                }
                return false;
            }
            // A function object of the game (accessors excluded above) or of SKSE that carries the
            // name of a native is a native function object, 0x58 bytes with the callback at +0x50.
            const auto callback = *reinterpret_cast<const std::uintptr_t*>(object + nativeCallbackOffset);
            bool read{};
            const char* reason{};
            if (helper) {
                // Math and Debug natives are the game's; StringUtil and the bit operations of Math
                // are SKSE's (PapyrusStringUtil.cpp, PapyrusMath.cpp). The callback must lie in the
                // image that built the object: one that was pointed elsewhere was not read.
                read = game ? gameImage.Holds(callback) : skseImage.Holds(callback);
                reason = "its callback lies outside the module that registered it";
            } else if (entry->origin == NativeOrigin::kGame) {
                read = game && callback == reviewedCallbacks[slot];
                reason = game ? "its callback is not the reviewed one" : "SKSE registered it and the game's native was the one reviewed";
            } else {
                read = skse && skseImage.Holds(callback);
                reason = skse ? "its callback lies outside SKSE" : "the game registered it and SKSE's native was the one reviewed";
            }
            if (!read) {
                ReportRejected(slot, className, name, reason);
            }
            return read;
        }

        // Implementation-verified read-only native (always uses IsReviewedRead regardless of test
        // ReadRule::kNames, so the read-only overtake whitelist cannot be bypassed by name heuristics).
        bool IsVerifiedReadNative(const Function* function)
        {
            if (!function || !function->GetIsNative()) {
                return false;
            }
            const auto& name = function->GetName();
            if (name.empty()) {
                return false;
            }
            const auto& className = function->GetObjectTypeName();
            const std::string_view classView = className.empty() ? "" : className.c_str();
            return IsReviewedRead(function, classView, name.c_str());
        }

        // Caller holds lock. Keeps the lock-free fast-path flag in sync with both pending sets.
        void SyncPendingQueueFlagLocked()
        {
            hasPendingQueue.store(!pendingReadCall.empty() || !pendingChangeCall.empty(), std::memory_order_release);
        }

        bool ChangesState(const Function* function)
        {
            if (!function->GetIsNative()) {
                return false;  // a script function runs bytecode; its own native calls are judged separately
            }
            const auto& name = function->GetName();
            const auto& className = function->GetObjectTypeName();
            if (name.empty()) {
                return true;
            }
            const std::string_view classView = className.empty() ? "" : className.c_str();
            if (readRule.load(std::memory_order_relaxed) == VMCatchUp::ReadRule::kReviewed) {
                return !IsReviewedRead(function, classView, name.c_str());
            }
            return !IsSideEffectFreeNative(classView, name.c_str(), exclusionList.load(std::memory_order_relaxed));
        }

        std::string FunctionKey(const Function* function)
        {
            const auto& name = function->GetName();
            const auto& className = function->GetObjectTypeName();
            const std::string_view classView = className.empty() ? "" : className.c_str();
            const std::string_view nameView = name.empty() ? "" : name.c_str();
            std::string key;
            key.reserve(classView.size() + nameView.size() + 1);
            key.append(classView).append(1, '.').append(nameView);
            return key;
        }

        // Test control: `function` is a native that is about to run on this thread.
        void CountCensus(const Function* function)
        {
            const auto& name = function->GetName();
            const auto& className = function->GetObjectTypeName();
            const std::string_view classView = className.empty() ? "" : className.c_str();
            const std::string_view nameView = name.empty() ? "" : name.c_str();
            // The release rule's verdict on this very object, taken for every call: the same name can
            // come with another implementation later on.
            const bool read = IsReviewedRead(function, classView, nameView);
            const std::lock_guard guard(censusLock);
            auto [entry, added] = censusCounts.try_emplace(FunctionKey(function));
            if (added) {
                entry->second.className = classView;
                entry->second.name = nameView;
                entry->second.accessor = IsAccessor(*reinterpret_cast<const std::uintptr_t*>(function));
            }
            auto& counts = entry->second;
            ++(read ? counts.readVerdicts : counts.changeVerdicts);
            ++(taskletStack ? counts.direct : dispatchDepth == 0 ? counts.other : inExtraCycle ? counts.extra : counts.queued);
        }

        bool NewThisFrame(RE::VMStackID id)
        {
            // Unsigned distance keeps the comparison correct if the 32-bit counter ever wraps.
            return id - frameFirstStack.load(std::memory_order_acquire) < 0x80000000u;
        }

        // `by` (census only) names the native; the first one of the frame is kept.
        void MarkChanged(RE::VMStackID id, const std::string* by = nullptr)
        {
            const std::lock_guard guard(lock);
            changedThisFrame.insert(id);
            if (by) {
                markedBy.try_emplace(id, *by);
            }
        }

        std::uint64_t Prepare(FunctionPtr* function, void* a, void* b, std::uint64_t c)
        {
            if (function && function->get()) {
                const bool counting = census.load(std::memory_order_relaxed);
                if (counting && function->get()->GetIsNative()) {
                    CountCensus(function->get());
                }
                if (dispatchDepth > 0) {
                    // A queued call the drain or the retry pass is running on this thread.
                    if (prepared != Prepared::kChange) {
                        prepared = ChangesState(function->get()) ? Prepared::kChange : Prepared::kRead;
                        if (counting && prepared == Prepared::kChange) {
                            preparedBy = FunctionKey(function->get());
                        }
                    }
                } else if (taskletStack && Active() && directJudgement.load(std::memory_order_relaxed) &&
                           ChangesState(function->get())) {
                    // A tasklet runs this native now; its script's next queued call is kept out of this
                    // frame's extra cycles.
                    directChanges.fetch_add(1, std::memory_order_relaxed);
                    if (counting) {
                        const auto by = FunctionKey(function->get());
                        MarkChanged(*taskletStack, &by);
                    } else {
                        MarkChanged(*taskletStack);
                    }
                }
            }
            return originalPrepare(function, a, b, c);
        }

        std::uint64_t AttemptFromTasklet(AttemptFn* original, VirtualMachine* vm, Stack* stack, void* tasklet, bool fromTasklet)
        {
            const auto outer = taskletStack;
            taskletStack = stack ? std::optional<RE::VMStackID>(stack->stackID) : std::nullopt;
            const auto result = original(vm, stack, tasklet, fromTasklet);
            taskletStack = outer;
            return result;
        }

        std::uint64_t TaskletCall(VirtualMachine* vm, Stack* stack, void* tasklet, bool fromTasklet)
        {
            return AttemptFromTasklet(originalTaskletCall.get(), vm, stack, tasklet, fromTasklet);
        }

        std::uint64_t ResumeCall(VirtualMachine* vm, Stack* stack, void* tasklet, bool fromTasklet)
        {
            return AttemptFromTasklet(originalResumeCall.get(), vm, stack, tasklet, fromTasklet);
        }

        // Replaces the call with which a tasklet queues a native call. Records whether that queued
        // call is a verified read-only native (for read-only overtake under the skip rule) and, in
        // test builds, whether it is a change (for SetHoldChangeCalls).
        std::uint64_t QueueFromTasklet(VirtualMachine* vm, Stack* stack, void* query)
        {
            const bool trackHold = holdChangeCalls.load(std::memory_order_relaxed);
            const bool trackRead = skipBlocked.load(std::memory_order_relaxed) && Active();
            if (stack && (trackHold || trackRead)) {
                // The resolved function is read from AttemptFunctionCall's frame, which is only where
                // this code expects it when AttemptFunctionCall itself is the caller. If another
                // plugin's hook calls this one, the call counts as one that could not be judged.
                const auto* returnSlot = static_cast<const std::byte*>(_AddressOfReturnAddress());
                const Function* function = nullptr;
                if (*reinterpret_cast<const std::uintptr_t*>(returnSlot) == queueCallReturn) {
                    function = *reinterpret_cast<const Function* const*>(returnSlot + sizeof(std::uintptr_t) + resolvedFunctionOffset);
                }
                const bool change = trackHold ? (!function || ChangesState(function)) : false;
                const bool verifiedRead = trackRead && IsVerifiedReadNative(function);
                const std::lock_guard guard(lock);
                if (trackHold) {
                    if (change) {
                        pendingChangeCall.insert(stack->stackID);
                    } else {
                        pendingChangeCall.erase(stack->stackID);
                    }
                }
                if (trackRead) {
                    if (verifiedRead) {
                        if (pendingReadCall.size() >= maxPendingReadEntries) {
                            pendingReadCall.clear();
                        }
                        pendingReadCall.insert(stack->stackID);
                    } else {
                        pendingReadCall.erase(stack->stackID);
                    }
                }
                SyncPendingQueueFlagLocked();
            }
            return originalQueueCall(vm, stack, query);
        }

        // both ------------------------------------------------------------------------------

        // Caller holds lock. Test control: this script's queued call is itself a change.
        bool HeldCallLocked(RE::VMStackID id)
        {
            return holdChangeCalls.load(std::memory_order_relaxed) && pendingChangeCall.contains(id);
        }

        // Caller holds lock. Whether the message of this stack must wait for the next stock update.
        bool MustWaitLocked(const Stack* stack)
        {
            if (!stack) {
                return true;
            }
            if (mode == Mode::kCarried) {
                return !carried.contains(stack->stackID);
            }
            return NewThisFrame(stack->stackID) || changedThisFrame.contains(stack->stackID) || HeldCallLocked(stack->stackID);
        }

        // Caller holds lock. Builds the skip-cycle candidate for a queued message.
        QueueOrder::SkipCandidate MakeSkipCandidateLocked(const Message& message)
        {
            const auto* stack = message.stack.get();
            return {
                .isCall = message.type == Message::Type::kCall,
                .hasStack = stack != nullptr,
                .mustWait = MustWaitLocked(stack),
                .verifiedRead = stack != nullptr && pendingReadCall.contains(stack->stackID),
            };
        }

        void RecordViolation(RE::VMStackID id, const char* what)
        {
            violations.fetch_add(1, std::memory_order_relaxed);
            if (!disabled.exchange(true, std::memory_order_relaxed)) {
                SKSE::log::warn("VM catch-up turned off: an extra cycle ran a {} of stack {} that the mode's rule holds for the next frame",
                    what, id);
            }
        }

        // Called for every message an extra cycle runs (`isCall` is true for kCall, false for kReturn).
        void CheckExtraCycleMessage(const Stack* stack, bool isCall)
        {
            if (!inExtraCycle || !stack) {
                return;
            }
            extraCalls.fetch_add(1, std::memory_order_relaxed);
            bool violated = false;
            {
                const std::lock_guard guard(lock);
                // The load notification publishes its generation before resetting these marks.
                if (!ExtraCycleLoadIsCurrent()) {
                    return;
                }
                if (mode == Mode::kCarried) {
                    violated = MustWaitLocked(stack);
                    carried.erase(stack->stackID);  // its next call waits for the next frame
                } else {
                    const bool overtaking = skipBlocked.load(std::memory_order_relaxed) && !movedBehind.empty();
                    const QueueOrder::SkipCandidate candidate{
                        .isCall = isCall,
                        .hasStack = true,
                        .mustWait = MustWaitLocked(stack),
                        .verifiedRead = pendingReadCall.contains(stack->stackID),
                    };
                    violated = !QueueOrder::MayRunInSkipCycle(candidate, overtaking);
                }
            }
            if (!violated || !ExtraCycleLoadIsCurrent()) {
                return;
            }
            // The message the engine took is not the front that was judged, so the queue premise no
            // longer holds (for example another plugin working on the queue). This call cannot be
            // taken back; the pop hooks stop the cycle and no later frame starts one.
            RecordViolation(stack->stackID, isCall ? "call" : "latent return");
        }

        std::uint64_t DispatchChecked(DispatchFn* original, VirtualMachine* vm, Stack* stack, const QueryPtr* query, bool flag)
        {
            const bool overtaking = inExtraCycle && mode == Mode::kAccelerate &&
                skipBlocked.load(std::memory_order_relaxed) && !movedBehind.empty();
            CheckExtraCycleMessage(stack, true);
            if (queueCallReturn != 0 && stack && hasPendingQueue.load(std::memory_order_acquire)) {
                // This script's queued call leaves the queue now. Clear both trackers before calling
                // the original so any re-queue inside it keeps its fresh classification.
                const std::lock_guard guard(lock);
                pendingChangeCall.erase(stack->stackID);
                pendingReadCall.erase(stack->stackID);
                SyncPendingQueueFlagLocked();
            }
            if (mode != Mode::kAccelerate || !Active()) {
                return original(vm, stack, query, flag);
            }
            // Taken before the call: the stack's last reference may be released while it runs.
            const auto id = stack ? std::optional<RE::VMStackID>(stack->stackID) : std::nullopt;
            const auto outer = prepared;
            prepared = Prepared::kNone;
            ++dispatchDepth;
            const auto result = original(vm, stack, query, flag);
            --dispatchDepth;
            const auto observed = prepared;
            prepared = outer;
            // kNone means the call was re-queued before its function was prepared, so it did not run.
            if (id && observed == Prepared::kChange) {
                if (overtaking && readRule.load(std::memory_order_relaxed) == VMCatchUp::ReadRule::kReviewed) {
                    // The resolved function changed to a non-read between QueueFuncCall and PrepareArgs
                    // (e.g. runtime rebinding): stop extra cycles for the rest of the session.
                    RecordViolation(*id, "rebound non-read call");
                }
                MarkChanged(*id, census.load(std::memory_order_relaxed) ? &preparedBy : nullptr);
            }
            return result;
        }

        std::uint64_t DrainDispatch(VirtualMachine* vm, Stack* stack, const QueryPtr* query, bool flag)
        {
            return DispatchChecked(originalDrainDispatch.get(), vm, stack, query, flag);
        }

        std::uint64_t RetryDispatch(VirtualMachine* vm, Stack* stack, const QueryPtr* query, bool flag)
        {
            return DispatchChecked(originalRetryDispatch.get(), vm, stack, query, flag);
        }

        std::uint64_t DrainReturn(VirtualMachine* vm, Stack* stack, std::uint64_t a, std::uint64_t b)
        {
            CheckExtraCycleMessage(stack, false);
            if (queueCallReturn != 0 && stack && hasPendingQueue.load(std::memory_order_acquire)) {
                const std::lock_guard guard(lock);
                pendingReadCall.erase(stack->stackID);
                SyncPendingQueueFlagLocked();
            }
            return originalDrainReturn(vm, stack, a, b);
        }

        std::uint32_t ReadCount(const void* object, std::size_t offset)
        {
            return object ? *reinterpret_cast<const std::uint32_t*>(static_cast<const std::byte*>(object) + offset) : 0;
        }

        void RetryPass(VirtualMachine* vm, float budget, std::uint32_t* waiting)
        {
            if (!inExtraCycle) {
                originalRetryPass(vm, budget, waiting);
                return;
            }
            // Report the same total the stock pass reports, without resuming anything.
            RE::BSSpinLockGuard guard(vm->suspendQueueLock);
            *waiting = ReadCount(vm->stacksToSuspend, queueEntriesOffset) + ReadCount(vm->stacksToSuspendOverflow, arraySizeOffset) +
                ReadCount(vm->stacksToResume, queueEntriesOffset) + ReadCount(vm->stacksToResumeOverflow, arraySizeOffset);
        }

        // The call the next pop takes, judged by the mode's rule.
        enum class Front : std::uint8_t
        {
            kEmpty,     // nothing is queued
            kMustWait,  // the front call waits for the next stock update, and so does everything behind it
            kMayRun,
        };

        // Caller holds lock. `stack` is the script of a call that was found to wait: counts why, for
        // the test controls. One count per check that ended so (per call moved, with the skip rule).
        void CountBlockedLocked(const Stack* stack, bool overtakeRestricted = false)
        {
            if (mode != Mode::kAccelerate) {
                return;
            }
            if (!overtakeRestricted && stack && !NewThisFrame(stack->stackID) && !changedThisFrame.contains(stack->stackID)) {
                // Held by the test control alone: the call itself is a change.
                changeCallHolds.fetch_add(1, std::memory_order_relaxed);
            }
            if (!census.load(std::memory_order_relaxed)) {
                return;
            }
            std::string reason;
            if (overtakeRestricted) {
                reason = "(queued non-read call cannot overtake)";
            } else if (!stack) {
                reason = "(message without a stack)";
            } else if (NewThisFrame(stack->stackID)) {
                reason = "(script started this frame)";
            } else if (const auto by = markedBy.find(stack->stackID); by != markedBy.end()) {
                reason = by->second;
            } else if (changedThisFrame.contains(stack->stackID)) {
                reason = "(change, native not recorded)";
            } else {
                reason = "(queued change call held)";
            }
            ++blockerCounts[reason];
        }

        // The message the stock pop (ID 104879) takes next: the head of the linked queue, else the
        // last overflow entry. Caller holds funcQueueLock, as the drain does while it pops. Under that
        // lock the list pop cannot fail while the list has entries, and the stock pop takes the newest
        // overflow entry only when the list is empty.
        struct QueueFront
        {
            const Message* message;
            QueueOrder::Source source;
        };

        QueueFront PeekFront(VirtualMachine* vm)
        {
            if (vm->funcMsgQueue.head) {
                return { reinterpret_cast<const Message*>(vm->funcMsgQueue.head->elem), QueueOrder::Source::kLinked };
            }
            const auto count = vm->overflowFuncMsgs.size();
            return { count != 0 ? &vm->overflowFuncMsgs[count - 1] : nullptr, QueueOrder::Source::kOverflow };
        }

        // Caller holds funcQueueLock.
        Front FrontState(VirtualMachine* vm)
        {
            const auto* front = PeekFront(vm).message;
            if (!front) {
                if (queueCallReturn != 0 && hasPendingQueue.load(std::memory_order_acquire)) {
                    const std::lock_guard guard(lock);
                    pendingReadCall.clear();
                    SyncPendingQueueFlagLocked();
                }
                return Front::kEmpty;
            }
            const std::lock_guard guard(lock);
            const auto* stack = front->stack.get();
            if (!MustWaitLocked(stack)) {
                return Front::kMayRun;
            }
            CountBlockedLocked(stack);
            return Front::kMustWait;
        }

        void TurnOffForQueue(const char* what)
        {
            if (!disabled.exchange(true, std::memory_order_relaxed)) {
                SKSE::log::warn("VM catch-up turned off: {}", what);
            }
        }

        // Puts a message the stock pop handed out back at the end of the queue, the way the stock
        // push (ID 104848 from +0xB5) does it: the linked queue first, the overflow array when that
        // has no free node, then the waiting count the pop decremented. The profiler callback that
        // ID 104848 makes first is left out on purpose: the call was announced when it was queued.
        // Returns whether the message went to the linked queue. Caller holds funcQueueLock;
        // `message` keeps its references.
        bool PushBack(VirtualMachine* vm, Message& message)
        {
            const bool linked = vm->funcMsgQueue.Push(&message);
            if (!linked) {
                vm->overflowFuncMsgs.push_back(message);
            }
            ++vm->uiWaitingFunctionMessages;
            return linked;
        }

        bool WasMovedBehind(RE::VMStackID id)
        {
            return movedBehindSet.contains(id);
        }

        // Skip rule. Takes the front message, which must wait, and queues it again
        // behind the others. Returns false when the queue did not behave as this code takes it to; no
        // further call is moved then. Caller holds funcQueueLock.
        bool MoveFrontBehind(PopFn* original, VirtualMachine* vm, Message* scratch, RE::VMStackID id)
        {
            if (!original(vm, scratch)) {
                return false;
            }
            const auto* taken = scratch->stack.get();
            const bool expected = taken && taken->stackID == id;
            // The pop has just freed a linked queue node, so the push finds a place for the call.
            const bool linked = PushBack(vm, *scratch);
            scratch->stack.reset();
            scratch->funcQuery.reset();
            if (!expected) {
                // The pop handed out another message than the one that was looked at (for example
                // another plugin working on the queue). The message is queued again, but its place
                // cannot be restored.
                TurnOffForQueue("the queue front changed between the look and the pop");
                return false;
            }
            if (!linked) {
                TurnOffForQueue("a call taken from the linked queue could not be put back into it");
                return false;
            }
            movedBehind.push_back(id);
            movedBehindSet.insert(id);
            frontSkips.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        // Skip rule (read-only overtake): while no waiting call has been moved behind yet, the
        // front runs under the normal accelerate rule in stock order. Once a waiting call is moved
        // behind, only verified read-only native kCalls may overtake it; state-changing calls,
        // unverified calls and latent returns (kReturn) are moved behind too so their relative order
        // with the waiting call is preserved. RestoreQueueOrder puts all moved calls back in front
        // afterwards.
        //
        // A moved call goes to the end of the linked queue, in front of the overflow array. When
        // the linked queue is empty, eligible overflow entries run by stock pop order. A waiting
        // overflow entry stays there so a later linked arrival still precedes it. AnyState looks
        // at the same calls.
        bool PopSkippingBlocked(PopFn* original, VirtualMachine* vm, Message* out)
        {
            for (;;) {
                const auto [front, source] = PeekFront(vm);
                if (!front) {
                    return false;
                }
                const auto* stack = front->stack.get();
                if (!stack || WasMovedBehind(stack->stackID)) {
                    return false;  // a message that cannot be identified, or once around the queue
                }
                const bool overtaking = !movedBehind.empty();
                QueueOrder::SkipAction action;
                {
                    const std::lock_guard guard(lock);
                    const auto candidate = MakeSkipCandidateLocked(*front);
                    action = QueueOrder::DecideSkipAction(candidate, overtaking, source);
                    if (action != QueueOrder::SkipAction::kRun) {
                        CountBlockedLocked(stack, overtaking && !candidate.mustWait);
                    }
                }
                // Recheck after taking the marks lock: a load could have reset the marks while
                // the cycle was waiting for it, or between two moves in this loop.
                if (!ExtraCycleLoadIsCurrent()) {
                    return false;
                }
                if (action == QueueOrder::SkipAction::kRun) {
                    return original(vm, out);
                }
                if (action == QueueOrder::SkipAction::kStop) {
                    blockedInCycle = true;
                    return false;
                }
                if (!MoveFrontBehind(original, vm, out, stack->stackID)) {
                    return false;
                }
            }
        }

        // Takes every call out of the linked queue and puts them back in the order of
        // QueueOrder::Restored. As many nodes are free afterwards as were taken, so every call fits
        // again; the overflow array stays as it is, behind the linked queue. Caller holds
        // funcQueueLock, so no other thread sees the queue without these calls: every gameplay push
        // and the save path take that lock.
        // Scratch of RebuildLinkedQueue, which runs under funcQueueLock. The capacity is taken once
        // at Install, so a rebuild allocates there only when the linked queue holds more calls than
        // that. One extra cycle runs at a time (stateLock), so the buffers are shared.
        constexpr std::size_t rebuildCapacity = 1024;
        std::vector<Message> rebuildTaken;
        std::vector<std::uint64_t> rebuildKeys;
        std::vector<std::uint64_t> rebuildMoved;
        std::vector<std::size_t> rebuildOrder;
        std::vector<std::uint8_t> rebuildFlags;

        void ReserveRebuildScratch()
        {
            rebuildTaken.reserve(rebuildCapacity);
            rebuildKeys.reserve(rebuildCapacity);
            rebuildMoved.reserve(rebuildCapacity);
            rebuildOrder.reserve(rebuildCapacity);
            rebuildFlags.reserve(rebuildCapacity);
        }

        void RebuildLinkedQueue(VirtualMachine* vm)
        {
            constexpr std::uint64_t noStack = ~std::uint64_t{ 0 };
            rebuildTaken.clear();
            rebuildKeys.clear();
            Message scratch{};
            // Update holds frozenStacksLock across the stock drain, which holds funcQueueLock
            // across pop. A chained pop hook runs under those same two locks during a rebuild.
            while (vm->funcMsgQueue.head && originalFirstPop(vm, &scratch)) {
                const auto* stack = scratch.stack.get();
                rebuildKeys.push_back(stack ? std::uint64_t{ stack->stackID } : noStack);
                rebuildTaken.push_back(scratch);
            }
            scratch.stack.reset();
            scratch.funcQuery.reset();
            rebuildMoved.assign(movedBehind.begin(), movedBehind.end());
            QueueOrder::Restored<std::uint64_t>(rebuildKeys, rebuildMoved, rebuildOrder, rebuildFlags);
            bool linked = true;
            for (const auto index : rebuildOrder) {
                linked = PushBack(vm, rebuildTaken[index]) && linked;
            }
            // Drops the references the taken messages held; the queue holds its own again.
            rebuildTaken.clear();
            if (!linked) {
                TurnOffForQueue("the linked queue did not take back the calls that were taken from it");
            }
        }

        // After an extra cycle's update (skip rule). The cycle leaves the calls it
        // moved at the end of the linked queue. Usually they are its whole content, in their order.
        // Otherwise calls the drain never reached (it ran out of budget) stand in front of them, or
        // calls that were queued while the cycle ran (by a native it executed, or by another thread)
        // stand between them; the linked queue is then rebuilt, so that the calls that had to wait
        // keep the places they had among themselves and before everything that came later. Only the
        // calls the cycle ran have overtaken them. Save and stack dump require full freeze, and
        // Update can complete the freeze only under frozenStacksLock. Take frozenStacksLock
        // before funcQueueLock, as Update does. The loader fills the new queue under funcQueueLock,
        // so check for a save-game transition after acquiring it. Cell loads keep the same queue.
        bool RestoreQueueOrder(VirtualMachine* vm, CatchUpPolicy::LoadGenerations frameLoad)
        {
            RE::BSSpinLockGuard freezeGuard(vm->frozenStacksLock);
            RE::BSSpinLockGuard guard(vm->funcQueueLock);
            const bool completelyFrozen = vm->freezeState == VirtualMachine::FreezeState::kFrozen;
            if (!CatchUpPolicy::MayRestoreQueueOrder(completelyFrozen, frameLoad, ReadLoadGenerations())) {
                return false;
            }
            if (movedBehind.empty()) {
                return true;
            }
            bool inFront = true;
            const auto* node = vm->funcMsgQueue.head;
            for (const auto id : movedBehind) {
                const auto* stack = node ? reinterpret_cast<const Message*>(node->elem)->stack.get() : nullptr;
                if (!stack || stack->stackID != id) {
                    inFront = false;
                    break;
                }
                node = node->next;
            }
            if (!inFront) {
                RebuildLinkedQueue(vm);
                orderRebuilds.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }

        bool PopChecked(PopFn* original, VirtualMachine* vm, Message* out)
        {
            if (!inExtraCycle) {
                return original(vm, out);
            }
            // Stop at the first pop that observes the notification. A pop that passed its last
            // check can still run or move one call using the old marks.
            if (!ExtraCycleLoadIsCurrent()) {
                return false;
            }
            if (disabled.load(std::memory_order_relaxed)) {
                blockedInCycle = true;
                return false;
            }
            if (mode == Mode::kAccelerate && skipBlocked.load(std::memory_order_relaxed)) {
                return PopSkippingBlocked(original, vm, out);
            }
            if (FrontState(vm) == Front::kMustWait) {
                blockedInCycle = true;
                return false;
            }
            return ExtraCycleLoadIsCurrent() && original(vm, out);
        }

        // Skip rule (read-only overtake): whether a call may run that an extra cycle can get to,
        // matching PopSkippingBlocked exactly: the front under the normal rule, and any later call
        // of the linked queue (up to a message without a script) only if it is a verified read-only
        // native kCall. When the linked queue is empty, only the overflow entry the next pop takes.
        // Caller holds funcQueueLock.
        Front AnyState(VirtualMachine* vm)
        {
            const std::lock_guard guard(lock);
            if (!vm->funcMsgQueue.head) {
                const auto [front, source] = PeekFront(vm);
                if (!front) {
                    if (!pendingReadCall.empty()) {
                        pendingReadCall.clear();
                        SyncPendingQueueFlagLocked();
                    }
                    return Front::kEmpty;
                }
                const auto action = QueueOrder::DecideSkipAction(MakeSkipCandidateLocked(*front), false, source);
                return action == QueueOrder::SkipAction::kRun ? Front::kMayRun : Front::kMustWait;
            }
            bool overtaking = false;
            for (const auto* node = vm->funcMsgQueue.head; node; node = node->next) {
                const auto& message = *reinterpret_cast<const Message*>(node->elem);
                const auto action = QueueOrder::DecideSkipAction(MakeSkipCandidateLocked(message), overtaking,
                    QueueOrder::Source::kLinked);
                if (action == QueueOrder::SkipAction::kRun) {
                    return Front::kMayRun;
                }
                if (action == QueueOrder::SkipAction::kStop) {
                    break;
                }
                overtaking = true;
            }
            return Front::kMustWait;
        }

        Front PendingState(VirtualMachine* vm)
        {
            return mode == Mode::kAccelerate && skipBlocked.load(std::memory_order_relaxed) ? AnyState(vm) : FrontState(vm);
        }

        bool FirstPop(VirtualMachine* vm, Message* out) { return PopChecked(originalFirstPop.get(), vm, out); }
        bool NextPop(VirtualMachine* vm, Message* out) { return PopChecked(originalNextPop.get(), vm, out); }

        // Called when the gameplay VM job ends. The next stock update starts the next frame, and the
        // hooks collect during it only when `collect` is set.
        void EndFrame(bool collect)
        {
            RE::VMStackID next = 0;
            if (collect && mode == Mode::kAccelerate) {
                if (auto* vm = VirtualMachine::GetSingleton()) {
                    RE::BSSpinLockGuard guard(vm->runningStacksLock);
                    next = vm->nextStackID;
                }
            }
            {
                const std::lock_guard guard(lock);
                carried.clear();
                changedThisFrame.clear();
                markedBy.clear();
                if (!collect && !pendingReadCall.empty()) {
                    pendingReadCall.clear();
                    SyncPendingQueueFlagLocked();
                }
                frameFirstStack.store(next, std::memory_order_release);
            }
            frameActive.store(collect, std::memory_order_release);
        }

        void Reset()
        {
            const std::lock_guard guard(lock);
            carried.clear();
            changedThisFrame.clear();
            markedBy.clear();
            pendingChangeCall.clear();
            pendingReadCall.clear();
            SyncPendingQueueFlagLocked();
        }

        struct JobSites
        {
            std::uintptr_t updateGame{};
            std::uintptr_t submitCall{};
            std::uintptr_t waitCall{};
            std::uintptr_t resetCall{};
        };

        struct ResolvedSites
        {
            JobSites job{};
            std::uintptr_t firstPop{};
            std::uintptr_t nextPop{};
            std::uintptr_t drainDispatch{};
            std::uintptr_t drainReturn{};
            std::uintptr_t retryPass{};
            std::uintptr_t prepare{};
            std::uintptr_t retryDispatch{};
            // Zero when CodeTasklet::Run delegates through CodeTasklet::Resume (SE 1.5.97).
            std::uintptr_t taskletCall{};
            std::uintptr_t resumeCall{};
            std::uintptr_t queueCall{};
        };

        // A call site that another plugin had redirected before this module looked, and that plugin's
        // file name. The name is taken at once: after installation the call leads to this module.
        struct ChainedSite
        {
            const char* name;
            std::string owner;
        };

        bool ResolveUnique(std::uintptr_t function, std::span<const std::uint8_t> code, std::uintptr_t target,
            std::span<const PatternByte> prefix, const char* name, std::uintptr_t& outCall,
            std::vector<ChainedSite>& chained, CallSiteFinder::Bounds image)
        {
            const auto match = CallSiteFinder::FindUniqueCall(function, code, target, prefix, image);
            if (!match) {
                SKSE::log::warn("VM catch-up: could not locate {} call site on this runtime: {}", name,
                    DescribeSite(function, code, target));
                return false;
            }
            outCall = function + match->callOffset;
            if (match->chained) {
                chained.push_back({ name, HookOwner(outCall) });
            }
            return true;
        }

        // A call of the job tail: to the stock target, or, where `chainable`, redirected by another
        // plugin to code outside the game. `chained` notes the second case.
        bool TailCallFits(std::uintptr_t call, std::uintptr_t target, bool chainable, CallSiteFinder::Bounds image, bool& chained)
        {
            const auto actual = CallSiteFinder::CallTarget(call);
            if (actual == target) {
                return true;
            }
            if (chainable && !image.Holds(actual)) {
                chained = true;
                return true;
            }
            return false;
        }

        bool ResolveJob(Mode wanted, std::uintptr_t job, JobSites& out, std::vector<ChainedSite>& chained, CallSiteFinder::Bounds image)
        {
            const auto code = FunctionCode(job, 0x180);
            const auto scopeCtorTarget = jobScopeCtorID.address();
            const auto scopeDtorTarget = jobScopeDtorID.address();
            if (code.empty()) {
                SKSE::log::warn("VM catch-up: gameplay VM job at +{:X} does not start an unwind entry inside the game",
                    job - REL::Module::get().base());
                return false;
            }
            if (!IsEmptyJobScope(scopeCtorTarget, scopeDtorTarget)) {
                SKSE::log::warn("VM catch-up: gameplay VM job scope differs from expected empty wrapper");
                return false;
            }
            const auto tails = CallSiteFinder::FindPattern(code, jobTailPattern);
            if (tails.size() != 1 || tails[0] + jobTailPattern.size() > code.size()) {
                // The tail starts at +0x50 on the checked runtimes; the bytes from +0x40 show what
                // stands there instead.
                constexpr std::size_t dumpFrom = 0x40;
                constexpr std::size_t dumpBytes = 0x70;
                SKSE::log::warn("VM catch-up: gameplay VM job tail (TasksToJobs, submit, wait, reset) could not be verified: "
                                "job +{:X} ({} bytes), {} match(es), bytes from +{:X} [{}]",
                    job - REL::Module::get().base(), code.size(), tails.size(), dumpFrom,
                    code.size() > dumpFrom ? HookDiagnostics::HexBytes(code.subspan(dumpFrom), dumpBytes) : std::string{});
                return false;
            }
            const auto tail = job + tails[0];
            // The extra cycles call TasksToJobs without the scope, so its calls must reach the empty
            // stock functions; submit, wait and reset may lead into another plugin's hook, which the
            // extra cycles then call too.
            const auto submitTarget = jobsSubmitID.address();
            const auto waitTarget = jobsWaitID.address();
            const auto resetTarget = jobsResetID.address();
            bool tailChained = false;
            if (!TailCallFits(tail + tailScopeCtor, scopeCtorTarget, false, image, tailChained) ||
                !TailCallFits(tail + tailScopeDtor, scopeDtorTarget, false, image, tailChained) ||
                !TailCallFits(tail + tailSubmit, submitTarget, true, image, tailChained) ||
                !TailCallFits(tail + tailWait, waitTarget, true, image, tailChained) ||
                !TailCallFits(tail + tailReset, resetTarget, true, image, tailChained)) {
                SKSE::log::warn("VM catch-up: a gameplay VM job tail call leads somewhere unexpected: job +{:X}, tail [{}]",
                    job - REL::Module::get().base(), HookDiagnostics::HexBytes(code.subspan(tails[0], jobTailPattern.size()), jobTailPattern.size()));
                return false;
            }
            if (wanted == Mode::kCarried) {
                const auto update = CallSiteFinder::FindUniqueCall(job, code, skyrimVMUpdateGameID.address(), updateGamePrefix, image);
                if (!update || job + update->callOffset >= tail) {
                    SKSE::log::warn("VM catch-up: gameplay VM update call could not be located: {}",
                        DescribeSite(job, code, skyrimVMUpdateGameID.address()));
                    return false;
                }
                out.updateGame = job + update->callOffset;
                if (update->chained) {
                    chained.push_back({ "gameplay VM update", HookOwner(out.updateGame) });
                }
            }
            if (tailChained) {
                chained.push_back({ "gameplay VM job", HookOwners({ { tail + tailSubmit, submitTarget },
                                                           { tail + tailWait, waitTarget }, { tail + tailReset, resetTarget } }) });
            }
            out.submitCall = tail + tailSubmit;
            out.waitCall = tail + tailWait;
            out.resetCall = tail + tailReset;
            return true;
        }

        bool Verify(Mode wanted, bool observeQueuedCalls, ResolvedSites& sites, std::vector<ChainedSite>& chained)
        {
            const auto image = GameBounds();
            const bool se = REL::Module::IsSE();
            const auto job = vmUpdateJobID.address();
            const auto update = vmUpdateID.address();
            const auto attempt = attemptFunctionCallID.address();
            const auto drain = drainFuncQueueID.address();
            const auto retry = retrySuspendedID.address();

            if (!ResolveJob(wanted, job, sites.job, chained, image)) {
                return false;
            }

            const auto drainCode = FunctionCode(drain, 0x400);
            const auto updateCode = FunctionCode(update, 0x1000);
            const auto popTarget = popFuncMessageID.address();
            const auto pops = CallSiteFinder::FindExactCalls(drain, drainCode, popTarget, 2, popPrefix, image);
            if (!pops || pops->callOffsets.size() != 2 || pops->callOffsets[0] >= pops->callOffsets[1]) {
                SKSE::log::warn("VM catch-up: could not locate both queue pop call sites on this runtime: {}",
                    DescribeSite(drain, drainCode, popTarget));
                return false;
            }
            sites.firstPop = drain + pops->callOffsets[0];
            sites.nextPop = drain + pops->callOffsets[1];
            if (pops->chained) {
                chained.push_back({ "queue pop", HookOwners({ { sites.firstPop, popTarget }, { sites.nextPop, popTarget } }) });
            }

            const std::span<const PatternByte> retryPassPrefix = se ? std::span<const PatternByte>(retryPassPrefixSE) :
                                                                      std::span<const PatternByte>(retryPassPrefixAE);
            const bool common =
                ResolveUnique(drain, drainCode, attempt, drainDispatchPrefix, "queue dispatch", sites.drainDispatch, chained, image) &&
                ResolveUnique(drain, drainCode, returnFromLatentID.address(), drainReturnPrefix, "queue return dispatch", sites.drainReturn, chained, image) &&
                ResolveUnique(update, updateCode, retry, retryPassPrefix, "retry pass", sites.retryPass, chained, image);
            if (!common) {
                return false;
            }

            if (wanted == Mode::kCarried) {
                return true;
            }

            const auto tasklet = codeTaskletRunID.address();
            const auto resume = codeTaskletResumeID.address();
            const auto attemptCode = FunctionCode(attempt, 0x1000);
            const auto retryCode = FunctionCode(retry, 0xA00);
            const auto resumeCode = FunctionCode(resume, 0x200);
            const auto taskletCode = FunctionCode(tasklet, 0x1400);
            const std::span<const PatternByte> retryDispatchPrefix = se ? std::span<const PatternByte>(retryDispatchPrefixSE) :
                                                                          std::span<const PatternByte>(retryDispatchPrefixAE);

            if (observeQueuedCalls &&
                !ResolveUnique(attempt, attemptCode, queueFuncCallID.address(), queueCallPrefix, "tasklet queue", sites.queueCall, chained, image)) {
                return false;
            }
            if (!ResolveUnique(attempt, attemptCode, prepareArgsID.address(), preparePrefix, "argument setup", sites.prepare, chained, image) ||
                !ResolveUnique(retry, retryCode, attempt, retryDispatchPrefix, "suspended retry", sites.retryDispatch, chained, image) ||
                !ResolveUnique(resume, resumeCode, attempt, resumeCallPrefix, "tasklet resume", sites.resumeCall, chained, image)) {
                return false;
            }

            if (!se) {
                // AE 1.6.x inlines one direct AttemptFunctionCall into CodeTasklet::Run.
                if (!ResolveUnique(tasklet, taskletCode, attempt, taskletCallPrefix, "tasklet direct", sites.taskletCall, chained, image)) {
                    return false;
                }
            } else if (taskletCode.empty() || CallSiteFinder::FindCallsTo(tasklet, taskletCode, resume).size() != 1 ||
                       !CallSiteFinder::FindCallsTo(tasklet, taskletCode, attempt).empty()) {
                // SE 1.5.97: CodeTasklet::Run calls CodeTasklet::Resume once and AttemptFunctionCall
                // never, so every call a tasklet makes passes the resume hook above.
                SKSE::log::warn("VM catch-up: could not verify CodeTasklet::Run call path on this runtime: to Resume: {}; direct: {}",
                    DescribeSite(tasklet, taskletCode, resume), DescribeSite(tasklet, taskletCode, attempt));
                return false;
            } else {
                sites.taskletCall = 0;
                SKSE::log::info("VM catch-up: CodeTasklet::Run delegates through CodeTasklet::Resume; direct tasklet-call hook not needed");
            }
            return true;
        }

        void Install(Mode wanted, bool observeQueuedCalls, const ResolvedSites& sites)
        {
            mode = wanted;
            auto& trampoline = SKSE::GetTrampoline();
            if (wanted == Mode::kAccelerate) {
                PrepareReviewedReads();
            }
            if (wanted == Mode::kAccelerate && observeQueuedCalls) {
                originalQueueCall = trampoline.write_call<5>(sites.queueCall, QueueFromTasklet);
                Record(sites.queueCall, "tasklet queue");
                queueCallReturn = sites.queueCall + 5;
            }
            if (wanted == Mode::kCarried) {
                originalUpdateGame = trampoline.write_call<5>(sites.job.updateGame, UpdateGame);
                Record(sites.job.updateGame, "gameplay VM update");
            } else {
                originalPrepare = trampoline.write_call<5>(sites.prepare, Prepare);
                Record(sites.prepare, "argument setup");
                originalRetryDispatch = trampoline.write_call<5>(sites.retryDispatch, RetryDispatch);
                Record(sites.retryDispatch, "suspended retry");
                if (sites.taskletCall != 0) {
                    originalTaskletCall = trampoline.write_call<5>(sites.taskletCall, TaskletCall);
                    Record(sites.taskletCall, "tasklet direct");
                }
                originalResumeCall = trampoline.write_call<5>(sites.resumeCall, ResumeCall);
                Record(sites.resumeCall, "tasklet resume");
            }
            originalFirstPop = trampoline.write_call<5>(sites.firstPop, FirstPop);
            Record(sites.firstPop, "first queue pop");
            originalNextPop = trampoline.write_call<5>(sites.nextPop, NextPop);
            Record(sites.nextPop, "next queue pop");
            originalDrainDispatch = trampoline.write_call<5>(sites.drainDispatch, DrainDispatch);
            Record(sites.drainDispatch, "queue dispatch");
            originalDrainReturn = trampoline.write_call<5>(sites.drainReturn, DrainReturn);
            Record(sites.drainReturn, "queue return dispatch");
            originalRetryPass = trampoline.write_call<5>(sites.retryPass, RetryPass);
            Record(sites.retryPass, "retry pass");
        }
    }

    // What an extra cycle would start from.
    struct Pending
    {
        Chain::Front front;
        // Tasklets already waiting for the next TasksToJobs. Before an extra cycle these were not
        // resumed by that cycle's calls: they reached the engine's op limit in the previous batch,
        // or a latent call returned to them.
        std::uint32_t tasklets;
    };

    bool FreezeRequested(RE::SkyrimVM* skyrimVM)
    {
        const auto& data = skyrimVM->GetVMRuntimeData();
        RE::BSSpinLockGuard guard(data.frozenLock);
        // The engine writes only the low byte of this CommonLib field.
        return static_cast<std::uint8_t>(data.isFrozen) != 0;
    }

    std::uint32_t ReadStackFreezeState(VirtualMachine* vm)
    {
        RE::BSSpinLockGuard guard(vm->frozenStacksLock);
        return vm->freezeState.underlying();
    }

    std::optional<Pending> ReadPending(RE::SkyrimVM* skyrimVM, VirtualMachine* vm)
    {
        // Check the request and VM state separately so the freeze locks never nest here.
        if (FreezeRequested(skyrimVM) || ReadStackFreezeState(vm) != 0) {
            return std::nullopt;
        }
        // Gameplay and save/load serialize native-call queue operations with this lock. Load
        // teardown can still clear the tasklet count before taking it.
        RE::BSSpinLockGuard guard(vm->funcQueueLock);
        return Pending{ Chain::PendingState(vm), vm->vmTasks.size() };
    }

    // What the extra cycles of the current frame ran, kept until the frame ends so that a frame
    // whose extra work overran can say which scripts it was (MaybeReportSlowFrame). Only a reference
    // to each function object is taken while the frame runs; names are read only for a report. Both
    // vectors get their capacity once at Install and never grow, so nothing is allocated per frame.
    // Guarded by stateLock.
    using FunctionRef = RE::BSTSmartPointer<RE::BSScript::IFunction>;
    struct CycleRecord
    {
        double updateMS;
        double batchMS;
        std::uint32_t tasklets;    // waiting when the batch started
        std::size_t firstFunction;  // into frameFunctions
        std::size_t functions;      // recorded; fewer than `tasklets` once the capacity is used up
    };
    constexpr std::size_t maxRecordedFunctions = 256;
    std::vector<CycleRecord> frameCycles;
    std::vector<FunctionRef> frameFunctions;

    // The tasklets waiting for TasksToJobs, and for each the function its stack runs next (the top
    // frame). The freeze wait loop's UpdateTasklets can still consume these without funcQueueLock.
    std::uint32_t TakeWaitingTasklets(VirtualMachine* vm)
    {
        RE::BSSpinLockGuard guard(vm->funcQueueLock);
        for (const auto* tasklet : vm->vmTasks) {
            if (frameFunctions.size() == frameFunctions.capacity()) {
                break;
            }
            const auto* stack = tasklet ? tasklet->stack : nullptr;
            const auto* frame = stack ? stack->top : nullptr;
            frameFunctions.push_back(frame ? frame->owningFunction : FunctionRef{});
        }
        return vm->vmTasks.size();
    }

    // One line per extra cycle of a frame that overran: how long its Update and its tasklet batch
    // took, and which script functions the batch ran. The slow part has been the batch (a script's
    // own bytecode or a native it called directly), which no counter can attribute.
    void ReportSlowFrame()
    {
        try {
            for (std::size_t i = 0; i < frameCycles.size(); ++i) {
                const auto& cycle = frameCycles[i];
                std::vector<std::string> names;
                names.reserve(cycle.functions);
                for (std::size_t f = cycle.firstFunction; f < cycle.firstFunction + cycle.functions; ++f) {
                    const auto& function = frameFunctions[f];
                    if (!function) {
                        names.emplace_back();
                        continue;
                    }
                    const auto& type = function->GetObjectTypeName();
                    const auto& name = function->GetName();
                    names.push_back(std::format("{}.{}", type.empty() ? "?" : type.c_str(), name.empty() ? "?" : name.c_str()));
                }
                SKSE::log::info("VM catch-up slow frame: cycle {} of {}: update {:.3f} ms, {} tasklets in {:.3f} ms: {}{}", i + 1,
                    frameCycles.size(), cycle.updateMS, cycle.tasklets, cycle.batchMS, SlowFrameReport::Summarize(names, 12),
                    cycle.functions < cycle.tasklets ? std::format(" (only {} recorded)", cycle.functions) : std::string{});
            }
        } catch (...) {
            // A report line is not worth anything that could go wrong in the game's VM job.
        }
    }

    float PassBudget()
    {
        const float value = *updateBudgetMS;
        if (!std::isfinite(value) || value <= 0.0f) {
            return minimumUpdateMS;
        }
        return std::clamp(value * stockUpdateShare, minimumUpdateMS, maximumUpdateMS);
    }

    // Called with stateLock held.
    VMCatchUp::Stats TakeStats()
    {
        auto result = std::exchange(stats, {});
        result.scan = scanWork.Take();
        result.frameWork = frameWork.Take();
        return result;
    }

    // One report line from the counters since the last one; nothing when no frame was counted.
    void LogStats()
    {
        if (stats.frames == 0) {
            return;
        }
        stats.extraCalls = Chain::extraCalls.exchange(0, std::memory_order_relaxed);
        stats.frontSkips = Chain::frontSkips.exchange(0, std::memory_order_relaxed);
        stats.orderRebuilds = Chain::orderRebuilds.exchange(0, std::memory_order_relaxed);
        stats.guardViolations = Chain::violations.exchange(0, std::memory_order_relaxed);
        stats.directChanges = Chain::directChanges.exchange(0, std::memory_order_relaxed);
        stats.scan = scanWork.Take();
        stats.frameWork = frameWork.Take();
        SKSE::log::info("{}", VMCatchUp::FormatStatsLine(stats));
        stats = {};
    }

    // The time of the last counted frame, for the report period.
    Clock::time_point lastCountedFrame{};

    // The periodic report. Its period counts gameplay time: it starts with the first counted
    // frame, not at installation, and the time between two counted frames that a pause, a menu or a
    // loading screen took is added to it. Otherwise the first frame after such a gap would write a
    // line about the few frames before it (or, after a slow start, about that single frame).
    void MaybeLog(Clock::time_point now)
    {
        if (settings.logIntervalSeconds == 0) {
            return;
        }
        const auto period = std::chrono::seconds(settings.logIntervalSeconds);
        const auto last = std::exchange(lastCountedFrame, now);
        if (nextLog == Clock::time_point{}) {
            nextLog = now + period;
            return;
        }
        if (last != Clock::time_point{} && now - last > std::chrono::duration<double, std::milli>(CatchUpPolicy::maxIntervalMS)) {
            nextLog += now - last;
        }
        if (now < nextLog) {
            return;
        }
        nextLog = now + period;
        LogStats();
    }

    // The periodic report is written from frames with the gate open. A gate that stayed closed would
    // leave no line at all, and extra cycles that never run would look the same as a quiet log. So
    // one line per closed stretch says it, once the stretch has lasted a report interval. A pause, a
    // menu or a loading screen that long is normal; such a line while the game is being played is
    // not. The count of VM updates tells a stretch the game spent loading (few) from one in which
    // the VM kept running behind a closed gate.
    void ReportClosedGate(Clock::time_point now)
    {
        if (settings.logIntervalSeconds == 0) {
            return;
        }
        if (closedSince == Clock::time_point{}) {
            closedSince = now;
            closedUpdates = 0;
            closedReported = false;
        }
        ++closedUpdates;
        if (closedReported || now - closedSince < std::chrono::seconds(settings.logIntervalSeconds)) {
            return;
        }
        closedReported = true;
        SKSE::log::info("VM catch-up: the gameplay gate has been closed for {:.0f} s and {} VM updates (no save loaded yet, game "
                        "paused, or the loading or main menu open); no extra cycles run until it opens. gate_closes={}",
            std::chrono::duration<double>(now - closedSince).count(), closedUpdates, stats.gateCloses);
    }

    // One line, written at once, when extra cycles start and one when they stop (see
    // StretchReport.h). A crash late in a report period otherwise leaves no trace of whether
    // catch-up ran just before it; the logger flushes every line, so these survive the crash. The
    // start line is written before the first extra cycle of its frame runs, so a crash inside that
    // cycle still finds it in the log. Not written, nor tracked, when the periodic report is off.
    void ReportStretchStart(Clock::time_point now, double intervalMS)
    {
        if (settings.logIntervalSeconds == 0) {
            return;
        }
        const auto start = stretch.Begin(now);
        if (!start) {
            return;
        }
        try {
            if (start->first) {
                SKSE::log::info("VM catch-up: extra cycles started, the first since the game started or the last load (save, new "
                                "game or loading screen): frame {:.1f} ms, smoothed {:.1f} ms (engages above {:.1f} ms)",
                    intervalMS, policy.SmoothedMS(), policy.EngageMS());
            } else {
                SKSE::log::info("VM catch-up: extra cycles started after {:.0f} s without any: frame {:.1f} ms, smoothed {:.1f} ms "
                                "(engages above {:.1f} ms)",
                    start->quietSeconds, intervalMS, policy.SmoothedMS(), policy.EngageMS());
            }
        } catch (...) {
            // A report line is not worth anything that could go wrong in the game's VM job.
        }
    }

    void ReportStretchEnd(const std::optional<StretchReport::End>& end, bool load)
    {
        if (!end) {
            return;
        }
        try {
            if (load) {
                SKSE::log::info("VM catch-up: extra cycles stopped (a load): the last one ran {:.1f} s ago; the stretch lasted "
                                "{:.1f} s with {} cycle(s) in {} frame(s)",
                    end->sinceLastSeconds, end->lengthSeconds, end->cycles, end->frames);
            } else {
                SKSE::log::info("VM catch-up: extra cycles stopped (none for {} s): the last one ran {:.1f} s ago; the stretch "
                                "lasted {:.1f} s with {} cycle(s) in {} frame(s)",
                    StretchReport::quietGap.count(), end->sinceLastSeconds, end->lengthSeconds, end->cycles, end->frames);
            }
        } catch (...) {
            // A report line is not worth anything that could go wrong in the game's VM job.
        }
    }

    void HandleMidFrameGateClose()
    {
        ++stats.gateCloses;
        ReportClosedGate(Clock::now());
        policy.Reset();
        previousCycle = {};
    }

    // Returns whether the hooks collect during the next frame: the gate is open and the smoothed
    // frame rate is below the engage rate. Only a frame they collected in may run extra cycles, so
    // above the engage rate every hook passes its call straight through.
    bool RunExtraCycles(JobList* jobs, bool& countedFrame)
    {
        const auto frameLoad = ReadLoadGenerations();
        const std::lock_guard lock(stateLock);
        const auto now = Clock::now();
        const auto last = std::exchange(previousCycle, now);
        // Every VM update, the gate open or not, so that a stretch also ends behind a closed gate or
        // after extra cycles were turned off.
        ReportStretchEnd(stretch.Quiet(now), false);
        const bool gateOpen = gameplayGate && gameplayGate();
        if (!gateOpen || !Chain::HooksIntact()) {
            if (gateOpen) {
                closedSince = {};
                // Extra cycles are off for good (a changed hook or a rule violation): what was counted
                // until then, the violations among it, would otherwise never be written.
                if (settings.logIntervalSeconds != 0) {
                    LogStats();
                }
            } else {
                if (last != Clock::time_point{}) {
                    ++stats.gateCloses;
                }
                ReportClosedGate(now);
            }
            policy.Reset();
            previousCycle = {};
            return false;
        }
        closedSince = {};
        // The first frame after the gate opened has no interval; the policy takes zero as "none yet".
        const double intervalMS = last == Clock::time_point{} ? 0.0 :
            std::chrono::duration<double, std::milli>(now - last).count();
        // A frame the hooks did not collect in gets no extra cycles from the policy.
        const unsigned allowed = policy.BeginFrame(intervalMS, Chain::Active());
        const bool engaged = policy.Engaged();
        const bool longGap = intervalMS > CatchUpPolicy::maxIntervalMS;
        if (intervalMS <= 0.0 || longGap) {
            // No interval yet, or a pause or load rather than a gameplay frame: the policy has reset.
            if (longGap && loadedAt.load(std::memory_order_acquire) <= last.time_since_epoch().count()) {
                ++stats.longGaps;
                stats.maxGapMS = std::max(stats.maxGapMS, intervalMS);
            }
            return engaged;
        }
        ++stats.frames;
        countedFrame = true;
        stats.intervalMS += intervalMS;
        stats.maxFrameMS = std::max(stats.maxFrameMS, intervalMS);
        if (intervalMS > policy.TargetMS()) {
            ++stats.slowFrames;
        }
        if (intervalMS > policy.EngageMS()) {
            ++stats.belowEngageFrames;
        }
        if (engaged) {
            ++stats.engagedFrames;
        }
        if (const auto load = loadedAt.load(std::memory_order_acquire); load != appliedLoad) {
            appliedLoad = load;
            settleUntil = Clock::time_point(Clock::duration(load)) + settleAfterLoad;
            pausedUntil = {};
            ReportStretchEnd(stretch.Reset(now), true);
        }
        // While held after a load or paused after an overrun, no extra cycle can run anyway; turn
        // hook collection off so the burst pays zero classification/lock overhead.
        if (now < settleUntil || now < pausedUntil) {
            policy.DropCredit();
            if (engaged) {
                ++stats.heldFrames;
            }
            MaybeLog(now);
            return false;
        }
        if (allowed == 0) {
            MaybeLog(now);
            return engaged;
        }

        auto* skyrimVM = RE::SkyrimVM::GetSingleton();
        auto* vm = VirtualMachine::GetSingleton();
        if (!skyrimVM || !vm) {
            policy.DropCredit();
            return false;
        }

        auto pending = ReadPending(skyrimVM, vm);
        if (!pending) {
            policy.DropCredit();
            ++stats.frozenStops;
            MaybeLog(now);
            return false;
        }

        // An extra cycle starts only when the call at the front of the queue may run. Otherwise its
        // Update would run no call, and the cycle would only repeat the VM's housekeeping stages and
        // continue tasklets that are waiting for the next frame.
        if (pending->front != Chain::Front::kMayRun || !cyclesAllowed.load(std::memory_order_relaxed)) {
            policy.Idle();
            ++(pending->front == Chain::Front::kMustWait ? stats.blockedSkips : stats.idleStops);
            MaybeLog(now);
            return engaged;
        }

        Clock::duration reportTime{};
        const float passBudget = PassBudget();
        auto deadline = now + std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double, std::milli>(settings.maxExtraMS));
        // Releases the references to the function objects the frame's batches ran on any exit path.
        struct FrameRecordGuard
        {
            ~FrameRecordGuard() noexcept
            {
                frameCycles.clear();
                frameFunctions.clear();
            }
        } clearFrameRecords;
        unsigned ran = 0;
        bool interrupted = false;
        while (ran < allowed) {
            if (ran > 0) {
                if (Clock::now() >= deadline) {
                    ++stats.timeStops;
                    break;
                }
                // A save or load can begin while the frame is running.
                pending = ReadPending(skyrimVM, vm);
                if (!pending) {
                    policy.DropCredit();
                    ++stats.frozenStops;
                    interrupted = true;
                    break;
                }
                if (pending->front != Chain::Front::kMayRun) {
                    // Nothing queued, or the front call and every call behind it wait for the next
                    // stock update, as without the plugin.
                    policy.Idle();
                    ++(pending->front == Chain::Front::kMustWait ? stats.blockedStops : stats.idleStops);
                    break;
                }
            }
            const bool cycleGateOpen = gameplayGate();
            if (!CatchUpPolicy::MayStartExtraCycle(cycleGateOpen, frameLoad.marks, loadGeneration.load(std::memory_order_acquire))) {
                if (!cycleGateOpen) {
                    HandleMidFrameGateClose();
                } else {
                    policy.DropCredit();
                }
                if (ran == 0) {
                    MaybeLog(now);
                    return false;
                }
                interrupted = true;
                break;
            }
            if (ran > 0 && Clock::now() >= deadline) {
                ++stats.timeStops;
                break;
            }
            if (ran == 0) {
                // Keep the start line even if the first cycle crashes, without charging its write
                // time to the extra work.
                const auto reportStart = Clock::now();
                ReportStretchStart(now, intervalMS);
                reportTime = Clock::now() - reportStart;
                deadline += reportTime;
            }
            stats.leftoverTasklets += pending->tasklets;
            // The VM half of the stock job in its order: Update, TasksToJobs, submit, wait, reset.
            // SkyrimVM's timer and event queues (Utility.Wait, OnUpdate, LOS) stay once per frame.
            // Each Update stage stops after the call that uses up its share of this budget, so the
            // budget is limited to the time left. Tasklet time is bounded by the engine's per-run op limit.
            const double leftMS = std::chrono::duration<double, std::milli>(deadline - Clock::now()).count();
            const float budget = std::max(minimumUpdateMS, std::min(passBudget, static_cast<float>(leftMS)));
            const auto updateStart = Clock::now();
            Chain::extraCycleLoad = frameLoad.marks;
            Chain::inExtraCycle = true;
            Chain::blockedInCycle = false;
            Chain::movedBehind.clear();
            Chain::movedBehindSet.clear();
            // Per thread, and here rather than under funcQueueLock, where the skip rule fills them.
            if (Chain::movedBehind.capacity() < Chain::rebuildCapacity) {
                Chain::movedBehind.reserve(Chain::rebuildCapacity);
            }
            if (Chain::movedBehindSet.bucket_count() < Chain::rebuildCapacity) {
                Chain::movedBehindSet.reserve(Chain::rebuildCapacity);
            }
            vm->Update(budget);
            Chain::inExtraCycle = false;
            const bool hadMovedCalls = !Chain::movedBehind.empty();
            const bool queueRestored = Chain::RestoreQueueOrder(vm, frameLoad);
            Chain::movedBehind.clear();
            Chain::movedBehindSet.clear();
            const bool blocked = Chain::blockedInCycle;
            const auto updateEnd = Clock::now();
            const double updateMS = std::chrono::duration<double, std::milli>(updateEnd - updateStart).count();
            stats.maxUpdateMS = std::max(stats.maxUpdateMS, updateMS);
            policy.Consume();
            ++ran;
            const auto firstFunction = frameFunctions.size();
            CycleRecord record{ updateMS, 0.0, 0, firstFunction, 0 };
            const auto checkBatch = [&] {
                const bool freezeRequested = FreezeRequested(skyrimVM);
                const auto freezeState = ReadStackFreezeState(vm);
                const bool gateOpen = gameplayGate();
                return CatchUpPolicy::DecideExtraBatch(Chain::disabled.load(std::memory_order_relaxed),
                    queueRestored, gateOpen, freezeRequested, freezeState, frameLoad, ReadLoadGenerations());
            };
            // Check before looking at vmTasks and again after the snapshot may have waited for
            // funcQueueLock. This narrows the race with the freeze wait loop, which can still
            // start UpdateTasklets without funcQueueLock between the check and the handoff.
            auto batch = checkBatch();
            const auto tasklets = batch.mayRun ? TakeWaitingTasklets(vm) : 0;
            if (tasklets != 0) {
                batch = checkBatch();
            }
            if (batch.mayRun && tasklets != 0) {
                vm->TasksToJobs(*jobs);
                reinterpret_cast<SubmitFn*>(submitAddress)(jobs, nullptr, 0);
                waitAddress(jobs);
                originalReset(jobs);
                ++stats.taskletCycles;
                const double batchMS = std::chrono::duration<double, std::milli>(Clock::now() - updateEnd).count();
                if (batchMS > stats.maxBatchMS) {
                    stats.maxBatchMS = batchMS;
                    stats.slowestBatchTasklets = tasklets;
                }
                stats.maxBatchTasklets = std::max(stats.maxBatchTasklets, tasklets);
                record.batchMS = batchMS;
                record.tasklets = tasklets;
            }
            if (!batch.mayRun) {
                frameFunctions.resize(firstFunction);
            }
            record.functions = frameFunctions.size() - firstFunction;
            if (frameCycles.size() < frameCycles.capacity()) {
                frameCycles.push_back(record);
            }
            if (blocked) {
                ++stats.blockedStops;
            }
            if (!batch.mayRun) {
                // The update ran and used credit. The plugin submits no extra batch for it.
                if (batch.frozenStop) {
                    ++stats.frozenStops;
                }
                if (!queueRestored && hadMovedCalls && !std::exchange(frozenRestoreReported, true)) {
                    SKSE::log::warn("VM catch-up: queue order could not be restored because the VM froze or a save-game transition was reported");
                }
                if (batch.gateClosed) {
                    HandleMidFrameGateClose();
                } else {
                    policy.DropCredit();
                }
                interrupted = true;
                break;
            }
            if (blocked) {
                // A call that may not run in this frame reached the front; it and every call behind
                // it wait for the next stock update, as without the plugin.
                policy.Idle();
                break;
            }
            // Otherwise the next pass looks at the front again before it starts another cycle.
        }

        const auto end = Clock::now();
        const double extraMS = std::chrono::duration<double, std::milli>(end - now - reportTime).count();
        const bool paused = extraMS > settings.maxExtraMS * overrunFactor;
        if (ran > 0 && settings.logIntervalSeconds != 0) {
            stretch.Count(ran);
        }
        if (paused) {
            pausedUntil = end + overrunPause;
            policy.DropCredit();
            ++stats.overrunPauses;
            SKSE::log::info("VM catch-up paused for {} s: {} extra cycles took {:.3f} ms (limit {:.2f} ms)",
                overrunPause.count(), ran, extraMS, settings.maxExtraMS);
            ReportSlowFrame();
        }
        frameCycles.clear();
        frameFunctions.clear();
        stats.cycles += ran;
        stats.extraMS += extraMS;
        stats.maxFrameExtraMS = std::max(stats.maxFrameExtraMS, extraMS);
        if (Chain::disabled.load(std::memory_order_relaxed)) {
            // A rule violation or a queue fault turned extra cycles off in this frame. What was counted
            // goes into the log now (the next gameplay frame may never come), and the hooks stop
            // collecting at once.
            if (settings.logIntervalSeconds != 0) {
                LogStats();
            }
            return false;
        }
        MaybeLog(end);
        return engaged && !paused && !interrupted;
    }

    void ResetGameplayJobs(JobList* jobs)
    {
        originalReset(jobs);
        const auto start = Clock::now();
        bool countedFrame = false;
        const bool collect = RunExtraCycles(jobs, countedFrame);
        // Calls left in the queue run in the next stock update.
        Chain::EndFrame(collect);
        if (countedFrame) {
            // A report written in RunExtraCycles leaves this completed sample for the next report.
            frameWork.Add(Nanoseconds(Clock::now() - start));
        }
    }
}

VMCatchUp::Settings VMCatchUp::Sanitize(Settings value)
{
    const Settings defaults{};
    if (!std::isfinite(value.targetHz) || value.targetHz < CatchUpPolicy::minTargetHz ||
        value.targetHz > CatchUpPolicy::maxTargetHz) {
        value.targetHz = defaults.targetHz;
    }
    // Kept as requested; the policy uses min(engageHz, targetHz).
    if (!std::isfinite(value.engageHz) || value.engageHz < CatchUpPolicy::minTargetHz ||
        value.engageHz > CatchUpPolicy::maxTargetHz) {
        value.engageHz = defaults.engageHz;
    }
    if (value.maxPasses < 1 || value.maxPasses > CatchUpPolicy::maxPassLimit) {
        value.maxPasses = defaults.maxPasses;
    }
    if (!std::isfinite(value.maxExtraMS) || value.maxExtraMS < 0.25 || value.maxExtraMS > 8.0) {
        value.maxExtraMS = defaults.maxExtraMS;
    }
    return value;
}

bool VMCatchUp::Install(const Settings& requested, GateFn* gate)
{
    if (installed || !gate) {
        return installed;
    }
    const auto budgetAddress = updateBudgetSettingID.address();
    if (budgetAddress == 0) {
        SKSE::log::warn("VM catch-up disabled because fUpdateBudgetMS could not be resolved");
        return false;
    }
    // Extra cycles are only installed together with the queue hooks that enforce the mode's rule.
    auto sanitized = Sanitize(requested);
    const bool skipOn = sanitized.mode == Mode::kAccelerate && Chain::skipBlocked.load(std::memory_order_relaxed);
    if (skipOn) {
        sanitized.observeQueuedCalls = true;
    }
    std::vector<Chain::ChainedSite> chained;
    Chain::ResolvedSites sites{};
    if (!Chain::Verify(sanitized.mode, sanitized.observeQueuedCalls, sites, chained)) {
        SKSE::log::warn("VM catch-up disabled because the gameplay VM job or native-call queue layout could not be verified on Skyrim {}",
            REL::Module::get().version().string());
        return false;
    }
    const std::size_t hookCount = 6 + (sanitized.mode == Mode::kCarried ? 1 :
        (sites.taskletCall != 0 ? 4 : 3) + (sanitized.observeQueuedCalls ? 1 : 0));
    constexpr std::size_t bytesPerCallHook = 14;
    if (SKSE::GetTrampoline().free_size() < hookCount * bytesPerCallHook) {
        SKSE::log::warn("VM catch-up disabled because trampoline free space ({} bytes) is below required {} bytes",
            SKSE::GetTrampoline().free_size(), hookCount * bytesPerCallHook);
        return false;
    }
    {
        const std::lock_guard lock(stateLock);
        settings = sanitized;
        policy.Configure(settings.targetHz, settings.maxPasses, settings.engageHz);
        gameplayGate = gate;
        (void)TakeStats();
        previousCycle = {};
        nextLog = {};
        stretch = {};
        Chain::ReserveRebuildScratch();
        // Capacity once, so that recording a frame never allocates (see frameFunctions).
        frameCycles.reserve(CatchUpPolicy::maxPassLimit);
        frameFunctions.reserve(maxRecordedFunctions);
        // The same targets the stock job calls, so other plugins' hooks on them still run.
        submitAddress = reinterpret_cast<JobsFn*>(CallSiteFinder::CallTarget(sites.job.submitCall));
        waitAddress = reinterpret_cast<JobsFn*>(CallSiteFinder::CallTarget(sites.job.waitCall));
        updateBudgetMS = reinterpret_cast<const float*>(budgetAddress);
        Chain::Install(settings.mode, settings.observeQueuedCalls, sites);
        originalReset = SKSE::GetTrampoline().write_call<5>(sites.job.resetCall, ResetGameplayJobs);
        Chain::Record(sites.job.resetCall, "gameplay VM job reset");
        installed = true;
    }
    SKSE::log::info("Installed VM catch-up on Skyrim {}: mode={}, below {:.0f} FPS, target={:.0f} Hz, max {} extra cycles and {:.2f} ms per frame, skip waiting calls={}",
        REL::Module::get().version().string(), settings.mode == Mode::kAccelerate ? "accelerate" : "carried",
        std::min(settings.engageHz, settings.targetHz), settings.targetHz, settings.maxPasses, settings.maxExtraMS,
        skipOn ? "true (read-only overtake)" : "false");
    for (const auto& site : chained) {
        SKSE::log::info("VM catch-up: {} call was already hooked by {}; calls are passed through to it", site.name, site.owner);
    }
    return true;
}

void VMCatchUp::NotifySaveGameTransition()
{
    saveGameGeneration.fetch_add(1, std::memory_order_release);
}

void VMCatchUp::NotifyGameLoaded()
{
    // Nonzero even at the clock's epoch, so a load is never mistaken for "no load yet".
    loadedAt.store(std::max<Clock::rep>(Clock::now().time_since_epoch().count(), 1), std::memory_order_release);
    // Publish the new generation before clearing the marks that the current frame relies on.
    loadGeneration.fetch_add(1, std::memory_order_release);
    Chain::Reset();
}

bool VMCatchUp::Installed()
{
    const std::lock_guard lock(stateLock);
    return installed;
}

void VMCatchUp::SetTargetHz(double targetHz)
{
    const std::lock_guard lock(stateLock);
    auto requested = settings;
    requested.targetHz = targetHz;
    settings = Sanitize(requested);
    policy.Configure(settings.targetHz, settings.maxPasses, settings.engageHz);
}

void VMCatchUp::SetCyclesAllowed(bool allowed)
{
    cyclesAllowed.store(allowed, std::memory_order_relaxed);
}

void VMCatchUp::SetDirectJudgement(bool enabled)
{
    Chain::directJudgement.store(enabled, std::memory_order_relaxed);
}

void VMCatchUp::SetExclusionList(bool enabled)
{
    Chain::exclusionList.store(enabled, std::memory_order_relaxed);
}

void VMCatchUp::SetHoldChangeCalls(bool enabled)
{
    Chain::holdChangeCalls.store(enabled, std::memory_order_relaxed);
}

void VMCatchUp::SetReadRule(ReadRule rule)
{
    Chain::readRule.store(rule, std::memory_order_relaxed);
}

void VMCatchUp::SetPropertyReads(bool enabled)
{
    Chain::propertyReads.store(enabled, std::memory_order_relaxed);
}

void VMCatchUp::SetSkipBlocked(bool enabled)
{
    if (enabled) {
        const std::lock_guard guard(stateLock);
        if (installed && settings.mode == Mode::kAccelerate && Chain::queueCallReturn == 0) {
            SKSE::log::warn("VM catch-up: SetSkipBlocked(true) called after Install without observeQueuedCalls; "
                            "read-only overtake will not classify queued calls");
        }
    }
    Chain::skipBlocked.store(enabled, std::memory_order_relaxed);
}

void VMCatchUp::SetCensus(bool enabled)
{
    Chain::census.store(enabled, std::memory_order_relaxed);
}

std::vector<VMCatchUp::CensusEntry> VMCatchUp::TakeCensus()
{
    std::vector<CensusEntry> result;
    const std::lock_guard guard(Chain::censusLock);
    result.reserve(Chain::censusCounts.size());
    for (auto& [key, entry] : Chain::censusCounts) {
        result.push_back(std::move(entry));
    }
    Chain::censusCounts.clear();
    return result;
}

std::vector<std::pair<std::string, std::uint64_t>> VMCatchUp::TakeBlockers()
{
    const std::lock_guard guard(Chain::lock);
    std::vector<std::pair<std::string, std::uint64_t>> result(Chain::blockerCounts.begin(), Chain::blockerCounts.end());
    Chain::blockerCounts.clear();
    return result;
}

VMCatchUp::Stats VMCatchUp::ReadAndResetStats()
{
    // A mid-frame read can put the frame count and the finished frame work in different windows.
    const std::lock_guard lock(stateLock);
    auto result = TakeStats();
    result.guardViolations = Chain::violations.exchange(0, std::memory_order_relaxed);
    result.extraCalls = Chain::extraCalls.exchange(0, std::memory_order_relaxed);
    result.directChanges = Chain::directChanges.exchange(0, std::memory_order_relaxed);
    result.changeCallHolds = Chain::changeCallHolds.exchange(0, std::memory_order_relaxed);
    result.frontSkips = Chain::frontSkips.exchange(0, std::memory_order_relaxed);
    result.orderRebuilds = Chain::orderRebuilds.exchange(0, std::memory_order_relaxed);
    return result;
}
