#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>

// Text for the log lines that let a tester's log say what a hook site looked like: which code a
// redirected call leads to, and the bytes around a site that could not be verified. Kept apart from
// the hooks so that the unit tests cover it; nothing here reads memory it was not handed.
namespace HookDiagnostics
{
    // "48 8B CE E8": upper-case hex, one space between bytes, at most `limit` bytes.
    [[nodiscard]] inline std::string HexBytes(std::span<const std::uint8_t> bytes, std::size_t limit = 32)
    {
        static constexpr char digits[] = "0123456789ABCDEF";
        std::string text;
        const std::size_t count = bytes.size() < limit ? bytes.size() : limit;
        text.reserve(count * 3);
        for (std::size_t i = 0; i < count; ++i) {
            if (i != 0) {
                text += ' ';
            }
            text += digits[bytes[i] >> 4];
            text += digits[bytes[i] & 0xF];
        }
        return text;
    }

    // Where the code at `address` jumps when it is one of the stubs a call hook is redirected to:
    // `jmp [rip+0]` followed by the absolute address (SKSE's and CommonLibSSE's trampolines, 14
    // bytes), or a plain `jmp rel32`. `code` holds the bytes at `address`. Nothing else is decoded.
    [[nodiscard]] inline std::optional<std::uintptr_t> StubTarget(std::uintptr_t address, std::span<const std::uint8_t> code)
    {
        static constexpr std::uint8_t absoluteJump[]{ 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
        if (code.size() >= sizeof(absoluteJump) + sizeof(std::uint64_t) &&
            std::memcmp(code.data(), absoluteJump, sizeof(absoluteJump)) == 0) {
            std::uint64_t target{};
            std::memcpy(&target, code.data() + sizeof(absoluteJump), sizeof(target));
            return static_cast<std::uintptr_t>(target);
        }
        if (code.size() >= 5 && code[0] == 0xE9) {
            std::int32_t displacement{};
            std::memcpy(&displacement, code.data() + 1, sizeof(displacement));
            return address + 5 + static_cast<std::intptr_t>(displacement);
        }
        return std::nullopt;
    }
}
