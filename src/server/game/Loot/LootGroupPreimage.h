#pragma once

#include <cstdint>
#include <vector>

namespace Acore::LootPolicy
{
struct ExpectedPlainRow
{
    std::uint32_t itemId;
    float chance;
};

// Read-only, order-independent comparison. Reject drift rather than silently
// suppressing a group that now contains unrelated, conditional or quest loot.
// The caller must separately validate the loot store, source and group identity.
template <typename Rows>
bool MatchesExactPlainGroup(Rows const& explicitRows, Rows const& equalRows,
    std::uint8_t groupId, std::uint16_t lootMode,
    std::vector<ExpectedPlainRow> const& expected)
{
    if (!groupId || !lootMode || expected.empty() || !equalRows.empty() ||
        explicitRows.size() != expected.size())
        return false;

    for (auto const& want : expected)
    {
        if (!want.itemId || !(want.chance > 0.0f && want.chance <= 100.0f))
            return false;
        unsigned expectedMatches = 0;
        for (auto const& other : expected)
            if (other.itemId == want.itemId)
                ++expectedMatches;
        if (expectedMatches != 1)
            return false;

        unsigned actualMatches = 0;
        for (auto const* row : explicitRows)
        {
            if (!row || !row->itemid || row->reference || row->needs_quest ||
                row->groupid != groupId || row->lootmode != lootMode ||
                row->mincount != 1 || row->maxcount != 1 || !row->conditions.empty())
                return false;
            if (row->itemid == want.itemId && row->chance == want.chance)
                ++actualMatches;
        }
        if (actualMatches != 1)
            return false;
    }
    return true;
}
}
