/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogPlacements.h"
#include "CatalogStartupSources.h"
#include "DBCStores.h"
#include "GameEventMgr.h"
#include "ObjectMgr.h"
#include "PoolMgr.h"
#include <algorithm>
#include <tuple>
#include <unordered_set>
#include <utility>

void CatalogPlacementMembership::Observe(int16 event, uint32 pool)
{
    if (event && std::ranges::find(events, event) == events.end())
        events.push_back(event);
    if (pool && std::ranges::find(pools, pool) == pools.end())
        pools.push_back(pool);
    hasUnconditionalRow |= !event && !pool;
}

CatalogPlacementProvenance CatalogPlacementMembership::Classify(bool otherRestriction) const
{
    if ((!events.empty() && !pools.empty()) || (hasUnconditionalRow && (!events.empty() || !pools.empty())))
        return CatalogPlacementProvenance::Mixed;
    if (!events.empty())
        return CatalogPlacementProvenance::Event;
    if (!pools.empty())
        return poolEvents.empty() ? CatalogPlacementProvenance::Pool : CatalogPlacementProvenance::EventPool;
    return hasUnconditionalRow && !otherRestriction ? CatalogPlacementProvenance::Ordinary
                                                    : CatalogPlacementProvenance::Unknown;
}

void ObjectMgr::CatalogPlacementJoin::Observe(SpawnData const& spawn, uint32 spawnEntry, int16 event, uint32 pool,
                                              uint32 rawPhaseMask, bool absentEvent, bool absentPool)
{
    consistent &= (absentEvent || event != 0) && (absentPool || pool != 0);
    if (entry)
        consistent &=
            entry == spawnEntry && mapId == spawn.mapid && spawnMask == spawn.spawnMask && phaseMask == rawPhaseMask;
    entry = spawnEntry;
    mapId = spawn.mapid;
    spawnMask = spawn.spawnMask;
    phaseMask = rawPhaseMask;
    membership.Observe(event, pool);
}

namespace
{
bool ValidCatalogSpawnMask(SpawnData const& spawn, bool transport)
{
    if (!sMapStore.LookupEntry(spawn.mapid))
        return false;
    // Native placement gives transport maps their own spawn context instead of requiring MapDifficulty rows.
    if (transport)
        return true;
    if (!spawn.spawnMask || spawn.spawnMask >> MAX_DIFFICULTY)
        return false;
    for (uint8 diff = 0; diff < MAX_DIFFICULTY; ++diff)
        if ((spawn.spawnMask & (1u << diff)) && !GetMapDifficultyData(spawn.mapid, Difficulty(diff)))
            return false;
    return true;
}

struct CatalogCreatureDifficulty
{
    CreatureTemplate const* info;
    bool valid;
    uint8 selected;
};

// Match Creature::InitEntry for a non-pet. A broken declared template cannot supply catalog evidence,
// even though gameplay can proceed with the native fallback.
CatalogCreatureDifficulty ResolveCatalogCreatureDifficulty(ObjectMgr const& objects, CreatureTemplate const& normal,
                                                           uint8 difficulty, bool raid)
{
    bool valid = true;
    for (uint8 diff = difficulty; diff > 0;)
    {
        if (uint32 entry = normal.DifficultyEntry[diff - 1])
        {
            if (auto const* info = objects.GetCreatureTemplate(entry))
                return {info, valid, diff};
            valid = false;
        }
        if (diff >= RAID_DIFFICULTY_10MAN_HEROIC && raid)
            diff -= 2;
        else
            --diff;
    }
    return {&normal, valid, 0};
}

std::optional<uint32> VerifyLootRoot(LootStore const& store, uint32 root)
{
    if (root && !store.HaveLootFor(root))
        return std::nullopt;
    return root;
}
} // namespace

std::optional<CatalogPlacements> ObjectMgr::CopyCatalogPlacements() const
{
    if (!GetCatalogStartupSources())
        return std::nullopt;
    for (auto const* receipt : {&_catalogCreatureTemplates, &_catalogGameObjectTemplates, &_catalogItemTemplates,
                                &_catalogCreaturePlacements, &_catalogCreatureAlternates, &_catalogGameObjectPlacements,
                                &_catalogSpawnGroups, &_catalogLinkedRespawns, &_catalogInstanceEncounters})
        if (!receipt->IsComplete())
            return std::nullopt;

    auto const* poolEvents = sGameEventMgr->GetCatalogPoolEvents();
    if (!poolEvents)
        return std::nullopt;

    auto const copyPlacement = [&](CatalogPlacementJoin const& join, SpawnData const& spawn, uint32 entry,
                                   ObjectGuid guid, uint32 nativePool, bool otherRestriction)
    {
        CatalogPlacementMembership membership = join.membership;
        if (nativePool && std::ranges::find(membership.pools, nativePool) == membership.pools.end())
            membership.pools.push_back(nativePool);
        for (uint32 direct : membership.pools)
        {
            std::unordered_set<uint32> ancestors;
            for (uint32 pool = direct; pool && ancestors.insert(pool).second;
                 pool = sPoolMgr->IsPartOfAPool<Pool>(pool))
                if (auto const found = poolEvents->find(pool); found != poolEvents->end())
                    membership.poolEvents.insert(membership.poolEvents.end(), found->second.begin(),
                                                 found->second.end());
        }
        std::ranges::sort(membership.poolEvents);
        auto const duplicateEvents = std::ranges::unique(membership.poolEvents);
        membership.poolEvents.erase(duplicateEvents.begin(), duplicateEvents.end());

        auto provenance = membership.Classify(otherRestriction || spawn.ScriptId || spawn.spawnGroupId ||
                                              spawn.phaseMask != PHASEMASK_NORMAL || GetLinkedRespawnGuid(guid));
        if (!spawn.dbData || !join.consistent || join.entry != entry || join.mapId != spawn.mapid ||
            join.spawnMask != spawn.spawnMask || join.phaseMask != spawn.phaseMask)
            provenance = CatalogPlacementProvenance::Unknown;
        return CatalogPlacement{spawn.spawnId,   spawn.mapid, spawn.spawnMask,
                                spawn.phaseMask, provenance,  std::move(membership)};
    };

    CatalogPlacements snapshot;
    std::unordered_set<uint32> placedCreatureEntries;
    for (auto const& [spawnId, join] : _catalogCreaturePlacementJoins)
    {
        auto const* spawn = GetCreatureData(spawnId);
        bool const transport = spawn && _transportMaps.contains(spawn->mapid);
        if (!spawn || !ValidCatalogSpawnMask(*spawn, transport) ||
            join.alternates != std::array{spawn->id2, spawn->id3} || !spawn->id || (spawn->id3 && !spawn->id2) ||
            spawn->id == spawn->id2 || spawn->id == spawn->id3 || (spawn->id2 && spawn->id2 == spawn->id3))
            return std::nullopt;

        auto const placement =
            copyPlacement(join, *spawn, spawn->id, ObjectGuid::Create<HighGuid::Unit>(spawn->id, spawnId),
                          sPoolMgr->IsPartOfAPool<Creature>(spawnId), transport);
        std::array const entries{spawn->id, spawn->id2, spawn->id3};
        snapshot.creatures.push_back({placement, entries});
        for (uint32 entry : entries)
        {
            if (!entry)
                continue;
            placedCreatureEntries.insert(entry);
            auto const* normal = GetCreatureTemplate(entry);
            if (!normal)
                return std::nullopt;
            if (transport)
                continue;
            for (uint8 diff = 0; diff < MAX_DIFFICULTY; ++diff)
            {
                if (!(spawn->spawnMask & (1u << diff)))
                    continue;
                auto const resolved = ResolveCatalogCreatureDifficulty(*this, *normal, diff,
                                                                       sMapStore.LookupEntry(spawn->mapid)->IsRaid());
                if (!resolved.valid)
                    return std::nullopt;
                placedCreatureEntries.insert(resolved.info->Entry);
                uint32 npcFlags, unitFlags, dynamicFlags;
                ChooseCreatureFlags(resolved.info, npcFlags, unitFlags, dynamicFlags, spawn);
                constexpr uint32 BlockingFlags = UNIT_FLAG_NON_ATTACKABLE | UNIT_FLAG_NOT_SELECTABLE |
                    UNIT_FLAG_IMMUNE_TO_PC | UNIT_FLAG_NOT_ATTACKABLE_1 | UNIT_FLAG_NON_ATTACKABLE_2 | UNIT_FLAG_TAXI_FLIGHT;
                snapshot.creatureLoot.push_back({spawnId, diff, entry, resolved.info->Entry, npcFlags,
                                                 VerifyLootRoot(LootTemplates_Creature, resolved.info->lootid), resolved.selected,
                    false, false, false, !(unitFlags & BlockingFlags)});
            }
        }
    }

    for (auto const& [spawnId, join] : _catalogGameObjectPlacementJoins)
    {
        auto const* spawn = GetGameObjectData(spawnId);
        auto const* object = spawn ? GetGameObjectTemplate(spawn->id) : nullptr;
        bool const transport = spawn && _transportMaps.contains(spawn->mapid);
        if (!object || !ValidCatalogSpawnMask(*spawn, transport))
            return std::nullopt;
        auto const placement = copyPlacement(
            join, *spawn, spawn->id, ObjectGuid::Create<HighGuid::GameObject>(spawn->id, spawnId),
            sPoolMgr->IsPartOfAPool<GameObject>(spawnId), transport || spawn->spawntimesecs < 0 || !object->displayId);
        auto const* addon = GetGameObjectTemplateAddon(spawn->id);
        bool const reachable = !addon || !(addon->flags & (GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED));
        bool const questGiver = object->type == GAMEOBJECT_TYPE_QUESTGIVER && object->IconName != "Point";
        snapshot.gameObjects.push_back({placement, spawn->id, questGiver, false, reachable});
        if (!transport && object->type == GAMEOBJECT_TYPE_CHEST)
            snapshot.chestLoot.push_back({spawnId, VerifyLootRoot(LootTemplates_Gameobject, object->GetLootId()),
                                          object->chest.lockId, object->chest.questId});
    }

    for (auto const& [_, encounters] : _dungeonEncounterStore)
    {
        for (auto const* encounter : encounters)
        {
            if (encounter->creditType != ENCOUNTER_CREDIT_KILL_CREATURE ||
                placedCreatureEntries.contains(encounter->creditEntry))
                continue;

            auto const& dbc = *encounter->dbcEntry;
            auto const* map = sMapStore.LookupEntry(dbc.mapId);
            auto const* creature = GetCreatureTemplate(encounter->creditEntry);
            if (!map || !creature || dbc.difficulty >= MAX_DIFFICULTY ||
                !GetMapDifficultyData(dbc.mapId, Difficulty(dbc.difficulty)))
                return std::nullopt;

            auto const resolved = ResolveCatalogCreatureDifficulty(*this, *creature, dbc.difficulty, map->IsRaid());
            if (!resolved.valid)
                return std::nullopt;
            snapshot.encounterLoot.push_back({dbc.id, dbc.mapId, dbc.difficulty, encounter->creditEntry,
                                              resolved.info->Entry,
                                              VerifyLootRoot(LootTemplates_Creature, resolved.info->lootid), resolved.selected});
        }
    }

    for (auto const& [entry, item] : *GetItemTemplateStore())
        if (item.HasFlag(ITEM_FLAG_HAS_LOOT) && !item.LockID && LootTemplates_Item.HaveLootFor(entry))
            snapshot.containerLootItems.push_back(entry);

    std::ranges::sort(snapshot.creatures, {}, [](auto const& row) { return row.placement.spawnId; });
    std::ranges::sort(snapshot.creatureLoot, {},
                      [](auto const& row) { return std::tuple{row.spawnId, row.spawnEntry, row.difficulty}; });
    std::ranges::sort(snapshot.gameObjects, {}, [](auto const& row) { return row.placement.spawnId; });
    std::ranges::sort(snapshot.chestLoot, {}, &CatalogChestLootAssociation::spawnId);
    std::ranges::sort(snapshot.encounterLoot, {}, &CatalogEncounterLootAssociation::encounterId);
    std::ranges::sort(snapshot.containerLootItems);
    return snapshot;
}
