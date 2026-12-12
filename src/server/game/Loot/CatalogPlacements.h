/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#ifndef ACORE_CATALOG_PLACEMENTS_H
#define ACORE_CATALOG_PLACEMENTS_H

#include "Define.h"
#include <array>
#include <optional>
#include <vector>

enum class CatalogPlacementProvenance : uint8
{
    Ordinary,
    Event,
    Pool,
    Mixed,
    Unknown
};

// All nonzero signed event and pool IDs observed in the accepted SQL joins.
struct CatalogPlacementMembership
{
    std::vector<int16> events;
    std::vector<uint32> pools;
    bool hasUnconditionalRow = false;

    void Observe(int16 event, uint32 pool);
    [[nodiscard]] CatalogPlacementProvenance Classify(bool otherRestriction) const;
};

struct CatalogPlacement
{
    uint32 spawnId;
    uint16 mapId;
    uint8 spawnMask;
    uint32 phaseMask;
    CatalogPlacementProvenance provenance;
    CatalogPlacementMembership membership;
};

struct CatalogCreaturePlacement
{
    CatalogPlacement placement;
    std::array<uint32, 3> entries; // Primary, then native multispawn alternatives.
};

struct CatalogCreatureLootAssociation
{
    uint32 spawnId;
    uint8 difficulty;
    uint32 spawnEntry;
    uint32 effectiveEntry;
    uint32 npcFlags;
    std::optional<uint32> lootId; // Zero means no root. A missing declared root is unavailable.
};

struct CatalogGameObjectPlacement
{
    CatalogPlacement placement;
    uint32 entry;
};

struct CatalogChestLootAssociation
{
    uint32 spawnId;
    std::optional<uint32> lootId;
    uint32 lockId;
    int32 questId;
};

struct CatalogPlacements
{
    std::vector<CatalogCreaturePlacement> creatures;
    std::vector<CatalogCreatureLootAssociation> creatureLoot;
    std::vector<CatalogGameObjectPlacement> gameObjects;
    std::vector<CatalogChestLootAssociation> chestLoot;
    std::vector<uint32> containerLootItems; // Native ordinary item loot roots.
};

#endif
