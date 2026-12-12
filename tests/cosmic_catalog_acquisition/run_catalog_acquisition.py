#!/usr/bin/env python3
"""Exercise the actual Core acquisition copy with synthetic loader state."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
GAME = TESTS.parents[1] / "src/server/game"


def body(path, signature):
    content = (GAME / path).read_text(encoding="utf-8")
    return content.split("\n" + signature, 1)[1].split("\n}", 1)[0]


def loader_contracts():
    quests = body("Globals/ObjectMgr.cpp", "void ObjectMgr::LoadQuests()")
    assert quests.index("_catalogQuestTemplates = {};") < quests.index("_questTemplates.clear();")
    assert quests.index("_catalogQuestStarterStatus = {};") < quests.index("_questTemplates.clear();")
    assert quests.index("_catalogQuestAddons.finished = true;") > quests.index("// Post processing")
    assert "&_catalogQuestTemplates.bufferedRows" in quests and "&_catalogQuestAddons.bufferedRows" in quests
    for loader in ("LoadEventQuestData", "LoadEventGameObjectQuestData", "LoadEventSeasonalQuestRelations"):
        events = body("Events/GameEventMgr.cpp", f"void GameEventMgr::{loader}()")
        assert events.index("catalog = {};") < events.index("QueryWithRowCount(")
        assert events.index("catalog.status.finished = true;") > events.index("catalog.links.push_back(")
    dbc = body("DataStores/DBCStores.cpp", "void LoadDBCStores(")
    assert dbc.index("catalogDbcGeneration = 0;") < dbc.index("LOAD_DBC(")
    assert dbc.index("catalogDbcGeneration = ++catalogDbcRevision;") > dbc.index("bad_dbc_files.empty()")
    unload = body("Spells/SpellMgr.cpp", "void SpellMgr::UnloadSpellInfoStore()")
    assert unload.index("_catalogSpellGeneration = 0;") < unload.index("mSpellInfoMap.clear();")
    attrs = body("Spells/SpellMgr.cpp", "void SpellMgr::LoadSpellInfoCustomAttributes()")
    assert attrs.index("_catalogSpellGeneration = 0;") < attrs.index("QueryWithRowCount(")
    assert attrs.index("_catalogSpellGeneration = ++_catalogSpellRevision;") > attrs.index("OnLoadSpellCustomAttr(")
    deaths = body("Globals/ObjectMgr.cpp", "void ObjectMgr::LoadReputationOnKill()")
    assert deaths.index("_catalogRepOnKill = {};") < deaths.index("_repOnKillStore.clear();")
    assert "&_catalogRepOnKill.bufferedRows" in deaths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    loader_contracts()
    with tempfile.TemporaryDirectory(prefix="acore-catalog-acquisition-") as scratch:
        temp = Path(scratch)
        (temp / "Define.h").write_text(
            "#include <cstdint>\nusing int16 = std::int16_t; using int32 = std::int32_t; using int64 = std::int64_t;\n"
            "using uint8 = std::uint8_t; using uint16 = std::uint16_t; using uint32 = std::uint32_t; "
            "using uint64 = std::uint64_t;\n", encoding="utf-8")
        for header in ("CatalogStartupSources.h", "DBCStores.h", "DisableMgr.h", "GameEventMgr.h", "ObjectMgr.h",
                       "SpellInfo.h", "SpellMgr.h"):
            (temp / header).write_text('#include "catalog_fixture.h"\n', encoding="utf-8")
        (temp / "CatalogAcquisition.cpp").write_bytes((GAME / "Loot/CatalogAcquisition.cpp").read_bytes())
        exe = temp / ("catalog_acquisition.exe" if os.name == "nt" else "catalog_acquisition")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling native catalog acquisition copy with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags, "-I", str(temp),
                 "-I", str(GAME / "Loot"), "-I", str(TESTS), str(temp / "CatalogAcquisition.cpp"),
                 str(TESTS / "catalog_acquisition.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
