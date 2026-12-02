#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

// When extra cycles start and stop, written to the log at once. The periodic report says how many
// extra cycles ran in its period, not when; a crash late in a period loses that line, so the log
// cannot tell whether catch-up was running just before it. A stretch starts with the first extra
// cycle after the game started or a load (a save load, a new game or a closed loading screen), or
// after at least `quietGap` without any, and ends after `quietGap` without any or at a load. A log
// whose last stretch has a start line and no end line was cut off within `quietGap` of an extra
// cycle, as long as the VM kept updating. Kept apart from the hooks so that the unit tests cover it.
namespace StretchReport
{
    using Clock = std::chrono::steady_clock;

    // Extra cycles that resume after at least this long without any start a new stretch, and a
    // stretch without an extra cycle for this long has ended. Wall-clock time: a pause or a menu
    // counts.
    constexpr auto quietGap = std::chrono::seconds(30);

    struct Start
    {
        // No extra cycle has run since the game started or the last load.
        bool first;
        // How long no extra cycle had run; zero when `first`.
        double quietSeconds;
    };

    struct End
    {
        // From the last extra cycle of the stretch to when its end was noticed.
        double sinceLastSeconds;
        // From the first to the last extra cycle of the stretch.
        double lengthSeconds;
        std::uint64_t frames;
        std::uint64_t cycles;
    };

    class Tracker
    {
    public:
        // A frame is about to run its first extra cycle. Returns the start to report when this frame
        // begins a stretch; nothing while the stretch goes on. Call Quiet with the same time first,
        // so that a stretch that has ended is reported before the next one starts.
        [[nodiscard]] std::optional<Start> Begin(Clock::time_point now)
        {
            std::optional<Start> start;
            if (!last_) {
                start = Start{ true, 0.0 };
            } else if (!active_ || now - *last_ >= quietGap) {
                start = Start{ false, Seconds(now - *last_) };
            }
            if (start) {
                active_ = true;
                startedAt_ = now;
                frames_ = 0;
                cycles_ = 0;
            }
            last_ = now;
            ++frames_;
            return start;
        }

        // The frame that called Begin ran this many extra cycles.
        void Count(unsigned cycles) { cycles_ += cycles; }

        // Any VM update. Returns the end to report when no extra cycle has run for `quietGap`.
        [[nodiscard]] std::optional<End> Quiet(Clock::time_point now)
        {
            if (!active_ || now - *last_ < quietGap) {
                return std::nullopt;
            }
            active_ = false;
            return MakeEnd(now);
        }

        // A load: ends a running stretch, and the next extra cycle is reported as the first.
        [[nodiscard]] std::optional<End> Reset(Clock::time_point now)
        {
            std::optional<End> end;
            if (active_) {
                end = MakeEnd(now);
            }
            active_ = false;
            last_.reset();
            return end;
        }

    private:
        static double Seconds(Clock::duration value) { return std::chrono::duration<double>(value).count(); }

        [[nodiscard]] End MakeEnd(Clock::time_point now) const
        {
            return End{ Seconds(now - *last_), Seconds(*last_ - startedAt_), frames_, cycles_ };
        }

        std::optional<Clock::time_point> last_;
        Clock::time_point startedAt_{};
        bool active_{};
        std::uint64_t frames_{};
        std::uint64_t cycles_{};
    };
}
