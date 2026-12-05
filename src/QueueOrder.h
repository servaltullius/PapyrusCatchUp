#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// The order the native-call queue must have after an extra cycle that moved waiting calls behind
// the others (the skip rule, VMCatchUp::SetSkipBlocked). Kept apart from the hooks so that it can be
// checked without the game.
namespace QueueOrder
{
    struct SkipCandidate
    {
        bool isCall{};
        bool hasStack{};
        bool mustWait{};
        bool verifiedRead{};
    };

    enum class Source { kLinked, kOverflow };
    enum class SkipAction { kRun, kMoveBehind, kStop };

    // Whether the message now at the front of the native-call queue may run during a skip-rule
    // extra cycle. While no waiting call has been moved behind yet (`overtaking == false`), the
    // front runs in stock order under the normal accelerate rule. Once at least one waiting call
    // has been skipped (`overtaking == true`), only a verified read-only native call (`isCall` and
    // `verifiedRead`) may overtake it; state-changing calls, unverified calls and latent returns
    // stay behind the skipped calls in their original relative order.
    [[nodiscard]] constexpr bool MayRunInSkipCycle(SkipCandidate candidate, bool overtaking) noexcept
    {
        if (!candidate.hasStack || candidate.mustWait) {
            return false;
        }
        return !overtaking || (candidate.isCall && candidate.verifiedRead);
    }

    // Only the linked queue can rotate. Promoting a waiting overflow entry to the list would put
    // it ahead of later linked arrivals that the stock pop would take first.
    [[nodiscard]] constexpr SkipAction DecideSkipAction(SkipCandidate candidate, bool overtaking, Source source) noexcept
    {
        if (MayRunInSkipCycle(candidate, overtaking)) {
            return SkipAction::kRun;
        }
        if (candidate.hasStack && source == Source::kLinked) {
            return SkipAction::kMoveBehind;
        }
        return SkipAction::kStop;
    }

    // `queued`: the calls as they stand in the queue after the cycle, by key. `moved`: the calls the
    // cycle moved behind, in the order it moved them, which is the order they had among themselves.
    // Returns indices into `queued`: first the moved calls in that order, then every other call as
    // it stands. The others are calls the cycle never reached and calls that were queued while it
    // ran; both stood behind the moved calls before the cycle or did not exist yet, so the result is
    // the queue as it was, without the calls that ran and with the new calls at the end.
    // A moved call that is not in `queued` is left out; a key that occurs twice keeps its place.
    //
    // Writes into `order` and uses `taken` as scratch; neither allocates when its capacity already
    // covers `queued`, which matters to the caller that holds the VM's queue lock. The search is
    // linear per moved call: the linked queue is bounded by the engine's node pool and few calls
    // are moved, and the rebuild this serves is rare.
    template <class Key>
    void Restored(std::span<const Key> queued, std::span<const Key> moved, std::vector<std::size_t>& order,
        std::vector<std::uint8_t>& taken)
    {
        order.clear();
        taken.assign(queued.size(), 0);
        for (const auto& key : moved) {
            const auto found = std::ranges::find(queued, key);  // the first one with this key
            if (found == queued.end()) {
                continue;
            }
            const auto index = static_cast<std::size_t>(found - queued.begin());
            if (taken[index] == 0) {
                taken[index] = 1;
                order.push_back(index);
            }
        }
        for (std::size_t i = 0; i < queued.size(); ++i) {
            if (taken[i] == 0) {
                order.push_back(i);
            }
        }
    }

    template <class Key>
    [[nodiscard]] std::vector<std::size_t> Restored(std::span<const Key> queued, std::span<const Key> moved)
    {
        std::vector<std::size_t> order;
        std::vector<std::uint8_t> taken;
        order.reserve(queued.size());
        Restored(queued, moved, order, taken);
        return order;
    }
}
