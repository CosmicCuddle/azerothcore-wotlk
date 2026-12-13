#pragma once

#include "CatalogLoadStatus.h"
#include "CatalogPlacements.h"
#include <unordered_map>
#include <unordered_set>
#include <string>

enum Difficulty : uint8
{
    NORMAL, HEROIC, RAID_DIFFICULTY_10MAN_HEROIC, RAID_25_HEROIC, MAX_DIFFICULTY
};
enum : uint32 { PHASEMASK_NORMAL = 1, GAMEOBJECT_TYPE_QUESTGIVER = 2, GAMEOBJECT_TYPE_CHEST = 3, ITEM_FLAG_HAS_LOOT = 4 };

enum class HighGuid { Unit, GameObject };

struct ObjectGuid
{
    uint32 key;
    template <HighGuid Type>
    static ObjectGuid Create(uint32, uint32 spawnId) { return {Type == HighGuid::Unit ? spawnId : spawnId + 1000}; }
    operator bool() const { return key != 0; }
};

struct SpawnData
{
    uint32 spawnId = 0;
    uint16 mapid = 1;
    uint8 spawnMask = 1;
    uint32 phaseMask = 1;
    bool dbData = true;
    uint32 ScriptId = 0;
    uint32 spawnGroupId = 0;
};

struct CreatureData : SpawnData { uint32 id = 0, id2 = 0, id3 = 0, npcflag = 0; };
struct GameObjectData : SpawnData { uint32 id = 0; int32 spawntimesecs = 0; };
struct CreatureTemplate
{
    uint32 Entry, lootid;
    uint32 npcflag = 0;
    std::array<uint32, 3> DifficultyEntry{};
};
struct GameObjectTemplate
{
    uint32 type, displayId;
    struct { uint32 lootId, lockId; uint32 questId; } chest;
    std::string IconName{};
    uint32 GetLootId() const { return chest.lootId; }
};
struct ItemTemplate
{
    uint32 flags;
    uint32 LockID = 0;
    bool HasFlag(uint32 flag) const { return flags & flag; }
};

enum
{
    UNIT_FLAG_NON_ATTACKABLE = 0x02,
    UNIT_FLAG_IMMUNE_TO_PC = 0x100,
    UNIT_FLAG_NOT_SELECTABLE = 0x02000000,
    UNIT_FLAG_NOT_ATTACKABLE_1 = 0x00000080,
    UNIT_FLAG_NON_ATTACKABLE_2 = 0x00010000,
    UNIT_FLAG_TAXI_FLIGHT = 0x00100000,
    GO_FLAG_NOT_SELECTABLE = 0x10,
    GO_FLAG_LOCKED = 0x02
};
struct GameObjectTemplateAddon { uint32 flags; };
struct Creature {};
struct GameObject {};
struct Pool {};
enum EncounterCreditType { ENCOUNTER_CREDIT_KILL_CREATURE, ENCOUNTER_CREDIT_CAST_SPELL };
struct DungeonEncounterEntry { uint32 id, mapId, difficulty; };
struct DungeonEncounter { DungeonEncounterEntry const* dbcEntry; EncounterCreditType creditType; uint32 creditEntry; };

template <typename Map>
auto Lookup(Map const& map, uint32 key) -> typename Map::mapped_type const*
{
    auto const found = map.find(key);
    return found == map.end() ? nullptr : &found->second;
}

struct ObjectMgr
{
    std::optional<CatalogPlacements> CopyCatalogPlacements() const;
#include "CatalogPlacementJoin.inc"
    std::unordered_map<uint32, CatalogPlacementJoin> _catalogCreaturePlacementJoins, _catalogGameObjectPlacementJoins;
    CatalogLoadStatus _catalogCreatureTemplates, _catalogGameObjectTemplates, _catalogItemTemplates,
        _catalogCreaturePlacements, _catalogCreatureAlternates, _catalogGameObjectPlacements,
        _catalogSpawnGroups, _catalogLinkedRespawns, _catalogInstanceEncounters;
    std::unordered_map<uint32, std::vector<DungeonEncounter const*>> _dungeonEncounterStore;
    std::unordered_map<uint32, CreatureTemplate> creatures;
    std::unordered_map<uint32, CreatureData> creatureSpawns;
    std::unordered_map<uint32, GameObjectTemplate> gameObjects;
    std::unordered_map<uint32, GameObjectData> gameObjectSpawns;
    std::unordered_map<uint32, ItemTemplate> items;
    std::unordered_set<uint32> linked;
    std::unordered_set<uint32> _transportMaps;

    auto const* GetCreatureTemplate(uint32 key) const { return Lookup(creatures, key); }
    auto const* GetCreatureData(uint32 key) const { return Lookup(creatureSpawns, key); }
    auto const* GetGameObjectTemplate(uint32 key) const { return Lookup(gameObjects, key); }
    GameObjectTemplateAddon const* GetGameObjectTemplateAddon(uint32) const { return nullptr; }
    auto const* GetGameObjectData(uint32 key) const { return Lookup(gameObjectSpawns, key); }
    auto const* GetItemTemplateStore() const { return &items; }
    ObjectGuid GetLinkedRespawnGuid(ObjectGuid guid) const { return {linked.contains(guid.key) ? 1u : 0u}; }

    static void ChooseCreatureFlags(CreatureTemplate const* creature, uint32& npc, uint32& unit, uint32& dynamic,
                                    CreatureData const* spawn)
    {
        npc = spawn->npcflag ? spawn->npcflag : creature->npcflag;
        unit = dynamic = 0;
    }
};

struct MapEntry { bool raid; bool IsRaid() const { return raid; } };
struct MapStore
{
    std::unordered_map<uint32, MapEntry> maps{{1, {true}}, {2, {false}}};
    auto const* LookupEntry(uint32 key) const { return Lookup(maps, key); }
};
inline MapStore sMapStore;
inline bool GetMapDifficultyData(uint16 mapId, Difficulty difficulty) { return mapId == 1 || difficulty == NORMAL; }

struct PoolMgr
{
    std::unordered_map<uint32, uint32> creaturePools, parentPools;
    template <typename T>
    uint32 IsPartOfAPool(uint32 key) const
    {
        if constexpr (std::is_same_v<T, Creature>)
            if (auto value = Lookup(creaturePools, key))
                return *value;
        if constexpr (std::is_same_v<T, Pool>)
            if (auto value = Lookup(parentPools, key))
                return *value;
        return 0;
    }
};
inline PoolMgr poolMgr;
inline auto* sPoolMgr = &poolMgr;

struct LootStore
{
    std::unordered_set<uint32> roots;
    bool HaveLootFor(uint32 root) const { return roots.contains(root); }
};
inline LootStore LootTemplates_Creature, LootTemplates_Gameobject, LootTemplates_Item;
inline bool hasVerifiedLoot = true;
inline bool GetCatalogStartupSources() { return hasVerifiedLoot; }

struct GameEventMgr
{
    std::unordered_map<uint32, std::vector<int16>> pools;
    bool complete = true;
    auto const* GetCatalogPoolEvents() const { return complete ? &pools : nullptr; }
};
inline GameEventMgr gameEventMgr;
inline auto* sGameEventMgr = &gameEventMgr;
