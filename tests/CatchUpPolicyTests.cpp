#include "CallSiteFinder.h"
#include "CatchUpPolicy.h"
#include "HookDiagnostics.h"
#include "IniValues.h"
#include "LogHistory.h"
#include "MenuGate.h"
#include "NativeClassification.h"
#include "QueueOrder.h"
#include "SlowFrameReport.h"
#include "StatsLine.h"
#include "StretchReport.h"
#include "WorkTiming.h"

#include <algorithm>
#include <array>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <latch>
#include <limits>
#include <share.h>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    void Check(bool condition, std::string_view description)
    {
        if (!condition) {
            std::cerr << description << '\n';
            std::exit(1);
        }
    }

    void CheckWorkTiming()
    {
        WorkTiming::Accumulator timing;
        timing.Add(0, 4, 0);
        const auto queueOnly = timing.Take();
        Check(queueOnly.sumNS == 0 && queueOnly.maxNS == 0 && queueOnly.maxQueue == 4 && queueOnly.maxOverflow == 0,
            "A zero-duration sample still updates the observed queue length");

        timing.Add(120, 4, 1);
        timing.Add(350, 2, 1);
        timing.Add(100, 0, 3);
        const auto first = timing.Take();
        Check(first.sumNS == 570 && first.maxNS == 350 && first.maxQueue == 4 && first.maxOverflow == 3,
            "Timing sums durations and tracks each maximum independently");
        const auto empty = timing.Take();
        Check(empty.sumNS == 0 && empty.maxNS == 0 && empty.maxQueue == 0 && empty.maxOverflow == 0,
            "Taking the timing totals clears every counter");

        constexpr std::uint64_t samplesPerWorker = 4'000;
        std::array<std::jthread, 4> workers;
        std::latch start(1);
        std::uint64_t expectedSum = 0;
        for (std::size_t i = 0; i < workers.size(); ++i) {
            const std::uint64_t sample = i + 1;
            expectedSum += sample * samplesPerWorker;
            workers[i] = std::jthread([&, sample] {
                start.wait();
                for (std::uint64_t j = 0; j < samplesPerWorker; ++j) {
                    timing.Add(sample, 2 * sample, 3 * sample);
                }
            });
        }
        start.count_down();

        WorkTiming::Totals combined;
        const auto drain = [&] {
            const auto taken = timing.Take();
            Check((taken.sumNS == 0) == (taken.maxNS == 0) && taken.sumNS >= taken.maxNS &&
                    taken.maxQueue == 2 * taken.maxNS && taken.maxOverflow == 3 * taken.maxNS,
                "A concurrent drain keeps the duration and queue maxima in the same window");
            combined.sumNS += taken.sumNS;
            combined.maxNS = std::max(combined.maxNS, taken.maxNS);
        };
        for (std::uint64_t i = 0; i < samplesPerWorker; ++i) {
            drain();
        }
        for (auto& worker : workers) {
            worker.join();
        }
        drain();
        Check(combined.sumNS == expectedSum && combined.maxNS == workers.size(),
            "Concurrent samples are counted once and keep the largest duration");
    }

    void CheckStatsLine()
    {
        const VMCatchUp::Stats stats{
            .frames = 8,
            .slowFrames = 7,
            .belowEngageFrames = 6,
            .engagedFrames = 5,
            .cycles = 13,
            .taskletCycles = 12,
            .extraCalls = 21,
            .leftoverTasklets = 2,
            .idleStops = 3,
            .timeStops = 4,
            .blockedStops = 9,
            .blockedSkips = 10,
            .guardViolations = 15,
            .directChanges = 16,
            .frontSkips = 11,
            .orderRebuilds = 14,
            .frozenStops = 17,
            .heldFrames = 18,
            .overrunPauses = 19,
            .gateCloses = 20,
            .extraMS = 2.368,
            .maxFrameExtraMS = 0.875,
            .intervalMS = 204.5,
            .maxUpdateMS = 0.525,
            .maxBatchMS = 0.316,
            .maxBatchTasklets = 23,
            .slowestBatchTasklets = 22,
            .scan = { 433'600, 150'000, 24, 25 },
            .frameWork = { 2'164'000, 950'000 },
            .maxFrameMS = 31.125,
            .longGaps = 26,
            .maxGapMS = 1250.250
        };
        constexpr std::string_view expected =
            "VM catch-up: frames=8 slow=7 below_engage=6 engaged=5 avg_frame_ms=25.56 extra_cycles=13 with_tasklets=12 extra_calls=21 leftover_tasklets=2 idle_stops=3 "
            "time_stops=4 blocked_stops=9 blocked_skips=10 front_skips=11 order_rebuilds=14 guard_violations=15 direct_changes=16 frozen_stops=17 held_frames=18 overrun_pauses=19 gate_closes=20 extra_ms_per_frame=0.2960 max_frame_extra_ms=0.875 max_update_ms=0.525 "
            "max_batch_ms=0.316 slowest_batch_tasklets=22 max_batch_tasklets=23 "
            "scan_ms_per_frame=0.0542 max_scan_ms=0.150 max_scan_queue=24 max_scan_overflow=25 "
            "frame_work_ms_per_frame=0.2705 max_frame_work_ms=0.950 max_frame_ms=31.125 long_gaps=26 max_gap_ms=1250.250";
        Check(VMCatchUp::FormatStatsLine(stats) == expected, "The summary keeps field order, precision, and per-frame units");
        Check(VMCatchUp::FormatStatsLine({}).empty(), "A summary with no counted frames is empty");
    }

    // Simulates frames where every allowed cycle finds work, and returns the cycles run.
    unsigned RunBusy(CatchUpPolicy& policy, double frameMS, int frames)
    {
        unsigned cycles = 0;
        for (int i = 0; i < frames; ++i) {
            const unsigned allowed = policy.BeginFrame(frameMS);
            for (unsigned pass = 0; pass < allowed; ++pass) {
                policy.Consume();
                ++cycles;
            }
        }
        return cycles;
    }

    // Frames of one length until the policy engages, every allowed cycle used. Returns the frames.
    int Engage(CatchUpPolicy& policy, double frameMS)
    {
        int frames = 0;
        while (!policy.Engaged() && frames < 1000) {
            (void)RunBusy(policy, frameMS, 1);
            ++frames;
        }
        return frames;
    }

    bool Near(double value, double expected, double tolerance)
    {
        return std::abs(value - expected) <= tolerance;
    }

    // One extra cycle of the skip rule (VMCatchUp::SetSkipBlocked) on a model of the linked queue.
    // A negative key is a call that must wait, a positive key one that may run. The drain runs at
    // most `budget` calls; `arrivals` are calls queued while the cycle runs, each after the given
    // number of calls ran. Returns the queue after the cycle and its restoration.
    std::vector<int> SkipCycle(std::vector<int> queue, unsigned budget, const std::vector<std::pair<unsigned, int>>& arrivals = {})
    {
        std::vector<int> moved;
        unsigned ran = 0;
        while (ran < budget && !queue.empty()) {
            const int front = queue.front();
            if (std::ranges::find(moved, front) != moved.end()) {
                break;  // once around the queue
            }
            queue.erase(queue.begin());
            if (front < 0) {
                queue.push_back(front);
                moved.push_back(front);
                continue;
            }
            ++ran;
            for (const auto& [after, key] : arrivals) {
                if (after == ran) {
                    queue.push_back(key);
                }
            }
        }
        std::vector<int> restored;
        for (const auto index : QueueOrder::Restored<int>(queue, moved)) {
            restored.push_back(queue[index]);
        }
        return restored;
    }

    struct SafeSkipItem
    {
        int key{};
        QueueOrder::SkipCandidate candidate{};
    };

    struct SafeSkipResult
    {
        bool anyMayRun{};
        std::vector<int> ran;
        std::vector<int> restored;
    };

    // Mirrors AnyState + PopSkippingBlocked + RestoreQueueOrder with QueueOrder::MayRunInSkipCycle.
    SafeSkipResult SafeSkipCycle(std::vector<SafeSkipItem> queue, unsigned budget,
        const std::vector<std::pair<unsigned, SafeSkipItem>>& arrivals = {})
    {
        SafeSkipResult result{};
        for (std::size_t i = 0; i < queue.size(); ++i) {
            if (!queue[i].candidate.hasStack) {
                break;
            }
            if (QueueOrder::MayRunInSkipCycle(queue[i].candidate, i > 0)) {
                result.anyMayRun = true;
                break;
            }
        }
        std::vector<int> moved;
        while (result.ran.size() < budget && !queue.empty()) {
            const auto front = queue.front();
            if (!front.candidate.hasStack || std::ranges::find(moved, front.key) != moved.end()) {
                break;
            }
            const bool overtaking = !moved.empty();
            if (!QueueOrder::MayRunInSkipCycle(front.candidate, overtaking)) {
                queue.erase(queue.begin());
                queue.push_back(front);
                moved.push_back(front.key);
                continue;
            }
            queue.erase(queue.begin());
            result.ran.push_back(front.key);
            for (const auto& [after, item] : arrivals) {
                if (after == result.ran.size()) {
                    queue.push_back(item);
                }
            }
        }
        std::vector<int> keys;
        keys.reserve(queue.size());
        for (const auto& item : queue) {
            keys.push_back(item.key);
        }
        for (const auto index : QueueOrder::Restored<int>(keys, moved)) {
            result.restored.push_back(keys[index]);
        }
        return result;
    }

    // The frame sequence of the VM job hook: the hooks collect during a frame only when the previous
    // frame ended engaged, and a closed gate resets everything. Every allowed cycle finds work.
    struct HookFrames
    {
        CatchUpPolicy policy{ 60.0, 4, 50.0 };
        bool collecting{};

        // An interval of zero is the first frame after the gate opened. Returns the cycles run.
        unsigned Frame(double intervalMS)
        {
            const unsigned allowed = policy.BeginFrame(intervalMS, collecting);
            for (unsigned pass = 0; pass < allowed; ++pass) {
                policy.Consume();
            }
            collecting = policy.Engaged();
            return allowed;
        }

        void GateClosed()
        {
            policy.Reset();
            collecting = false;
        }
    };
}

int main()
{
    CheckWorkTiming();
    CheckStatsLine();
    constexpr std::uint64_t frameLoad = 41;
    Check(CatchUpPolicy::SameLoadGeneration(frameLoad, frameLoad),
        "A queue operation may use marks from the current load");
    Check(!CatchUpPolicy::SameLoadGeneration(frameLoad, frameLoad + 1),
        "An in-flight pop, dispatch check or carried snapshot must stop using older load marks");
    Check(CatchUpPolicy::MayStartExtraCycle(true, frameLoad, frameLoad),
        "An open gate with the same load generation permits the next cycle");
    Check(!CatchUpPolicy::MayStartExtraCycle(false, frameLoad, frameLoad),
        "A gate that closes between cycles stops the frame");
    Check(!CatchUpPolicy::MayStartExtraCycle(true, frameLoad, frameLoad + 1),
        "A load notification stops the frame even if the gameplay gate is open");
    constexpr CatchUpPolicy::LoadGenerations frame{ frameLoad, 7 };
    constexpr CatchUpPolicy::LoadGenerations cellLoad{ frame.marks + 1, frame.saveGame };
    constexpr CatchUpPolicy::LoadGenerations preLoad{ frame.marks, frame.saveGame + 1 };
    Check(CatchUpPolicy::MayRestoreQueueOrder(false, frame, frame),
        "The queue may be restored before the engine completes a freeze");
    Check(CatchUpPolicy::MayRestoreQueueOrder(false, frame, cellLoad),
        "A loading screen clears marks but preserves the queue to restore");
    Check(!CatchUpPolicy::MayRestoreQueueOrder(true, frame, frame),
        "A completely frozen VM keeps its queue intact");
    Check(!CatchUpPolicy::MayRestoreQueueOrder(false, frame, preLoad),
        "A save load invalidates restoration before any marks are cleared");

    const auto ready = CatchUpPolicy::DecideExtraBatch(false, true, true, false, 0, frame, frame);
    Check(ready.mayRun && !ready.gateClosed && !ready.frozenStop,
        "An enabled cycle with a restored queue and open gate dispatches its waiting tasklets");
    const auto disabled = CatchUpPolicy::DecideExtraBatch(true, true, true, false, 0, frame, frame);
    Check(!disabled.mayRun && !disabled.gateClosed && !disabled.frozenStop,
        "A disabled cycle drops the remaining credit");
    for (const auto current : { cellLoad, preLoad }) {
        const auto changed = CatchUpPolicy::DecideExtraBatch(false, true, true, false, 0, frame, current);
        Check(!changed.mayRun && !changed.gateClosed && !changed.frozenStop,
            "Either load generation alone prevents a batch and drops the remaining credit");
    }
    const auto unrestored = CatchUpPolicy::DecideExtraBatch(false, false, true, false, 0, frame, frame);
    Check(!unrestored.mayRun && unrestored.frozenStop, "Refused restoration counts as a frozen stop");
    const auto requested = CatchUpPolicy::DecideExtraBatch(false, true, true, true, 0, frame, frame);
    Check(!requested.mayRun && requested.frozenStop, "A freeze request counts even after successful restoration");
    for (const auto state : { 1u, 2u }) {
        const auto frozen = CatchUpPolicy::DecideExtraBatch(false, true, true, false, state, frame, frame);
        Check(!frozen.mayRun && frozen.frozenStop, "Both internal freeze states stop a batch after the request clears");
    }
    const auto closed = CatchUpPolicy::DecideExtraBatch(false, true, false, false, 0, frame, frame);
    Check(!closed.mayRun && closed.gateClosed && !closed.frozenStop, "A closed gate resets the policy at the batch check");
    const auto closedAndFrozen = CatchUpPolicy::DecideExtraBatch(true, false, false, true, 1, frame, preLoad);
    Check(!closedAndFrozen.mayRun && closedAndFrozen.gateClosed && closedAndFrozen.frozenStop,
        "A closed gate and a frozen stop are both reported when their causes overlap");

    CatchUpPolicy policy(50.0, 4);
    Check(RunBusy(policy, 1000.0 / 60.0, 600) == 0, "60 FPS must not add cycles");
    Check(RunBusy(policy, 20.0, 600) == 0, "Exactly the target rate must not add cycles");

    // The counts below are those of an engaged game; how long engaging takes is checked further down.
    // 42 FPS for 10 seconds: stock gives 420 cycles, the target needs 500.
    policy.Reset();
    (void)Engage(policy, 1000.0 / 42.0);
    const unsigned at42 = RunBusy(policy, 1000.0 / 42.0, 420);
    Check(at42 >= 79 && at42 <= 80, "42 FPS must add the missing 80 cycles over 10 seconds");

    // 25 FPS: one extra cycle every frame.
    policy.Reset();
    (void)Engage(policy, 40.0);
    Check(RunBusy(policy, 40.0, 250) == 250, "25 FPS must double the cycle rate");

    // 10 FPS: four extra cycles per frame reach 50 Hz exactly.
    policy.Reset();
    (void)Engage(policy, 100.0);
    Check(RunBusy(policy, 100.0, 10) == 40, "10 FPS must reach the target with four extra cycles");

    // Below the reachable rate the per-frame limit holds.
    policy.Reset();
    Check(policy.BeginFrame(400.0) == 0 && !policy.Engaged(), "The first frame alone never engages, however slow");
    (void)Engage(policy, 400.0);
    Check(policy.BeginFrame(400.0) == 4, "Very slow frames must be capped at the pass limit");
    Check(policy.BeginFrame(400.0) == 4, "Unused credit must not exceed the pass limit");

    // Idle frames must not build a burst.
    policy.Reset();
    (void)Engage(policy, 40.0);
    for (int i = 0; i < 100; ++i) {
        if (policy.BeginFrame(40.0) > 0) {
            policy.Idle();
        }
    }
    Check(policy.Credit() < 1.0, "Idle frames must not keep whole cycles of credit");
    Check(policy.BeginFrame(40.0) == 1, "Work after idle frames must get only the current frame's cycle");

    // Invalid samples, pauses and loads reset the credit.
    policy.Reset();
    (void)policy.BeginFrame(100.0);
    Check(policy.BeginFrame(std::numeric_limits<double>::quiet_NaN()) == 0, "NaN must not add cycles");
    Check(policy.Credit() == 0.0, "NaN must reset credit");
    (void)policy.BeginFrame(100.0);
    Check(policy.BeginFrame(-1.0) == 0 && policy.Credit() == 0.0, "Negative intervals must reset credit");
    (void)policy.BeginFrame(100.0);
    Check(policy.BeginFrame(1500.0) == 0 && policy.Credit() == 0.0, "Pauses longer than a second must reset credit");

    // Consume never drives credit below zero.
    policy.Reset();
    policy.Consume();
    Check(policy.Credit() == 0.0, "Consume must not go negative");

    // Configuration is clamped to the supported range.
    CatchUpPolicy low(5.0, 0);
    Check(Near(low.TargetMS(), 1000.0 / CatchUpPolicy::minTargetHz, 1e-9) && low.MaxPasses() == 1,
        "Too-low settings must clamp to the minimum target and one pass");
    CatchUpPolicy high(1000.0, 99);
    Check(Near(high.TargetMS(), 1000.0 / CatchUpPolicy::maxTargetHz, 1e-9) && high.MaxPasses() == CatchUpPolicy::maxPassLimit,
        "Too-high settings must clamp to the maximum target and pass limit");
    CatchUpPolicy invalid(std::numeric_limits<double>::infinity(), 4);
    Check(Near(invalid.TargetMS(), 1000.0 / 60.0, 1e-9), "A non-finite target must fall back to 60 Hz");
    Check(Near(CatchUpPolicy{}.TargetMS(), 1000.0 / 60.0, 1e-9), "The default target must be 60 Hz");

    // Engaging: target 60 Hz, engage below 50 FPS.
    CatchUpPolicy split(60.0, 4, 50.0);
    Check(RunBusy(split, 1000.0 / 55.0, 550) == 0 && !split.Engaged(), "55 FPS is above the engage rate: no extra cycles");
    Check(RunBusy(split, 20.0, 500) == 0, "Exactly 50 FPS must not engage");
    split.Reset();
    const int framesAt45 = Engage(split, 1000.0 / 45.0);
    Check(split.Engaged() && framesAt45 * (1000.0 / 45.0) <= 600.0, "45 FPS engages within 0.6 s");
    Check(RunBusy(split, 1000.0 / 45.0, 450) >= 149, "45 FPS catches up toward 60 Hz");
    // One slow frame in a 60 FPS game does not engage.
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    Check(split.BeginFrame(40.0) == 0 && !split.Engaged(), "A single 40 ms frame at 60 FPS must not engage");
    // Nor does a hitch of any length: until 0.3.1 one 700 ms frame engaged for about 2.5 s.
    for (const double hitch : { 100.0, 300.0, 700.0, 1000.0 }) {
        split.Reset();
        (void)RunBusy(split, 1000.0 / 60.0, 120);
        bool engaged = split.BeginFrame(hitch) != 0 || split.Engaged();
        for (int i = 0; i < 300; ++i) {
            engaged = split.BeginFrame(1000.0 / 60.0) != 0 || split.Engaged() || engaged;
        }
        Check(!engaged, "One long frame among 60 FPS frames must not engage at all");
    }
    // Two long frames in a row do not engage either; a run of them does.
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    (void)split.BeginFrame(300.0);
    (void)split.BeginFrame(300.0);
    Check(!split.Engaged(), "Two long frames in a row at 60 FPS must not engage");
    for (int i = 0; i < 6; ++i) {
        (void)split.BeginFrame(300.0);
    }
    Check(split.Engaged(), "A run of long frames engages");
    // The first frame after the gate opens (the end of a loading screen or a menu) is often long,
    // and one more slow frame may follow it: neither engages a game that then runs at 60 FPS.
    for (const double second : { 1000.0 / 60.0, 21.0, 300.0 }) {
        split.Reset();
        bool afterOpen = split.BeginFrame(600.0) != 0 || split.Engaged();
        afterOpen = split.BeginFrame(second) != 0 || split.Engaged() || afterOpen;
        for (int i = 0; i < 300; ++i) {
            afterOpen = split.BeginFrame(1000.0 / 60.0) != 0 || split.Engaged() || afterOpen;
        }
        Check(!afterOpen, "A long first frame and one more slow frame, then 60 FPS, must not engage at all");
    }
    // The cost of ignoring long frames, stated so that a change of it is noticed: hitches on one
    // frame in eight do not engage however long they are, on one frame in four they do, and a drop
    // to 10 FPS takes five frames.
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    bool sparseHitches = false;
    for (int i = 0; i < 400; ++i) {
        sparseHitches = split.BeginFrame(i % 8 == 0 ? 300.0 : 1000.0 / 60.0) != 0 || split.Engaged() || sparseHitches;
    }
    Check(!sparseHitches, "Hitches on one frame in eight do not engage");
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    for (int i = 0; i < 400 && !split.Engaged(); ++i) {
        (void)split.BeginFrame(i % 4 == 0 ? 300.0 : 1000.0 / 60.0);
    }
    Check(split.Engaged(), "Hitches on one frame in four engage");
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    Check(Engage(split, 100.0) == 5, "A drop from 60 to 10 FPS engages on the fifth frame");
    // A steady 40 FPS engages within half a second, from 60 FPS and from a long first frame.
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    double msToEngage = 0.0;
    while (!split.Engaged() && msToEngage < 5000.0) {
        (void)split.BeginFrame(25.0);
        msToEngage += 25.0;
    }
    Check(split.Engaged() && msToEngage <= 500.0, "A drop to 40 FPS engages within half a second");
    split.Reset();
    (void)split.BeginFrame(600.0);
    msToEngage = 0.0;
    while (!split.Engaged() && msToEngage < 5000.0) {
        (void)split.BeginFrame(25.0);
        msToEngage += 25.0;
    }
    Check(split.Engaged() && msToEngage <= 500.0, "40 FPS after a long first frame engages within half a second");
    // A sustained drop engages within about one time constant; a single fast frame does not drop it.
    split.Reset();
    (void)RunBusy(split, 1000.0 / 60.0, 120);
    unsigned framesToEngage = 0;
    while (!split.Engaged() && framesToEngage < 100) {
        (void)split.BeginFrame(1000.0 / 30.0);
        ++framesToEngage;
    }
    Check(split.Engaged() && framesToEngage <= 15, "A drop to 30 FPS engages within half a second");
    (void)RunBusy(split, 1000.0 / 30.0, 15);
    (void)split.BeginFrame(1000.0 / 60.0);
    Check(split.Engaged(), "One fast frame does not disengage");
    // Dropping credit keeps the average; a reset clears it.
    split.DropCredit();
    Check(split.Credit() == 0.0 && split.Engaged(), "DropCredit keeps the frame-rate average");
    split.Reset();
    Check(!split.Engaged() && split.SmoothedMS() == 0.0, "Reset clears the frame-rate average");
    // The engage rate never exceeds the target rate, and invalid values fall back to 50.
    Check(Near(CatchUpPolicy(50.0, 4, 60.0).EngageMS(), 20.0, 1e-9), "Engage above target clamps to the target");
    Check(Near(CatchUpPolicy(60.0, 4, std::numeric_limits<double>::quiet_NaN()).EngageMS(), 20.0, 1e-9),
        "A non-finite engage rate falls back to 50");
    Check(Near(CatchUpPolicy{}.EngageMS(), 20.0, 1e-9), "The default engage rate is 50");

    // Hook frame sequence at 30 FPS after the gate opens: a frame without an interval, frames that
    // build the average up, a frame that only decides to collect, then one extra cycle per frame.
    constexpr double slowMS = 1000.0 / 30.0;
    // Measured frames until collecting turns on; none of them may run a cycle.
    const auto untilCollecting = [slowMS](HookFrames& frames) {
        int measured = 0;
        bool ranEarly = false;
        while (!frames.collecting && measured < 100) {
            ranEarly = frames.Frame(slowMS) != 0 || ranEarly;
            ++measured;
        }
        return ranEarly ? -1 : measured;
    };
    HookFrames hook;
    Check(hook.Frame(0.0) == 0 && !hook.collecting, "The first frame after the gate opens has no interval and does not collect");
    Check(hook.Frame(slowMS) == 0 && !hook.collecting, "The first measured frame only starts the average");
    const int toCollect = untilCollecting(hook);
    Check(toCollect >= 1 && toCollect <= 8, "A steady 30 FPS turns collecting on within 0.3 s, running nothing before");
    Check(hook.policy.Credit() == 0.0, "A frame that was not collected keeps no credit");
    Check(hook.Frame(slowMS) == 1, "The first collected frame runs its own cycle only, not the ones before it");
    Check(hook.Frame(slowMS) == 1 && hook.Frame(slowMS) == 1, "Collected slow frames keep one cycle per frame");
    // A closed gate starts the sequence over.
    hook.GateClosed();
    Check(hook.Frame(0.0) == 0 && !hook.collecting, "A reopened gate starts without an interval");
    const int afterReopen = untilCollecting(hook);
    Check(afterReopen >= 2 && afterReopen <= 9 && hook.Frame(slowMS) == 1,
        "After the gate reopens the average is built up again before an extra cycle runs");
    // A pause longer than a second is not a frame: the average and collecting start over.
    Check(hook.Frame(1500.0) == 0 && !hook.collecting, "A long gap stops collecting");
    const int afterGap = untilCollecting(hook);
    Check(afterGap >= 2 && afterGap <= 9 && hook.Frame(slowMS) == 1, "After a long gap the average is built up again");
    // Above the engage rate nothing is collected and nothing runs, however long it lasts.
    HookFrames fast;
    unsigned fastCycles = fast.Frame(0.0);
    bool fastCollected = false;
    for (int i = 0; i < 600; ++i) {
        fastCycles += fast.Frame(1000.0 / 55.0);
        fastCollected = fastCollected || fast.collecting;
    }
    Check(fastCycles == 0 && !fastCollected, "55 FPS never collects and never runs an extra cycle");
    // Recovering above the engage rate turns collecting off again, and no cycle runs while it is off.
    HookFrames recover;
    (void)recover.Frame(0.0);
    for (int i = 0; i < 60; ++i) {
        (void)recover.Frame(slowMS);
    }
    Check(recover.collecting, "A sustained 30 FPS collects");
    int framesToStop = 0;
    while (recover.collecting && framesToStop < 600) {
        (void)recover.Frame(1000.0 / 60.0);
        ++framesToStop;
    }
    Check(!recover.collecting && framesToStop < 600, "Back at 60 FPS collecting stops");
    Check(recover.Frame(1000.0 / 60.0) == 0, "No extra cycle runs once collecting stopped");
    // The policy itself refuses a frame that was not collected, whatever the caller does afterwards.
    CatchUpPolicy refused(60.0, 4, 50.0);
    for (int i = 0; i < 30; ++i) {
        Check(refused.BeginFrame(slowMS, false) == 0, "A frame the hooks did not collect in gets no extra cycle");
    }
    Check(refused.Engaged() && refused.BeginFrame(slowMS, true) == 1, "Uncollected frames build no burst");

    // Changing the target changes the owed cycles: 60 Hz at 30 FPS needs one per frame.
    CatchUpPolicy sixty(60.0, 4);
    (void)Engage(sixty, 1000.0 / 30.0);
    Check(RunBusy(sixty, 1000.0 / 30.0, 300) == 300, "60 Hz at 30 FPS must add one cycle per frame");

    // accelerate mode: reads by name continue within a frame; everything else waits for the next frame.
    for (const auto* name : { "GetPlayer", "getplayer", "HasKeyword", "IsEquipped", "FindClosestActor",
             "CountLinkedRefChain", "WornHasKeyword", "GetNodeScale", "GetEquippedWeapon", "IsLocked",
             "IsEnabled", "GetPlayerGrabbedRef" }) {
        Check(IsReadOnlyNativeName(name), "Read natives must be classified as reads");
    }
    for (const auto* name : { "EquipItem", "UnequipItem", "SetNodeScale", "AddItem", "RemoveItem", "MoveTo",
             "PlaceAtMe", "Wait", "SetPosition", "Disable", "Enable", "SendModEvent", "OnObjectEquipped",
             "", "Get", "is", "Has", "IssueOrder", "Hasten", "CounterAttack", "Getaway", "GetOrCreateActor",
             "GetAndSetValue", "FindAndRemoveItem", "IsResettable", "GetAndIncrement", "FindAndToggle",
             "GetDecremented" }) {
        Check(!IsReadOnlyNativeName(name), "State-changing, empty and bare-prefix names must not be reads");
    }
    // Lowercase pool spellings cannot show word boundaries; the prefix alone decides.
    Check(IsReadOnlyNativeName("haskeyword") && IsReadOnlyNativeName("getformid"), "Lowercase read names stay reads");
    Check(IsReadOnlyNativeName("Get3DScale"), "A digit after the verb starts a new word");

    // Natives a tasklet calls directly: helper classes without side effects stay free.
    Check(IsSideEffectFreeNative("Math", "Floor") && IsSideEffectFreeNative("math", "abs") &&
              IsSideEffectFreeNative("StringUtil", "Substring") && IsSideEffectFreeNative("Debug", "Trace") &&
              IsSideEffectFreeNative("Actor", "GetActorValue"),
        "Helpers and reads must not mark a script as changed");
    Check(!IsSideEffectFreeNative("StorageUtil", "SetIntValue") && !IsSideEffectFreeNative("Utility", "SetINIFloat") &&
              !IsSideEffectFreeNative("Debug", "SendAnimationEvent") && !IsSideEffectFreeNative("Utility", "Wait") &&
              !IsSideEffectFreeNative("", "") && !IsSideEffectFreeNative("Math", "") && !IsSideEffectFreeNative("JMap", "setInt"),
        "State changes, unknown and empty names must mark a script as changed");

    // Classes and prefixes Papyrus Tweaks NG keeps out of its speed-up count as changes here too,
    // even when the name reads like a getter.
    Check(!IsSideEffectFreeNative("Quest", "GetStage") && !IsSideEffectFreeNative("quest", "GetStageDone") &&
              !IsSideEffectFreeNative("Quest", "IsRunning") && !IsSideEffectFreeNative("UI", "IsMenuOpen") &&
              !IsSideEffectFreeNative("Input", "IsKeyPressed") && !IsSideEffectFreeNative("Utility", "GetCurrentRealTime") &&
              !IsSideEffectFreeNative("Debug", "GetVersionNumber") && !IsSideEffectFreeNative("PO3_SKSEFunctions", "GetActorState") &&
              !IsSideEffectFreeNative("ConsoleUtil", "GetSelectedReference") && !IsSideEffectFreeNative("MfgConsoleFunc", "GetPhoneme") &&
              !IsSideEffectFreeNative("PapyrusTweaks", "IsNativeCallSpeedUpActive"),
        "Getters of classes Papyrus Tweaks excludes must mark a script as changed");
    Check(!IsSideEffectFreeNative("ObjectReference", "GetAnimationVariableBool") && !IsSideEffectFreeNative("Actor", "getanimationvariableint") &&
              !IsSideEffectFreeNative("Quest", "GetQuest") && !IsSideEffectFreeNative("SomeMod", "GetQuestObject"),
        "Names with a prefix Papyrus Tweaks excludes must mark a script as changed");
    // The exclusion goes by class and by those two prefixes only.
    Check(IsSideEffectFreeNative("ReferenceAlias", "GetOwningQuest") && IsSideEffectFreeNative("Actor", "GetAnimal") &&
              IsSideEffectFreeNative("ObjectReference", "GetQuality") && IsSideEffectFreeNative("Form", "HasKeyword"),
        "Other getters stay reads");
    // Trace and TraceStack are tasklet natives in the stock game and stay free; the other Debug
    // functions and the queued random-number natives of Utility follow their class.
    Check(IsSideEffectFreeNative("Debug", "Trace") && IsSideEffectFreeNative("debug", "tracestack"),
        "The stock tasklet log natives stay free");
    Check(!IsSideEffectFreeNative("Utility", "RandomInt") && !IsSideEffectFreeNative("Utility", "RandomFloat") &&
              !IsSideEffectFreeNative("Debug", "TraceUser") && !IsSideEffectFreeNative("Debug", "Notification"),
        "Queued natives of excluded classes mark a script as changed");
    // Test control: without the Papyrus Tweaks list its classes fall back to the name rule; the
    // known-change list and the change verbs still apply.
    Check(IsSideEffectFreeNative("Quest", "GetStage", false) && IsSideEffectFreeNative("Utility", "IsInMenuMode", false) &&
              IsSideEffectFreeNative("ObjectReference", "GetAnimationVariableBool", false) &&
              !IsSideEffectFreeNative("Quest", "SetStage", false) && !IsSideEffectFreeNative("Utility", "Wait", false) &&
              !IsSideEffectFreeNative("WornObject", "GetDisplayName", false) && !IsSideEffectFreeNative("Utility", "IsInMenuMode"),
        "The exclusion list can be left out for a measurement without touching the other rules");
    // The reviewed reads (release rule): found by class and name whatever the spelling's case.
    Check(IsHelperNative("Math", "Floor") && IsHelperNative("StringUtil", "Find") && IsHelperNative("Debug", "Trace") &&
              IsHelperNative("debug", "tracestack") && !IsHelperNative("Debug", "Notification") && !IsHelperNative("", "Floor"),
        "The helper natives are the arithmetic, string and log natives only");
    {
        const auto* keyword = FindReviewedRead("form", "haskeyword");
        const auto* effect = FindReviewedRead("SPELL", "GetNthEffectMagicEffect");
        const auto* find = FindReviewedRead("FormList", "Find");
        Check(find && find->origin == NativeOrigin::kGame && find->seCallbackID == 55064 && find->aeCallbackID == 55669,
            "FormList.Find is a reviewed read");
        // The native that [NativePacing] lets tasklets run must not mark its script as changed.
        const auto* formID = FindReviewedRead("Form", "GetFormID");
        Check(formID && formID->origin == NativeOrigin::kGame && formID->seCallbackID == 55331 && formID->aeCallbackID == 55902,
            "Form.GetFormID is a reviewed read");
        Check(keyword && keyword->origin == NativeOrigin::kGame && keyword->seCallbackID == 55289 && keyword->aeCallbackID == 55870 &&
                  effect && effect->origin == NativeOrigin::kSKSE && effect->seCallbackID == 0 && effect->aeCallbackID == 0,
            "A reviewed read carries where its implementation is");
    }
    // Read-like names whose implementation was found to write, or was not read, are not listed.
    Check(!FindReviewedRead("Actor", "GetActorValue") && !FindReviewedRead("Actor", "GetBaseActorValue") &&
              !FindReviewedRead("Actor", "GetActorValuePercentage") && !FindReviewedRead("Actor", "HasSpell") &&
              !FindReviewedRead("ObjectReference", "GetItemCount") && !FindReviewedRead("ObjectReference", "IsInDialogueWithPlayer") &&
              !FindReviewedRead("Keyword", "GetKeyword") && !FindReviewedRead("ObjectReference", "GetDisplayName") &&
              !FindReviewedRead("NetImmerse", "HasNode") && !FindReviewedRead("NetImmerse", "GetNodeScale") &&
              !FindReviewedRead("WornObject", "GetDisplayName") &&
              !FindReviewedRead("SomeMod", "GetValue") && !FindReviewedRead("", "GetValue") && !FindReviewedRead("Actor", ""),
        "A native that was not reviewed, or was found to write, is not a reviewed read whatever its name");
    {
        // The table itself: every game entry names both SE and AE callbacks, no callback and no name twice, and no
        // entry contradicts the lists that mark natives as changes under the name rule.
        bool sound = true;
        for (std::size_t i = 0; i < reviewedReads.size(); ++i) {
            const auto& entry = reviewedReads[i];
            sound = sound && !entry.className.empty() && !entry.name.empty();
            sound = sound && (entry.origin == NativeOrigin::kGame ?
                (entry.seCallbackID != 0 && entry.aeCallbackID != 0) :
                (entry.seCallbackID == 0 && entry.aeCallbackID == 0));
            sound = sound && !IsHeldBackByPapyrusTweaks(entry.className, entry.name) &&
                !IsKnownChangeBehindReadName(entry.className, entry.name);
            sound = sound && FindReviewedRead(entry.className, entry.name) == &entry;
            for (std::size_t j = 0; j < i; ++j) {
                sound = sound && (entry.seCallbackID == 0 || entry.seCallbackID != reviewedReads[j].seCallbackID);
                sound = sound && (entry.aeCallbackID == 0 || entry.aeCallbackID != reviewedReads[j].aeCallbackID);
            }
        }
        Check(sound, "The reviewed-read table must be consistent");
        Check(IsReviewedSKSEVersion(0x02020080u) && IsReviewedSKSEVersion(0x02020060u),
            "SKSE 2.2.8 and 2.2.6 are the reviewed versions, in SKSE's packed form");
        Check(!IsReviewedSKSEVersion(0x02020070u) && !IsReviewedSKSEVersion(0x02020030u) &&
                  !IsReviewedSKSEVersion(0x02000140u) && !IsReviewedSKSEVersion(0x02030010u) && !IsReviewedSKSEVersion(0),
            "SKSE 2.2.7, 2.2.3, 2.0.20, 2.3.1 and an unknown version are not reviewed");
    }
    // A native whose class is not known is a change even when its name reads like a getter.
    Check(!IsSideEffectFreeNative("", "GetValue") && !IsSideEffectFreeNative("", "Trace") && !IsSideEffectFreeNative("Actor", ""),
        "A native without a class or a name must mark a script as changed");
    // Getters whose source was read and found to write item data.
    Check(!IsSideEffectFreeNative("WornObject", "GetDisplayName") && !IsSideEffectFreeNative("wornobject", "getdisplayname") &&
              !IsSideEffectFreeNative("NiOverride", "GetItemUniqueID") && !IsSideEffectFreeNative("NiOverride", "GetObjectUniqueID"),
        "Getters known to write item data must mark a script as changed");
    Check(IsSideEffectFreeNative("ObjectReference", "GetDisplayName") && IsSideEffectFreeNative("WornObject", "GetItemHealthPercent"),
        "The known-change list goes by class and name together");

    // Skip rule (test control): after a cycle the calls that had to wait stand in front in the order
    // they had, then the calls the cycle did not reach, then calls queued while it ran.
    using Queue = std::vector<int>;
    Check(SkipCycle({ -1, 2, -3, 4 }, 10) == Queue{ -1, -3 }, "A full cycle leaves the waiting calls in their order");
    Check(SkipCycle({ 1, 2, 3 }, 10).empty() && SkipCycle({ -1, -2 }, 10) == Queue{ -1, -2 },
        "Without waiting calls everything runs; without calls that may run nothing changes");
    Check(SkipCycle({ -1, 2, -3, 4 }, 10, { { 1, -9 } }) == Queue{ -1, -3, -9 },
        "A call queued during the cycle must not get ahead of a call that was already waiting");
    Check(SkipCycle({ -1, 2, -3, 4 }, 10, { { 1, 9 } }) == Queue{ -1, -3, 9 },
        "A call queued during the cycle stands behind the waiting calls even when it may run; the next cycle reaches it");
    Check(SkipCycle({ -1, 2, -3, 4, 5 }, 1) == Queue{ -1, -3, 4, 5 },
        "A cycle that ran out of budget leaves the queue as it was, without the call that ran");
    Check(SkipCycle({ -1, 2, -3, 4, 5 }, 1, { { 1, 7 } }) == Queue{ -1, -3, 4, 5, 7 },
        "After a cycle that ran out of budget a new call stands behind the calls that were not reached");
    {
        const Queue queued{ 5, 7, 5, 9 };
        const Queue moved{ 9, 3, 5 };
        const auto order = QueueOrder::Restored<int>(queued, moved);
        Check(order == std::vector<std::size_t>{ 3, 0, 1, 2 }, "A moved key that is not queued is left out, and a repeated key keeps its place");
        Check(QueueOrder::Restored<int>(Queue{}, moved).empty() && QueueOrder::Restored<int>(queued, Queue{}) == std::vector<std::size_t>{ 0, 1, 2, 3 },
            "An empty queue stays empty and a queue without moved calls stays as it is");
        // The form the hook uses under the queue lock: caller's buffers, no allocation when they
        // are large enough, same result, and reusable from one call to the next.
        std::vector<std::size_t> into;
        std::vector<std::uint8_t> flags;
        into.reserve(64);
        flags.reserve(64);
        const auto* orderData = into.data();
        const auto* flagData = flags.data();
        QueueOrder::Restored<int>(queued, moved, into, flags);
        Check(into == order && into.data() == orderData && flags.data() == flagData,
            "The buffer form gives the same order without reallocating");
        const Queue longer{ -7, 5, -3, 6, 8, -9 };
        const Queue movedLonger{ -3, -9, -7, -3 };
        QueueOrder::Restored<int>(longer, movedLonger, into, flags);
        Check(into == std::vector<std::size_t>{ 2, 5, 0, 1, 3, 4 } && into == QueueOrder::Restored<int>(longer, movedLonger),
            "Reused buffers hold only the new result, and a moved key named twice is taken once");
        QueueOrder::Restored<int>(Queue{}, moved, into, flags);
        Check(into.empty(), "The buffer form empties its output for an empty queue");
    }

    // Read-only overtake (Safe Skip): front calls run in stock order under accelerate; once a
    // waiting call is moved behind, only verified read-only kCalls may overtake it. State-changing
    // calls, unverified calls and latent returns (kReturn) keep their order behind the waiting call.
    {
        constexpr QueueOrder::SkipCandidate waiting{ true, true, true, false };
        constexpr QueueOrder::SkipCandidate waitingRead{ true, true, true, true };
        constexpr QueueOrder::SkipCandidate changeCall{ true, true, false, false };
        constexpr QueueOrder::SkipCandidate verifiedRead{ true, true, false, true };
        constexpr QueueOrder::SkipCandidate latentReturn{ false, true, false, false };
        constexpr QueueOrder::SkipCandidate latentReturnMarked{ false, true, false, true };
        constexpr QueueOrder::SkipCandidate noStack{ true, false, false, true };

        using QueueOrder::DecideSkipAction;
        using QueueOrder::SkipAction;
        using QueueOrder::Source;
        Check(DecideSkipAction(waiting, false, Source::kOverflow) == SkipAction::kStop,
            "A waiting overflow entry stays in overflow so later linked arrivals still precede it");
        Check(DecideSkipAction(changeCall, false, Source::kOverflow) == SkipAction::kRun,
            "A runnable overflow entry at the front runs through the stock pop");
        Check(DecideSkipAction(waiting, false, Source::kLinked) == SkipAction::kMoveBehind,
            "A waiting linked entry can still move behind");
        Check(DecideSkipAction(changeCall, true, Source::kLinked) == SkipAction::kMoveBehind,
            "A linked change call still stays behind a waiting call");
        Check(DecideSkipAction(noStack, false, Source::kLinked) == SkipAction::kStop,
            "A stackless linked entry stops the drain");

        Check(!QueueOrder::MayRunInSkipCycle(waiting, false) && !QueueOrder::MayRunInSkipCycle(waitingRead, false) &&
                  !QueueOrder::MayRunInSkipCycle(noStack, false) && !QueueOrder::MayRunInSkipCycle(noStack, true),
            "Waiting calls and stackless messages never run, front or overtaking");
        Check(QueueOrder::MayRunInSkipCycle(changeCall, false) && QueueOrder::MayRunInSkipCycle(latentReturn, false) &&
                  QueueOrder::MayRunInSkipCycle(verifiedRead, false),
            "At the queue front (no overtake yet), any non-waiting call or return runs in stock order");
        Check(QueueOrder::MayRunInSkipCycle(verifiedRead, true),
            "Only a verified read-only kCall may overtake a waiting call");
        Check(!QueueOrder::MayRunInSkipCycle(changeCall, true) && !QueueOrder::MayRunInSkipCycle(latentReturn, true) &&
                  !QueueOrder::MayRunInSkipCycle(latentReturnMarked, true) && !QueueOrder::MayRunInSkipCycle(waitingRead, true),
            "State-changing calls, unverified calls, latent returns and waiting calls never overtake");

        const auto stopAtNoStack = SafeSkipCycle({ { 1, waiting }, { 2, noStack }, { 3, verifiedRead } }, 10);
        Check(!stopAtNoStack.anyMayRun && stopAtNoStack.ran.empty() && stopAtNoStack.restored == Queue{ 1, 2, 3 },
            "AnyState and PopSkippingBlocked both stop before a stackless message and never reach reads behind it");

        const auto changeBlocked = SafeSkipCycle({ { 1, waiting }, { 2, changeCall }, { 3, verifiedRead } }, 10);
        Check(changeBlocked.anyMayRun && changeBlocked.ran == Queue{ 3 } && changeBlocked.restored == Queue{ 1, 2 },
            "A verified read overtakes waiting+change calls while the change call stays behind the waiting call");

        const auto returnBlocked = SafeSkipCycle({ { 1, waiting }, { 2, latentReturn }, { 3, verifiedRead } }, 10);
        Check(returnBlocked.anyMayRun && returnBlocked.ran == Queue{ 3 } && returnBlocked.restored == Queue{ 1, 2 },
            "A latent return does not overtake a waiting call");

        const auto mixed = SafeSkipCycle(
            { { 1, changeCall }, { 2, waiting }, { 3, changeCall }, { 4, verifiedRead }, { 5, latentReturn }, { 6, verifiedRead } }, 10);
        Check(mixed.anyMayRun && mixed.ran == Queue{ 1, 4, 6 } && mixed.restored == Queue{ 2, 3, 5 },
            "Front change call runs in stock order; after a waiting call only verified reads overtake and all others keep order");

        const auto noneCanRun = SafeSkipCycle({ { 1, waiting }, { 2, changeCall }, { 3, latentReturn } }, 10);
        Check(!noneCanRun.anyMayRun && noneCanRun.ran.empty() && noneCanRun.restored == Queue{ 1, 2, 3 },
            "AnyState agrees with PopSkippingBlocked when no verified read sits behind a waiting call");

        const auto withArrival = SafeSkipCycle({ { 1, waiting }, { 2, changeCall }, { 3, verifiedRead } }, 10,
            { { 1, { 9, changeCall } } });
        Check(withArrival.ran == Queue{ 3 } && withArrival.restored == Queue{ 1, 2, 9 },
            "A call queued during read-only overtake stands behind all skipped waiting and change calls");

        const auto budgetCut = SafeSkipCycle(
            { { 1, waiting }, { 2, changeCall }, { 3, verifiedRead }, { 4, changeCall }, { 5, verifiedRead } }, 1);
        Check(budgetCut.ran == Queue{ 3 } && budgetCut.restored == Queue{ 1, 2, 4, 5 },
            "Budget exhaustion restores moved waiting+change calls ahead of unreached calls in original order");
    }

    // Log text for hook sites: hex dumps and the stubs a redirected call leads to.
    {
        const std::array<std::uint8_t, 5> bytes{ 0x48, 0x8B, 0xCE, 0xE8, 0x0A };
        Check(HookDiagnostics::HexBytes(bytes) == "48 8B CE E8 0A" && HookDiagnostics::HexBytes(bytes, 2) == "48 8B" &&
                  HookDiagnostics::HexBytes({}).empty(),
            "Bytes are written as upper-case hex up to the limit");
        // SKSE's trampoline stub: jmp [rip+0] followed by the absolute address.
        const std::array<std::uint8_t, 14> stub{ 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0x10, 0x32, 0x54, 0x76, 0xFE, 0x7F, 0x00, 0x00 };
        Check(HookDiagnostics::StubTarget(0x7FF600001000ULL, stub) == std::uintptr_t{ 0x7FFE76543210ULL },
            "An absolute-jump stub gives the address stored behind it");
        Check(!HookDiagnostics::StubTarget(0x7FF600001000ULL, std::span(stub).first(13)),
            "A stub cut short of its address is not decoded");
        const std::array<std::uint8_t, 5> forward{ 0xE9, 0x10, 0x00, 0x00, 0x00 };
        const std::array<std::uint8_t, 5> backward{ 0xE9, 0xF0, 0xFF, 0xFF, 0xFF };
        Check(HookDiagnostics::StubTarget(0x1000, forward) == std::uintptr_t{ 0x1015 } &&
                  HookDiagnostics::StubTarget(0x1000, backward) == std::uintptr_t{ 0xFF5 },
            "A relative jump is followed in both directions");
        const std::array<std::uint8_t, 14> code{ 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xC3 };
        Check(!HookDiagnostics::StubTarget(0x1000, code) && !HookDiagnostics::StubTarget(0x1000, {}),
            "Ordinary code and an empty range are not stubs");
    }

    // INI switches: only clear words count, so a typo can neither enable nor silently pass as a value.
    Check(IniValues::ParseSwitch(L"true") == true && IniValues::ParseSwitch(L"YES") == true &&
              IniValues::ParseSwitch(L"On") == true && IniValues::ParseSwitch(L"1") == true,
        "Clear on-values must read as true");
    Check(IniValues::ParseSwitch(L"false") == false && IniValues::ParseSwitch(L"No") == false &&
              IniValues::ParseSwitch(L"OFF") == false && IniValues::ParseSwitch(L"0") == false,
        "Clear off-values must read as false");
    for (const auto* value : { L"flase", L"ture", L"2", L"", L"enabled", L"true1", L"t" }) {
        Check(!IniValues::ParseSwitch(value), "Anything else is not a switch value");
    }

    // INI numbers must not follow the process locale: a comma-decimal locale still reads "2.0".
    Check(std::setlocale(LC_ALL, "de-DE") != nullptr, "The comma-decimal test locale must be available");
    Check(std::wcstod(L"2.5", nullptr) == 2.0, "The test locale must make the C library stop at a decimal point");
    Check(IniValues::ParseNumber(L"2.0") == 2.0 && IniValues::ParseNumber(L"0.25") == 0.25 &&
              IniValues::ParseNumber(L"50") == 50.0 && IniValues::ParseNumber(L"+60") == 60.0 &&
              IniValues::ParseNumber(L"-1.5") == -1.5,
        "Decimal numbers must parse with a point in any locale");
    for (const auto* value : { L"2,0", L"", L"abc", L"2.0x", L"1 2", L"+", L"+-5", L"--5", L"２" }) {
        Check(!IniValues::ParseNumber(value), "Non-numeric values must be rejected");
    }
    std::setlocale(LC_ALL, "C");

    // The menu part of the gameplay gate: the loading and main menus by their events, with one
    // reading of the UI after each load.
    {
        MenuLatch latch;
        Check(latch.Blocked(), "The gate is closed until the UI has been read once");
        latch.SetMain(true);
        latch.SetLoading(true);
        latch.SetMain(false);
        Check(latch.Blocked(), "Events alone do not open the gate before the first reading");
        latch.Sync(latch.Ask(), true, false);
        Check(latch.Blocked(), "A reading that finds the loading menu open keeps the gate closed");
        latch.SetLoading(false);
        Check(!latch.Blocked(), "The loading menu closing opens the gate without another reading");

        latch.SetLoading(true);
        Check(latch.Blocked(), "The loading menu opening closes the gate at once");
        latch.SetLoading(false);
        latch.SetMain(true);
        Check(latch.Blocked(), "The main menu opening closes the gate at once");
        latch.SetMain(false);
        Check(!latch.Blocked(), "The main menu closing opens it again");

        // A reading that was taken while the loading menu was open, applied after its close event.
        latch.SetLoading(true);
        const auto early = latch.Ask();
        latch.SetLoading(false);
        latch.Sync(early, true, false);
        Check(!latch.Blocked(), "A reading cannot overrule a menu event that arrived after it began");

        // The same for the other menu, while the reading still sets the menu no event spoke of.
        const auto mixed = latch.Ask();
        latch.SetMain(true);
        latch.Sync(mixed, true, false);
        Check(latch.Blocked(), "The reading sets the menu that had no event since it began");
        latch.SetMain(false);
        Check(latch.Blocked(), "and that menu keeps the gate closed after the other one closed");
        latch.SetLoading(false);
        Check(!latch.Blocked(), "until its own close event arrives");

        // A missed close event is put right by the reading after the next load.
        latch.SetLoading(true);
        latch.Sync(latch.Ask(), false, false);
        Check(!latch.Blocked(), "A reading opens a gate that a missed close event left closed");
    }

    // Logs of earlier sessions: the previous log is moved to a folder under its time, only the newest are kept.
    {
        std::tm time{};
        time.tm_year = 126;
        time.tm_mon = 10;
        time.tm_mday = 12;
        time.tm_hour = 14;
        time.tm_min = 5;
        time.tm_sec = 9;
        Check(LogHistory::DatedStem("Plugin", time) == "Plugin-20261112-140509", "A kept log is named after the date and time");
        Check(LogHistory::IsKeptLog("Plugin", "Plugin-20261112-140509.log") && LogHistory::IsKeptLog("Plugin", "Plugin-20261112-140509-2.log"),
            "Kept logs are recognised by their name");
        Check(!LogHistory::IsKeptLog("Plugin", "Plugin.log") && !LogHistory::IsKeptLog("Plugin", "PluginX-20261112-140509.log") &&
                  !LogHistory::IsKeptLog("Plugin", "Plugin-20261112-140509.txt") && !LogHistory::IsKeptLog("Plugin", "Plugin-2026111-140509.log") &&
                  !LogHistory::IsKeptLog("Plugin", "Plugin-20261112-140509-old.log"),
            "The current log and other files are not taken for kept logs");

        namespace fs = std::filesystem;
        const auto folder = fs::temp_directory_path() / "apb-log-history-test";
        std::error_code error;
        fs::remove_all(folder, error);
        fs::create_directories(folder);
        const auto write = [&folder](const char* name, const char* text) { std::ofstream(folder / name) << text; };
        const auto kept = folder / "Plugin";

        Check(LogHistory::Keep(folder, "Plugin", 3).kept.empty() && !fs::exists(kept), "Without a previous log nothing is kept and no folder is made");
        write("Plugin.log", "");
        Check(LogHistory::Keep(folder, "Plugin", 3).kept.empty() && fs::exists(folder / "Plugin.log"), "An empty log is left for the next session");

        write("Plugin.log", "session");
        // Where builds before the folder left them.
        write("Plugin-20260101-000000.log", "oldest");
        write("Plugin-20260102-000000.log", "older");
        write("Plugin-20260103-000000.log", "old");
        write("Other-20260101-000000.log", "another plugin");
        write("Plugin-notes.log", "not a kept log");
        const auto result = LogHistory::Keep(folder, "Plugin", 3);
        Check(!result.kept.empty() && fs::exists(result.kept) && !fs::exists(folder / "Plugin.log") && result.problem.empty(),
            "The previous log is moved aside");
        Check(result.kept.parent_path() == kept && result.kept.lexically_relative(folder) == fs::path("Plugin") / result.kept.filename(),
            "into the folder of its own");
        Check(!fs::exists(folder / "Plugin-20260102-000000.log") && !fs::exists(folder / "Plugin-20260103-000000.log"),
            "together with the logs earlier builds left beside it");
        Check(LogHistory::IsKeptLog("Plugin", result.kept.filename().string()), "under a dated name");
        Check(result.removed == 1 && !fs::exists(folder / "Plugin-20260101-000000.log") && !fs::exists(kept / "Plugin-20260101-000000.log") &&
                  fs::exists(kept / "Plugin-20260102-000000.log") && fs::exists(kept / "Plugin-20260103-000000.log"),
            "Only the oldest kept log beyond the limit is deleted");
        Check(fs::exists(folder / "Other-20260101-000000.log") && fs::exists(folder / "Plugin-notes.log"), "Files of other names are not touched");

        // Another plugin's file whose name the narrow code page cannot hold must not stop the clean-up,
        // and a second log of the same second sorts after the first.
        std::ofstream(folder / fs::path(L"\U0001F600 other plugin.log")) << "x";
        std::ofstream(kept / fs::path(L"\U0001F600 other plugin.log")) << "x";
        write("Plugin.log", "next session");
        const auto second = LogHistory::Keep(folder, "Plugin", 3);
        Check(second.problem.empty() && !second.kept.empty() && second.kept != result.kept, "A folder with such a name is handled without a problem");
        Check(second.removed == 1 && !fs::exists(kept / "Plugin-20260102-000000.log") && fs::exists(kept / "Plugin-20260103-000000.log") &&
                  fs::exists(result.kept) && fs::exists(second.kept),
            "The oldest kept log goes, the two newest stay");
        Check(fs::exists(folder / fs::path(L"\U0001F600 other plugin.log")) && fs::exists(kept / fs::path(L"\U0001F600 other plugin.log")),
            "and the files of other names are still there");
        Check(LogHistory::IsKeptLog<wchar_t>("Plugin", L"Plugin-20261112-140509-9.log") && !LogHistory::IsKeptLog<wchar_t>("Plugin", L"Plugin-20261112-140509-1.log") &&
                  !LogHistory::IsKeptLog<wchar_t>("Plugin", L"Plugin-20261112-14050\u0E59.log"),
            "Names are checked in the file system's characters");

        // Keeping none means leaving everything alone.
        write("Plugin.log", "kept nowhere");
        const auto none = LogHistory::Keep(folder, "Plugin", 0);
        Check(none.kept.empty() && none.removed == 0 && fs::exists(folder / "Plugin.log") && fs::exists(second.kept), "With zero logs to keep nothing is moved or deleted");

        // A log another program holds open cannot be renamed; it is copied, as the new session empties it.
        // An earlier log held open stays where it is and is reported, and the previous one is still kept.
        write("Plugin.log", "held open");
        write("Plugin-20260104-000000.log", "earlier, held open");
        {
            std::ifstream held(folder / "Plugin.log");
            std::ifstream heldEarlier(folder / "Plugin-20260104-000000.log");
            const auto locked = LogHistory::Keep(folder, "Plugin", 4);
            Check(locked.kept.parent_path() == kept && fs::file_size(locked.kept) == 9 && fs::exists(folder / "Plugin.log"),
                "A log that cannot be moved is copied");
            Check(!locked.problem.empty() && fs::exists(folder / "Plugin-20260104-000000.log"),
                "An earlier log that cannot be moved is left in place and reported");
        }
        // Nobody may read this one: it can be neither moved nor copied.
        {
            std::FILE* const exclusive = _wfsopen((folder / "Plugin.log").c_str(), L"r", _SH_DENYRW);
            Check(exclusive != nullptr, "The log can be opened for this test alone");
            const auto locked = LogHistory::Keep(folder, "Plugin", 4);
            std::fclose(exclusive);
            Check(locked.kept.empty() && locked.problem.starts_with("the previous log could not be kept"),
                "A log that cannot be moved or copied is reported");
            Check(fs::exists(kept / "Plugin-20260104-000000.log"), "An earlier log is moved at the next launch after it was let go");
        }

        // A subdirectory that looks like a kept log name is skipped without stopping cleanup.
        fs::create_directories(folder / "Plugin-20260101-000001.log", error);
        fs::create_directories(kept / "Plugin-20260101-000002.log", error);
        write("Plugin.log", "with dir");
        const auto withDir = LogHistory::Keep(folder, "Plugin", 3);
        Check(withDir.problem.empty() && !withDir.kept.empty() && withDir.removed == 2 &&
                  fs::is_directory(folder / "Plugin-20260101-000001.log") && fs::is_directory(kept / "Plugin-20260101-000002.log"),
            "Subdirectories with matching names are ignored and do not stop cleanup");

        // An earlier log whose name is taken in the folder stays where it is; neither file is lost.
        const auto taken = withDir.kept.filename();
        std::ofstream(folder / taken) << "left beside";
        const auto collision = LogHistory::Keep(folder, "Plugin", 3);
        Check(collision.problem.empty() && fs::file_size(folder / taken) == 11 && fs::file_size(withDir.kept) == 8,
            "A log of the same name is not replaced");
        fs::remove(folder / taken, error);

        // A file where the folder should be: the logs are kept beside the current one, and the result says so.
        fs::remove_all(kept, error);
        write("Plugin", "a file");
        write("Plugin.log", "no folder");
        write("Plugin-20260101-000000.log", "oldest");
        write("Plugin-20260102-000000.log", "older");
        const auto blocked = LogHistory::Keep(folder, "Plugin", 2);
        Check(blocked.kept.parent_path() == folder && fs::file_size(blocked.kept) == 9 && !blocked.problem.empty() && fs::is_regular_file(kept),
            "Without the folder the previous log is kept in the log folder");
        Check(blocked.removed == 1 && !fs::exists(folder / "Plugin-20260101-000000.log") && fs::exists(folder / "Plugin-20260102-000000.log"),
            "and only the newest of the logs there are kept as well");

        const auto missing = LogHistory::Keep(folder / "does-not-exist", "Plugin", 3);
        Check(missing.kept.empty() && missing.removed == 0, "A folder that does not exist changes nothing");
        fs::remove_all(folder, error);
    }

    // The names in a slow-frame report.
    Check(SlowFrameReport::Summarize({}, 12) == "none", "A batch without tasklets reports none");
    Check(SlowFrameReport::Summarize({ "B.g", "A.f", "B.g", "", "A.f", "B.g" }, 12) == "B.g x3, A.f x2, (unknown)",
        "Names are counted, the most frequent first, unknown ones named so");
    Check(SlowFrameReport::Summarize({ "", "" }, 12) == "(unknown) x2",
        "Multiple unknown names collapse into one count");
    Check(SlowFrameReport::Summarize({ "A.f", "B.g", "C.h", "D.i" }, 2) == "A.f, B.g (+2 more)",
        "Equal counts keep their order and the rest is counted");

    // The lines written when extra cycles start and stop. Each frame calls Quiet, then Begin and Count
    // when it runs extra cycles, as RunExtraCycles does.
    {
        using namespace std::chrono_literals;
        using StretchReport::Clock;
        StretchReport::Tracker tracker;
        // The clock's epoch is an ordinary time, not "no extra cycle yet".
        const Clock::time_point t0{};
        const auto frame = [&tracker](Clock::time_point now, unsigned cycles) {
            Check(!tracker.Quiet(now), "No stretch ends in a frame that runs extra cycles in this sequence");
            const auto start = tracker.Begin(now);
            tracker.Count(cycles);
            return start;
        };
        const auto first = frame(t0, 2);
        Check(first && first->first && first->quietSeconds == 0.0, "The first extra cycle of a session is reported as the first");
        Check(!frame(t0 + 16ms, 1), "The next frame of the same stretch is not reported, even at the clock's epoch");
        Check(!frame(t0 + 20s, 1), "Frames within the quiet gap continue the stretch");
        // 25 s after the last extra cycle and 45 s after the first: the gap counts from the last one.
        Check(!tracker.Quiet(t0 + 45s), "The quiet gap is measured from the last extra cycle, not the first");
        Check(!tracker.Quiet(t0 + 50s - 1ms), "Just under the quiet gap the stretch goes on");
        const auto ended = tracker.Quiet(t0 + 50s);
        Check(ended && Near(ended->sinceLastSeconds, 30.0, 1e-9) && Near(ended->lengthSeconds, 20.0, 1e-9) &&
                  ended->frames == 3 && ended->cycles == 4,
            "A whole quiet gap ends the stretch with its length, frames and cycles");
        Check(!tracker.Quiet(t0 + 60s), "An ended stretch is reported once");
        const auto again = frame(t0 + 65500ms, 1);
        Check(again && !again->first && Near(again->quietSeconds, 45.5, 1e-9),
            "Extra cycles after the quiet gap start a new stretch with the real length of the gap");
        const auto atLoad = tracker.Reset(t0 + 66s);
        Check(atLoad && Near(atLoad->sinceLastSeconds, 0.5, 1e-9) && atLoad->lengthSeconds == 0.0 && atLoad->frames == 1 &&
                  atLoad->cycles == 1,
            "A load ends a running stretch");
        Check(!tracker.Reset(t0 + 67s), "A load without a running stretch ends nothing");
        const auto afterLoad = frame(t0 + 67s, 1);
        Check(afterLoad && afterLoad->first && afterLoad->quietSeconds == 0.0,
            "The first extra cycle after a load is reported as the first again");
        Check(tracker.Quiet(t0 + 120s).has_value(), "That stretch ends after its own quiet gap");
        Check(!tracker.Reset(t0 + 121s), "A load after the stretch ended ends nothing");
        const auto afterLongGap = frame(t0 + 122s, 1);
        Check(afterLongGap && afterLongGap->first, "After a load the start is the first one, whatever the gap before it");

        // Begin without Quiet first (not what RunExtraCycles does) still starts a new stretch after
        // the quiet gap; only the end line of the old one is lost.
        StretchReport::Tracker unchecked;
        (void)unchecked.Begin(t0);
        const auto restarted = unchecked.Begin(t0 + 40s);
        Check(restarted && !restarted->first && Near(restarted->quietSeconds, 40.0, 1e-9),
            "A frame after the quiet gap starts a new stretch even when Quiet was not called");
        const auto restartedEnd = unchecked.Quiet(t0 + 70s);
        Check(restartedEnd && restartedEnd->frames == 1 && restartedEnd->lengthSeconds == 0.0,
            "The new stretch counts only its own frames");
    }

    // Call-site finder: locates E8 relative calls by resolved target, disambiguates repeated
    // callees with a prefix, and falls back to a unique prefix when another plugin already hooked
    // the call via SKSE's trampoline.
    {
        constexpr std::uintptr_t base = 0x140100000ULL;
        constexpr std::uintptr_t targetA = 0x140100500ULL;
        constexpr std::uintptr_t targetB = 0x1400FF800ULL;  // negative rel32 displacement
        constexpr std::uintptr_t trampolineTarget = 0x140200000ULL;  // outside the image below
        constexpr CallSiteFinder::Bounds image{ 0x140000000ULL, 0x140180000ULL };
        constexpr std::span<const std::int16_t> noPrefix{};

        std::vector<std::uint8_t> code(64, 0x90);
        const auto putCall = [&](std::size_t at, std::uintptr_t target) {
            code[at] = 0xE8;
            const auto disp = static_cast<std::int32_t>(
                static_cast<std::intptr_t>(target) - static_cast<std::intptr_t>(base + at + 5));
            std::memcpy(code.data() + at + 1, &disp, sizeof(disp));
        };

        // Unique unhooked call to targetA at +8 (preceded by 0x48, 0x8B, 0xCE).
        code[5] = 0x48; code[6] = 0x8B; code[7] = 0xCE;
        putCall(8, targetA);
        // Two calls to targetB at +20 and +40; only +40 has prefix 0x4D, 0x8B, 0xC4.
        code[17] = 0x48; code[18] = 0x8B; code[19] = 0xD3;
        putCall(20, targetB);
        code[37] = 0x4D; code[38] = 0x8B; code[39] = 0xC4;
        putCall(40, targetB);

        const auto uniqueA = CallSiteFinder::FindUniqueCall(base, code, targetA, noPrefix, image);
        Check(uniqueA && uniqueA->callOffset == 8 && !uniqueA->chained,
            "A single unhooked E8 call to targetA must match directly");

        // Repeated callee without prefix is ambiguous and rejected; with prefix it disambiguates.
        Check(!CallSiteFinder::FindUniqueCall(base, code, targetB, noPrefix, image),
            "Multiple E8 calls without a prefix must be rejected as ambiguous");
        constexpr std::array<std::int16_t, 4> prefixB{ 0x4D, 0x8B, 0xC4, 0xE8 };
        const auto disambigB = CallSiteFinder::FindUniqueCall(base, code, targetB, prefixB, image);
        Check(disambigB && disambigB->callOffset == 40 && !disambigB->chained,
            "Prefix must disambiguate repeated E8 calls to the same callee");
        // Another plugin hooks only the prefixed call (+40) while the unprefixed call (+20) to
        // targetB remains stock: FindUniqueCall must still recover +40 as chained.
        putCall(40, trampolineTarget);
        const auto chainedPrefixedB = CallSiteFinder::FindUniqueCall(base, code, targetB, prefixB, image);
        Check(chainedPrefixedB && chainedPrefixedB->callOffset == 40 && chainedPrefixedB->chained,
            "FindUniqueCall must chain a hooked prefixed site even when other unprefixed calls to the same target remain");
        putCall(40, targetB);

        // A prefix is required wherever one is given: the only call to targetA does not count when
        // the instructions before it differ.
        constexpr std::array<std::int16_t, 4> otherPrefix{ 0x48, 0x8B, 0xCF, 0xE8 };
        Check(!CallSiteFinder::FindUniqueCall(base, code, targetA, otherPrefix, image),
            "The only call to a target must still carry the given prefix");
        constexpr std::array<std::int16_t, 4> exactPrefixA{ 0x48, 0x8B, 0xCE, 0xE8 };
        const auto prefixedA = CallSiteFinder::FindUniqueCall(base, code, targetA, exactPrefixA, image);
        Check(prefixedA && prefixedA->callOffset == 8 && !prefixedA->chained,
            "The only call to a target with the given prefix matches directly");
        Check(!CallSiteFinder::FindExactCalls(base, code, targetB, 2, prefixB, image),
            "FindExactCalls must reject hits that do not all carry the prefix");

        // Simulate another plugin hooking targetA at +8 (changing rel32 to trampolineTarget).
        putCall(8, trampolineTarget);
        Check(!CallSiteFinder::FindUniqueCall(base, code, targetA, noPrefix, image),
            "A hooked call without a fallback prefix must not match");
        constexpr std::array<std::int16_t, 4> prefixA{ 0x48, CallSiteFinder::kWildcard, 0xCE, 0xE8 };
        const auto chainedA = CallSiteFinder::FindUniqueCall(base, code, targetA, prefixA, image);
        Check(chainedA && chainedA->callOffset == 8 && chainedA->chained,
            "A hooked call with a unique wildcard prefix must resolve as chained");
        // A call with the prefix that leads to another function of the game is not a redirected
        // stock call.
        putCall(8, 0x140120000ULL);
        Check(!CallSiteFinder::FindUniqueCall(base, code, targetA, prefixA, image),
            "A prefixed call into the game image must not be taken for a hooked stock call");
        putCall(8, trampolineTarget);

        // FindExactCalls: exact 2 hits for targetB, and chained fallback when one of the two is hooked.
        const auto bothB = CallSiteFinder::FindExactCalls(base, code, targetB, 2, noPrefix, image);
        Check(bothB && !bothB->chained && bothB->callOffsets == std::vector<std::size_t>{ 20, 40 },
            "FindExactCalls must return both unhooked call sites in order");
        // Give both targetB calls the same prefix and hook the first one.
        code[17] = 0x48; code[18] = 0x8D; code[19] = 0x54;
        code[37] = 0x48; code[38] = 0x8D; code[39] = 0x54;
        putCall(20, trampolineTarget);
        constexpr std::array<std::int16_t, 4> popLikePrefix{ 0x48, 0x8D, 0x54, 0xE8 };
        const auto chainedBoth = CallSiteFinder::FindExactCalls(base, code, targetB, 2, popLikePrefix, image);
        Check(chainedBoth && chainedBoth->chained && chainedBoth->callOffsets == std::vector<std::size_t>{ 20, 40 },
            "FindExactCalls must recover both sites via prefix when one was hooked");
        // A stock call without the prefix stays while two prefixed calls lead elsewhere: the stock
        // call would be dropped, so nothing is accepted.
        code[37] = 0x90;
        code[50] = 0x48; code[51] = 0x8D; code[52] = 0x54;
        putCall(53, trampolineTarget);
        Check(!CallSiteFinder::FindExactCalls(base, code, targetB, 2, popLikePrefix, image),
            "FindExactCalls must not drop a remaining stock call for other prefixed calls");

        // Truncated E8 at the very end of the buffer must not match.
        std::vector<std::uint8_t> shortCode{ 0x48, 0x8B, 0xCE, 0xE8, 0x00 };
        Check(!CallSiteFinder::FindUniqueCall(base, shortCode, targetA, prefixA, image),
            "An E8 call without room for its 4-byte displacement must be rejected");
    }

    std::cout << "Catch-up policy checks passed\n";
}
