// CosmicCuddle: read-only snapshot of required items before quest consumption.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ReputationQuestItemEvidence
{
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
