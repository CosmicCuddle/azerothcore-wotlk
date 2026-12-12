#include "catalog_fixture.h"
#include <cstdlib>
#include <iostream>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " << #expr << '\n'; std::exit(1); } } while (false)

int main()
{
    using Provenance = CatalogPlacementProvenance;

    ObjectMgr store;
    CHECK(!store.CopyCatalogPlacements());
    for (auto* status : {&store._catalogCreatureTemplates, &store._catalogGameObjectTemplates,
            &store._catalogItemTemplates, &store._catalogCreaturePlacements, &store._catalogCreatureAlternates,
            &store._catalogGameObjectPlacements, &store._catalogSpawnGroups, &store._catalogLinkedRespawns, &store._catalogInstanceEncounters})
    {
        status->bufferedRows = 0;
        status->finished = true;
    }
    CHECK(store.CopyCatalogPlacements()->creatures.empty());

    store.creatures.emplace(10, CreatureTemplate{10, 100, 7, {11, 12, 0}});
    store.creatures.emplace(11, CreatureTemplate{11, 101});
    store.creatures.emplace(12, CreatureTemplate{12, 102});
    store.creatures.emplace(20, CreatureTemplate{20, 0});
    store.creatures.emplace(30, CreatureTemplate{30, 103});
    LootTemplates_Creature.roots = {100, 101, 102};
    for (uint32 id = 1; id <= 8; ++id)
    {
        auto& spawn = store.creatureSpawns[id];
        spawn.spawnId = id;
        spawn.id = 10;
        auto& join = store._catalogCreaturePlacementJoins[id];
        if (id == 1)
        {
            spawn.id2 = 20;
            spawn.id3 = 30;
            spawn.spawnMask = 9;
            spawn.npcflag = 45;
            join.alternates = {20, 30};
        }

        int16 const event = id == 2 || id == 4 ? -8 : 0;
        uint32 const pool = id == 8 ? 81 : id == 3 || id == 4 ? 80 : 0;
        join.Observe(spawn, spawn.id, event, pool, 1, !event && id != 6, !pool);
        if (id == 4)
        {
            join.Observe(spawn, spawn.id, 4, pool, 1, false, false);
            join.Observe(spawn, spawn.id, 4, pool, 1, false, false);
        }
    }
    store.linked.insert(5);
    poolMgr.creaturePools[7] = 91;
    poolMgr.parentPools[81] = 82;
    gameEventMgr.pools[82] = {-3};

    DungeonEncounterEntry const encounterDbc{30, 1, 0};
    DungeonEncounter const kill{&encounterDbc, ENCOUNTER_CREDIT_KILL_CREATURE, 40};
    DungeonEncounter const alreadyPlaced{&encounterDbc, ENCOUNTER_CREDIT_KILL_CREATURE, 20};
    DungeonEncounter const spellCredit{&encounterDbc, ENCOUNTER_CREDIT_CAST_SPELL, 50};
    store._dungeonEncounterStore[1] = {&kill, &alreadyPlaced, &spellCredit};
    store.creatures.emplace(40, CreatureTemplate{40, 104});
    LootTemplates_Creature.roots.insert(104);

    auto& chest = store.gameObjectSpawns[10];
    chest.spawnId = 10;
    chest.id = 100;
    store.gameObjects.emplace(100, GameObjectTemplate{GAMEOBJECT_TYPE_CHEST, 1, {50, 7, 17}});
    store._catalogGameObjectPlacementJoins[10].Observe(chest, 100, 0, 0, 1, true, true);
    LootTemplates_Gameobject.roots = {50};
    auto& door = store.gameObjectSpawns[11];
    door.spawnId = 11;
    door.id = 101;
    store.gameObjects.emplace(101, GameObjectTemplate{0, 1, {50, 0, 0}});
    store._catalogGameObjectPlacementJoins[11].Observe(door, 101, 0, 0, 1, true, true);
    store.items = {{300, {ITEM_FLAG_HAS_LOOT}}, {301, {0}}, {302, {ITEM_FLAG_HAS_LOOT}}};
    LootTemplates_Item.roots = {300, 301};

    auto snapshot = store.CopyCatalogPlacements();
    CHECK(snapshot && snapshot->creatures.size() == 8);
    CHECK(snapshot->creatures[0].placement.provenance == Provenance::Ordinary);
    CHECK(snapshot->creatures[1].placement.provenance == Provenance::Event);
    CHECK(snapshot->creatures[1].placement.membership.events == std::vector<int16>{-8});
    CHECK(snapshot->creatures[2].placement.provenance == Provenance::Pool);
    CHECK(snapshot->creatures[3].placement.provenance == Provenance::Mixed);
    CHECK((snapshot->creatures[3].placement.membership.events == std::vector<int16>{-8, 4}));
    CHECK(snapshot->creatures[4].placement.provenance == Provenance::Unknown);
    CHECK(snapshot->creatures[5].placement.provenance == Provenance::Unknown);
    CHECK(snapshot->creatures[6].placement.provenance == Provenance::Mixed);
    CHECK(snapshot->creatures[7].placement.provenance == Provenance::EventPool);
    CHECK(snapshot->creatures[7].placement.membership.poolEvents == std::vector<int16>{-3});
    CHECK(snapshot->encounterLoot.size() == 1 && snapshot->encounterLoot[0].encounterId == 30 &&
          snapshot->encounterLoot[0].creditEntry == 40 && snapshot->encounterLoot[0].lootId == 104);
    CHECK((snapshot->creatures[0].entries == std::array<uint32, 3>{10, 20, 30}));
    auto const& fallback = snapshot->creatureLoot[1];
    CHECK(fallback.difficulty == 3 && fallback.spawnEntry == 10 && fallback.effectiveEntry == 11);
    CHECK(fallback.npcFlags == 45 && fallback.lootId == 101);
    CHECK(snapshot->creatureLoot[3].effectiveEntry == 20 && snapshot->creatureLoot[3].lootId == 0);
    CHECK(!snapshot->creatureLoot[5].lootId);
    CHECK(snapshot->gameObjects.size() == 2 && snapshot->chestLoot.size() == 1);
    CHECK(snapshot->chestLoot[0].lootId == 50 && snapshot->chestLoot[0].lockId == 7 &&
          snapshot->chestLoot[0].questId == 17);
    CHECK(snapshot->containerLootItems == std::vector<uint32>{300});

    store._catalogCreatureAlternates.rejectedRows = 1;
    CHECK(!store.CopyCatalogPlacements());
    store._catalogCreatureAlternates.rejectedRows = 0;
    store.creatureSpawns[1].id3 = 0;
    CHECK(!store.CopyCatalogPlacements());
    store.creatureSpawns[1].id3 = 30;
    store.creatures.erase(11);
    CHECK(!store.CopyCatalogPlacements());
    store.creatures.emplace(11, CreatureTemplate{11, 101});
    store.creatureSpawns[1].mapid = 99;
    CHECK(!store.CopyCatalogPlacements());
    store.creatureSpawns[1].mapid = 2;
    CHECK(!store.CopyCatalogPlacements());
    store.creatureSpawns[1].mapid = 1;

    // Native transport maps skip exact MapDifficulty validation, even for bits with no DBC row.
    store._transportMaps.insert(2);
    auto& transportNpc = store.creatureSpawns[9];
    transportNpc.spawnId = 9;
    transportNpc.id = 60;
    transportNpc.mapid = 2;
    transportNpc.spawnMask = 8;
    transportNpc.spawnGroupId = 1;
    store.creatures.emplace(60, CreatureTemplate{60, 100});
    store._catalogCreaturePlacementJoins[9].Observe(transportNpc, 60, 0, 0, 1, true, true);
    auto& transportChest = store.gameObjectSpawns[12];
    transportChest.spawnId = 12;
    transportChest.id = 100;
    transportChest.mapid = 2;
    transportChest.spawnMask = 8;
    transportChest.spawnGroupId = 1;
    store._catalogGameObjectPlacementJoins[12].Observe(transportChest, 100, 0, 0, 1, true, true);
    auto const withTransport = store.CopyCatalogPlacements();
    CHECK(withTransport && withTransport->creatures[0].placement.provenance == Provenance::Ordinary);
    CHECK(withTransport->creatures.back().placement.provenance == Provenance::Unknown);
    CHECK(withTransport->gameObjects.back().placement.provenance == Provenance::Unknown);
    CHECK(withTransport->creatureLoot.size() == snapshot->creatureLoot.size());
    CHECK(withTransport->chestLoot.size() == snapshot->chestLoot.size());
    store._transportMaps.clear();
    CHECK(!store.CopyCatalogPlacements());
    store._transportMaps.insert(2);
    transportNpc.mapid = 99;
    CHECK(!store.CopyCatalogPlacements());
    transportNpc.mapid = 2;

    store._catalogSpawnGroups = {};
    CHECK(!store.CopyCatalogPlacements());
    store._catalogSpawnGroups = {.bufferedRows = 0, .finished = true};
    gameEventMgr.complete = false;
    CHECK(!store.CopyCatalogPlacements());
    gameEventMgr.complete = true;
    hasVerifiedLoot = false;
    CHECK(!store.CopyCatalogPlacements());
    CHECK(snapshot->creatureLoot[1].lootId == 101);
    std::cout << "Native catalog placements and loot associations passed\n";
}
