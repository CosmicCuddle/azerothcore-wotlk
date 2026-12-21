#pragma once

#include "LootGroupPreimage.h"
#include <cstdint>
#include <vector>

namespace Acore::LootPolicy
{
struct CreatureDeathLootPlan
{
    std::uint32_t primary = 0;
    std::uint32_t secondary = 0;
    std::uint8_t replacedGroup = 0;
    std::vector<ExpectedPlainRow> expectedGroup;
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
    if (!plan.primary || plan.primary == plan.secondary ||
        (plan.replacedGroup == 0) != plan.expectedGroup.empty())
        return false;
    if (!checkItem(plan.primary) || (plan.secondary && !checkItem(plan.secondary)))
        return false;
    return !plan.replacedGroup || checkGroup(plan.replacedGroup, plan.expectedGroup);
}

// Only the native reward-authorized creature death caller may request a plan.
constexpr bool EligibleCreatureDeathSource(bool deathCall, bool creatureStore, bool personal,
    bool normalMode, bool exactSource, bool staticSpawn, bool summon, bool pet, bool freshLoot)
{
    return deathCall && creatureStore && !personal && normalMode && exactSource &&
        staticSpawn && !summon && !pet && freshLoot;
}
}
