#pragma once

#include "LootGroupPreimage.h"
#include <cstdint>
#include <vector>
#include <utility>

namespace Acore::LootPolicy
{
struct CreatureDeathLootPlan
{
    std::uint32_t primary = 0;
    std::uint32_t secondary = 0;
    std::uint8_t replacedGroup = 0;
    std::vector<ExpectedPlainRow> expectedGroup;
    // Ordinary-only offer: exact existing direct rows, without quality multiplier.
    std::vector<ExpectedPlainRow> fixedRateRows = {};
    // Optional ordinary-creature rare selection. Never a boss replacement.
    std::uint32_t ordinaryRare = 0;
};

// Validate every offered change before touching the actual corpse loot.
// No offer or competing offers leave the normal loot generator authoritative.
template <typename CheckItem, typename CheckGroup>
bool ValidateCreatureDeathLootPlan(std::vector<CreatureDeathLootPlan> const& offers,
    CheckItem&& checkItem, CheckGroup&& checkGroup)
{
    if (offers.size() != 1)
        return false;
    auto const& plan = offers.front();
    if (plan.ordinaryRare || !plan.fixedRateRows.empty() || !plan.primary || plan.primary == plan.secondary ||
        (plan.replacedGroup == 0) != plan.expectedGroup.empty())
        return false;
    if (!checkItem(plan.primary) || (plan.secondary && !checkItem(plan.secondary)))
        return false;
    return !plan.replacedGroup || checkGroup(plan.replacedGroup, plan.expectedGroup);
}


// Fixed-rate offers cannot replace boss rewards or suppress a group.
// Optional rare delivery is validated separately after the fixed-rate offer. Competing
// providers, invalid rows and missing templates retain native processing.
template <typename CheckItem, typename CheckRows>
bool ValidateCreatureDeathFixedRates(std::vector<CreatureDeathLootPlan> const& offers,
    CheckItem&& checkItem, CheckRows&& checkRows)
{
    if (offers.size() != 1)
        return false;
    auto const& plan = offers.front();
    if (plan.primary || plan.secondary || plan.replacedGroup || !plan.expectedGroup.empty() ||
        plan.fixedRateRows.empty() || plan.fixedRateRows.size() > 16)
        return false;
    for (auto const& want : plan.fixedRateRows)
    {
        if (!want.itemId || !(want.chance > 0.0f && want.chance < 100.0f) || !checkItem(want.itemId))
            return false;
        unsigned matches = 0;
        for (auto const& other : plan.fixedRateRows)
            if (other.itemId == want.itemId)
                ++matches;
        if (matches != 1)
            return false;
    }
    return checkRows(plan.fixedRateRows);
}

// Return exact direct-row identities, not item-ID overrides propagated to references.
template <typename Rows, typename Out>
bool MatchFixedRateRows(Rows const& entries, std::vector<ExpectedPlainRow> const& expected,
    std::uint16_t lootMode, Out& out)
{
    out.clear();
    if (!lootMode || expected.empty())
        return false;
    Out candidate;
    for (auto const& want : expected)
    {
        typename Out::value_type match = nullptr;
        for (auto const* row : entries)
        {
            if (!row)
                return false;
            if (row->itemid != want.itemId || row->reference)
                continue;
            if (match || row->needs_quest || row->groupid || row->lootmode != lootMode ||
                row->mincount != 1 || row->maxcount != 1 || !row->conditions.empty() ||
                row->chance != want.chance)
                return false;
            match = row;
        }
        if (!match)
            return false;
        candidate.push_back(match);
    }
    out = std::move(candidate);
    return true;
}

// Only the native reward-authorized creature death caller may request a plan.
constexpr bool EligibleCreatureDeathSource(bool deathCall, bool creatureStore, bool personal,
    bool normalMode, bool exactSource, bool staticSpawn, bool summon, bool pet, bool freshLoot)
{
    return deathCall && creatureStore && !personal && normalMode && exactSource &&
        staticSpawn && !summon && !pet && freshLoot;
}
}
