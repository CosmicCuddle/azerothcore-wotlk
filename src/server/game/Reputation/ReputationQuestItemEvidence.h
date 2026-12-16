// CosmicCuddle: read-only snapshot of required items before quest consumption.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ReputationQuestItemEvidence
{
// This is a candidate check only; native CanCompleteRepeatableQuest must still pass.
constexpr bool IsUnloggedRepeatableCandidate(bool logged, bool statusNone, bool methodZero,
    bool repeatable, bool periodic, bool itemOnly)
{
    return !logged && statusNone && methodZero && repeatable && !periodic && itemOnly;
}
// One-time native method-zero item hand-in: evidence only, never quest access.
// Native CanCompleteRepeatableQuest must still pass (also used by the native
// method-zero quest menu). Exclude event and periodic quests.
constexpr bool IsUnloggedOneTimeCandidate(bool logged, bool statusNone, bool methodZero,
    bool repeatable, bool periodic, bool itemOnly, bool event)
{
    return !logged && statusNone && methodZero && !repeatable && !periodic && itemOnly && !event;
}
template <std::size_t N, class HasItem>
bool ItemsPresent(std::uint32_t const (&ids)[N], std::uint32_t const (&counts)[N], HasItem hasItem)
{
    bool any = false;
    for (std::size_t i = 0; i < N; ++i)
    {
        if (!ids[i] && !counts[i])
            continue;
        if (!ids[i] || !counts[i])
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (ids[j] == ids[i])
                return false; // duplicate requirement needs separate review
        if (!hasItem(ids[i], counts[i]))
            return false;
        any = true;
    }
    return any;
}
}
