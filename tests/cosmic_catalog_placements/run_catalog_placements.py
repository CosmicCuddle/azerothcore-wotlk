#!/usr/bin/env python3
"""Compile the native placement copy against disposable Core stores."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
GAME = TESTS.parents[1] / "src/server/game"


def loader_contracts():
    source = (GAME / "Globals/ObjectMgr.cpp").read_text(encoding="utf-8")
    for name, status in (
        ("LoadCreatureTemplates", "_catalogCreatureTemplates"),
        ("LoadItemTemplates", "_catalogItemTemplates"),
        ("LoadGameObjectTemplate", "_catalogGameObjectTemplates"),
        ("LoadCreatures", "_catalogCreaturePlacements"),
        ("LoadGameobjects", "_catalogGameObjectPlacements"),
        ("LoadSpawnGroups", "_catalogSpawnGroups"),
        ("LoadLinkedRespawn", "_catalogLinkedRespawns"),
        ("LoadInstanceEncounters", "_catalogInstanceEncounters"),
    ):
        body = source.split(f"void ObjectMgr::{name}()", 1)[1].split("\n}", 1)[0]
        assert body.index(status + " = {};") < body.index("QueryWithRowCount("), name
        assert "&catalog.bufferedRows" in body and "catalog.finished = true;" in body, name
    for name in ("LoadCreatures", "LoadGameobjects"):
        body = source.split(f"void ObjectMgr::{name}()", 1)[1].split("\n}", 1)[0]
        assert "fields[16].IsNull(), fields[17].IsNull()" in body
        assert re.search(r"CONFIG_CALCULATE_\w+_ZONE_AREA_DATA.*WorldDatabase.Execute\(stmt\);", body, re.S)
        assert body.count("WorldDatabase.Execute(stmt);") == 1
        assert "_catalogSpawnGroups = {};" in body and "_catalogLinkedRespawns = {};" in body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    loader_contracts()
    types = (GAME / "Globals/ObjectMgr.h").read_text(encoding="utf-8")
    join = re.search(r"(?ms)^    struct CatalogPlacementJoin\n.*?^    };", types)[0]
    with tempfile.TemporaryDirectory(prefix="acore-catalog-placements-") as scratch:
        temp = Path(scratch)
        (temp / "Define.h").write_text("#include <cstdint>\nusing int16 = std::int16_t; using int32 = std::int32_t;\n"
                                      "using uint8 = std::uint8_t; using uint16 = std::uint16_t; using uint32 = std::uint32_t;\n",
                                      encoding="utf-8")
        (temp / "CatalogPlacementJoin.inc").write_text(join, encoding="utf-8")
        for header in ("CatalogStartupSources.h", "DBCStores.h", "GameEventMgr.h", "ObjectMgr.h", "PoolMgr.h"):
            (temp / header).write_text('#include "catalog_fixture.h"\n', encoding="utf-8")
        (temp / "CatalogPlacements.cpp").write_bytes((GAME / "Loot/CatalogPlacements.cpp").read_bytes())
        exe = temp / ("catalog_placements.exe" if os.name == "nt" else "catalog_placements")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling native catalog placement copy with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                 "-I", str(temp), "-I", str(GAME / "Loot"), "-I", str(TESTS),
                 str(temp / "CatalogPlacements.cpp"), str(TESTS / "catalog_placements.cpp"), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
