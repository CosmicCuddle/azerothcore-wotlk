/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#ifndef ACORE_CATALOG_WORLD_SOURCES_H
#define ACORE_CATALOG_WORLD_SOURCES_H

#define COSMIC_PB65_CALLER_SOURCE_CATALOG 1

#include "CatalogStartupSources.h"
#include "CatalogWorldGeneration.h"

struct CatalogVendorRequirements
{
    uint32 sellerEntry;
    uint32 itemId;
    uint32 extendedCostId;
    std::array<uint32, MAX_ITEM_EXTENDED_COST_REQUIREMENTS> requiredCounts{};
    uint32 honor = 0;
    uint32 arena = 0;
    uint32 arenaRating = 0;
    uint32 arenaSlot = 0;
    bool conditioned = false;
};

struct CatalogTrainerRequirements
{
    uint32 entry;
    uint32 spell;
    uint32 type;
    uint32 requirement;
    uint32 money;
    uint32 skill;
    uint32 rank;
    std::array<uint32, 3> requiredAbilities;
    uint8 level;
};

enum class CatalogEntranceFact : uint8
{
    Item,
    RewardedQuest,
    Achievement
};
enum class CatalogEntranceTeam : uint8
{
    All,
    Alliance,
    Horde
};

struct CatalogEntranceRequirement
{
    CatalogEntranceFact fact;
    CatalogEntranceTeam team;
    uint32 id;
};

struct CatalogLocationRequirements
{
    uint32 map;
    uint8 difficulty;
    uint32 expansion;
    bool raid;
    bool dungeon;
    bool constrained;
    uint8 minLevel;
    uint8 maxLevel;
    std::vector<CatalogEntranceRequirement> personal{};
};

struct CatalogWorldSources
{
    std::shared_ptr<CatalogStartupSources const> startup;
    CatalogPlacements placements;
    CatalogAcquisition acquisition;
    std::vector<CatalogQuestStarter> questEnders;
    std::vector<uint32> questsWithExtraConditions;
    std::vector<CatalogVendorRequirements> vendorRequirements;
    std::vector<CatalogTrainerRequirements> trainerRequirements;
    std::vector<CatalogLocationRequirements> locations;
    std::vector<uint32> disabledLootItems;
    std::vector<uint32> disabledCraftSpells;
    float referenceLootRate = 0.0f;
    bool referenceRollEnabled = false;
    std::vector<uint32> zeroRateLootItems{};
};

#endif
