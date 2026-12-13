#!/usr/bin/env python3
"""Exercise the Core world catalogue with the actual read-only capture source."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


TESTS = Path(__file__).resolve().parent


def struct(source, name):
    begin = source.index(f"\nstruct {name}\n") + 1
    return source[begin:source.index("\n};", begin) + 3]


def materialize_fixture(core, target):
    game = core / "src/server/game"
    loot = game / "Loot"
    for name in ("CatalogWorldSources.h", "CatalogWorldGeneration.h", "CatalogStartupSources.h",
                 "CatalogPlacements.h", "CatalogAcquisition.h", "CatalogLoadStatus.h", "CatalogWorldSources.cpp"):
        (target / name).write_bytes((loot / name).read_bytes())
    objects = (game / "Globals/ObjectMgr.h").read_text(encoding="utf-8")
    types = (loot / "LootMgr.h").read_text(encoding="utf-8")
    stubs = {
        "Define.h": """#pragma once
#include <cstdint>
using uint8 = std::uint8_t; using uint16 = std::uint16_t; using uint32 = std::uint32_t;
using uint64 = std::uint64_t; using int16 = std::int16_t; using int32 = std::int32_t;
""",
        "LootMgr.h": '#pragma once\n#include "Define.h"\n' + struct(types, "LootCatalogRow") +
        "\ninline uint32 fixtureZeroLootRateItem = 0;"
        "\ninline bool CatalogHasPositiveItemLootRate(uint32 item) { return item != fixtureZeroLootRateItem; }",
        "ObjectMgr.h": f"""#pragma once
#include "CatalogWorldGeneration.h"
#include "CatalogAcquisition.h"
#include "CatalogPlacements.h"
#include "Define.h"
#include "Player.h"
#include "Trainer.h"
#include <utility>
constexpr std::size_t MAX_ITEM_EXTENDED_COST_REQUIREMENTS = 5;
{struct(objects, "CreatureDefaultTrainerCatalogEntry")}
{struct(objects, "OrdinaryVendorOffer")}
struct ObjectMgr
{{
    std::optional<CatalogPlacements> placement;
    std::optional<CatalogAcquisition> acquisition;
    std::optional<std::vector<CatalogQuestStarter>> questEnders;
    Trainer::Trainer trainer;
    CreatureTemplate creature;
    bool entrance = true, gossip = false;
    DungeonProgressionRequirements access;
    Quest quest;
    bool completeAccess = true;
    mutable bool invalidateWhileReading = false;
    auto CopyCatalogPlacements() const {{ return placement; }}
    auto CopyCatalogAcquisition() const
    {{
        if (invalidateWhileReading)
            InvalidateCatalogWorldSources();
        return acquisition;
    }}
    auto CopyCatalogQuestEnders() const {{ return questEnders; }}
    bool HasCompleteCatalogMapRequirements() const {{ return completeAccess; }}
    auto const* GetTrainer(uint32) const {{ return &trainer; }}
    auto const* GetCreatureTemplate(uint32) const {{ return &creature; }}
    bool HasCatalogVanillaDungeonEntrance(uint32) const {{ return entrance; }}
    auto GetGossipMenuItemsMapBounds(uint32) const {{ return std::pair{{0, gossip ? 1 : 0}}; }}
    auto const* GetQuestTemplate(uint32) const {{ return &quest; }}
    auto const* GetAccessRequirement(uint32 entry, Difficulty) const {{ return entry ? &access : nullptr; }}
}};
inline ObjectMgr fixtureObjects;
inline auto* sObjectMgr = &fixtureObjects;
""",
        "Player.h": """#pragma once
#include "Define.h"
#include <vector>
enum Difficulty : uint8 { NORMAL, HEROIC, RAID10H, RAID25H, MAX_DIFFICULTY };
enum { QUEST_SPECIAL_FLAGS_CAST = 32, QUEST_FLAGS_UNAVAILABLE = 0x4000 };
enum
{
    RACE_HUMAN = 1, RACE_TROLL = 8, UNIT_NPC_FLAG_QUESTGIVER = 2, UNIT_NPC_FLAG_VENDOR = 0x80,
    FACTION_TEMPLATE_FLAG_ATTACK_PVP_ACTIVE_PLAYERS = 1, FACTION_TEMPLATE_FLAG_HATES_ALL_EXCEPT_FRIENDS = 2
};
struct CreatureTemplate { uint32 faction = 1, GossipMenuId = 0; };
enum TeamId { TEAM_ALLIANCE, TEAM_HORDE, TEAM_NEUTRAL };
struct ProgressionRequirement
{
    uint32 id;
    TeamId faction;
    bool checkLeaderOnly = false;
};
struct DungeonProgressionRequirements
{
    uint8 levelMin = 0, levelMax = 0;
    uint16 reqItemLevel = 0;
    std::vector<ProgressionRequirement const*> quests, items, achievements;
};
struct Quest
{
    uint32 GetRepObjectiveFaction() const { return 0; }
    uint32 GetRepObjectiveFaction2() const { return 0; }
    uint32 GetPlayersSlain() const { return 0; }
    uint32 GetTimeAllowed() const { return 0; }
    uint32 GetSrcItemId() const { return 0; }
    bool HasSpecialFlag(uint32) const { return false; }
    bool HasFlag(uint32) const { return false; }
};
""",
        "Trainer.h": """#pragma once
#include "Define.h"
#include <array>
#include <vector>
namespace Trainer
{
struct Spell
{
    uint32 SpellId, MoneyCost, ReqSkillLine, ReqSkillRank;
    std::array<uint32, 3> ReqAbility;
    uint8 ReqLevel;
};
struct Trainer
{
    std::vector<Spell> spells;
    auto const& GetSpells() const { return spells; }
    uint32 GetTrainerType() const { return 2; }
    uint32 GetTrainerRequirement() const { return 77; }
};
}
""",
        "ConditionMgr.h": """#pragma once
#include "Define.h"
#include <vector>
enum { CONDITION_SOURCE_TYPE_QUEST_AVAILABLE = 19 };
struct ConditionMgr
{
    bool vendor = false, quest = false, vendorWide = false;
    uint32 hiddenSpawn = 0;
    bool HasCatalogVisibilityCondition(bool, uint32, uint32 spawn) const { return hiddenSpawn == spawn; }
    std::vector<int> GetConditionsForNpcVendorEvent(uint32, uint32 item) const { return (item ? vendor : vendorWide) ? std::vector{1} : std::vector<int>{}; }
    std::vector<int> GetConditionsForNotGroupedEntry(int, uint32) const { return quest ? std::vector{1} : std::vector<int>{}; }
};
inline ConditionMgr fixtureConditions;
inline auto* sConditionMgr = &fixtureConditions;
""",
        "DisableMgr.h": """#pragma once
#include "Define.h"
enum { DISABLE_TYPE_MAP, DISABLE_TYPE_LOOT, DISABLE_TYPE_SPELL };
struct DisableMgr
{
    bool complete = true;
    bool HasCompleteCatalogDisables() const { return complete; }
    bool IsDisabledFor(int, uint32, void*, uint8) const { return false; }
    bool HasCatalogDisable(int type, uint32 entry) const
    {
        return (type == DISABLE_TYPE_LOOT && entry == 71) || (type == DISABLE_TYPE_SPELL && entry == 92);
    }
};
inline DisableMgr fixtureDisables;
inline auto* sDisableMgr = &fixtureDisables;
""",
        "DBCStores.h": """#pragma once
#include "Player.h"
struct MapEntry
{
    uint32 MapID;
    bool raid, dungeon;
    uint32 Expansion() const { return 0; }
    bool IsRaid() const { return raid; }
    bool IsDungeon() const { return dungeon; }
};
inline MapEntry map0{0, false, false}, map33{33, false, true};
inline std::vector<MapEntry*> sMapStore{&map0, &map33};
inline bool GetMapDifficultyData(uint32, Difficulty mode) { return mode == NORMAL; }
struct ItemExtendedCostEntry
{
    uint32 reqitemcount[5]{3, 0, 0, 0, 0};
    uint32 reqhonorpoints = 101, reqarenapoints = 102, reqpersonalarenarating = 1600, reqarenaslot = 0;
};
struct ItemCostStore
{
    ItemExtendedCostEntry row;
    auto const* LookupEntry(uint32 id) const { return id == 1 ? &row : nullptr; }
};
inline ItemCostStore sItemExtendedCostStore;
struct FactionTemplate
{
    uint32 faction = 1, factionFlags = 0;
    bool hostile = false;
    bool IsHostileTo(FactionTemplate const&) const { return hostile; }
    bool IsFriendlyTo(FactionTemplate const&) const { return !hostile; }
};
struct Faction { bool CanHaveReputation() const { return false; } };
struct Race { uint32 FactionID = 2; };
template <class Entry> struct FixtureDbc
{
    Entry row;
    auto const* LookupEntry(uint32) const { return &row; }
};
inline FixtureDbc<FactionTemplate> sFactionTemplateStore;
inline FixtureDbc<Faction> sFactionStore;
inline FixtureDbc<Race> sChrRacesStore;
enum { REP_HOSTILE = 1, REP_NEUTRAL = 4 };
struct Unit
{
    static int GetFactionReactionTo(FactionTemplate const* faction, FactionTemplate const*)
    {
        return faction->hostile ? REP_HOSTILE : REP_NEUTRAL;
    }
};
""",
        "World.h": """#pragma once
enum { RATE_DROP_ITEM_REFERENCED_AMOUNT, RATE_DROP_ITEM_REFERENCED };
struct World
{
    float referenceRate = 1.0f;
    float referenceRoll = 1.0f;
    float getRate(int rate) const { return rate == RATE_DROP_ITEM_REFERENCED ? referenceRoll : referenceRate; }
};
inline World fixtureWorld;
inline auto* sWorld = &fixtureWorld;
""",
        "CoreFixtureState.h": """#pragma once
#include "CatalogWorldSources.h"
#include "ConditionMgr.h"
#include "DisableMgr.h"
#include "DBCStores.h"
#include "World.h"
inline std::shared_ptr<CatalogStartupSources const> fixtureStartup;
""",
        "CoreFixtureState.cpp": """#include "CoreFixtureState.h"
std::shared_ptr<CatalogStartupSources const> GetCatalogStartupSources() { return fixtureStartup; }
""",
    }
    for name, content in stubs.items():
        (target / name).write_text(content, encoding="utf-8")


def hook_contracts(core):
    game = core / "src/server/game"
    for file, signature, fence in (
        ("Conditions/ConditionMgr.cpp", "void ConditionMgr::LoadConditions", "RecordCatalogConditionLoad({});"),
        ("Conditions/DisableMgr.cpp", "void DisableMgr::LoadDisables", "InvalidateCatalogWorldSources();"),
        ("Globals/ObjectMgr.cpp", "void ObjectMgr::LoadAccessRequirements", "InvalidateCatalogWorldSources();"),
        ("Globals/ObjectMgr.cpp", "void ObjectMgr::LoadQuests", "InvalidateCatalogWorldSources();"),
        ("Globals/ObjectMgr.cpp", "void ObjectMgr::LoadCreatures", "InvalidateCatalogWorldSources();"),
    ):
        source = (game / file).read_text(encoding="utf-8")
        assert re.search(rf"{re.escape(signature)}\([^)]*\)\n\{{\n(?:(?!\n\}})[\s\S])*?{re.escape(fence)}",
                         source), (file, signature)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    core = TESTS.parents[1]
    hook_contracts(core)
    with tempfile.TemporaryDirectory(prefix="acore-world-catalog-") as directory:
        scratch = Path(directory)
        materialize_fixture(core, scratch)
        for mode, flags in (("debug", ("-O0",)), ("optimized", ("-O2", "-DNDEBUG"))):
            exe = scratch / (mode + (".exe" if os.name == "nt" else ""))
            subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                            "-I", str(scratch), str(scratch / "CatalogWorldSources.cpp"),
                            str(scratch / "CoreFixtureState.cpp"), str(TESTS / "catalog_world_sources.cpp"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
