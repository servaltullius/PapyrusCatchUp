#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>

namespace WorkTiming
{
    struct Totals
    {
        std::uint64_t sumNS{};
        std::uint64_t maxNS{};
        std::uint64_t maxQueue{};
        std::uint64_t maxOverflow{};
    };

    class Accumulator
    {
    public:
        void Add(std::uint64_t elapsedNS, std::uint64_t queue = 0, std::uint64_t overflow = 0) noexcept
        {
            const std::lock_guard guard(lock);
            totals.sumNS += elapsedNS;
            totals.maxNS = std::max(totals.maxNS, elapsedNS);
            totals.maxQueue = std::max(totals.maxQueue, queue);
            totals.maxOverflow = std::max(totals.maxOverflow, overflow);
        }

        [[nodiscard]] Totals Take() noexcept
        {
            const std::lock_guard guard(lock);
            return std::exchange(totals, {});
        }

    private:
        // A sample's sum and maxima stay together across a reporting boundary.
        std::mutex lock;
        Totals totals{};
    };
}
