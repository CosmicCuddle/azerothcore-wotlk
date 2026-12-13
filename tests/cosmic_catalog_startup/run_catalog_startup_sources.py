#!/usr/bin/env python3
"""Compile the Core catalogue startup snapshot with disposable source stores."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


TESTS = Path(__file__).resolve().parent
SERVER = TESTS.parents[1] / "src/server"


def block(source, signature):
    start = source.index("\n" + signature) + 1
    return source[start:source.index("\n}", start) + 2]


def fixture_sources():
    loot = SERVER / "game/Loot"
    object_mgr = (SERVER / "game/Globals/ObjectMgr.h").read_text(encoding="utf-8")
    dbc = (SERVER / "shared/DataStores/DBCStructure.h").read_text(encoding="utf-8")
    types = [re.search(r"(?m)^#define MAX_ITEM_EXTENDED_COST_REQUIREMENTS .*$", dbc)[0]]
    for file, names in (
        ((loot / "LootMgr.h").read_text(encoding="utf-8"), ("struct LootCatalogRow",)),
        (object_mgr, ("struct CreatureDefaultTrainerCatalogEntry", "struct TrainerCatalogLoadStatus",
                      "enum class OrdinaryVendorLoadState", "struct OrdinaryVendorOffer",
                      "struct OrdinaryVendorReferenceQuery", "struct OrdinaryVendorCatalog")),
        ((loot / "CatalogStartupSources.h").read_text(encoding="utf-8"), ("struct CatalogStartupSources",)),
    ):
        types.extend(block(file, name + "\n") + ";" if not name.startswith("enum ") else block(file, name) + ";"
                     for name in names)

    objects = (SERVER / "game/Globals/ObjectMgr.cpp").read_text(encoding="utf-8")
    loot_mgr = (loot / "LootMgr.cpp").read_text(encoding="utf-8")
    startup = (SERVER / "apps/worldserver/Main.cpp").read_text(encoding="utf-8")
    assert "CaptureCatalogStartupSources();\n#ifdef COSMIC_PB64_NATIVE_AUTOGEAR\n    CaptureCatalogWorldSources();\n#endif\n    sScriptMgr->OnStartup();" in startup
    for source, function, first_mutation in (
        (loot_mgr, "uint32 LootStore::LoadLootTable(", "Clear();"),
        (objects, "void ObjectMgr::LoadVendors(", "_ordinaryVendorCatalog = {};"),
        (objects, "void ObjectMgr::LoadTrainers(", "_trainerCatalogLoadStatus = {};"),
        (objects, "void ObjectMgr::LoadCreatureDefaultTrainers(", "_creatureDefaultTrainers.clear();"),
    ):
        definition = block(source, function)
        assert definition.index("InvalidateCatalogStartupSources();") < definition.index(first_mutation), function

    implementation = (loot / "CatalogStartupSources.cpp").read_text(encoding="utf-8")
    implementation = implementation.replace('#include "CatalogStartupSources.h"\n', "", 1)
    return {"StartupCatalogTypes.inc": "\n\n".join(types), "StartupCatalogFixture.inc": implementation}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="acore-catalog-startup-") as directory:
        scratch = Path(directory)
        for name, content in fixture_sources().items():
            (scratch / name).write_text(content, encoding="utf-8")
        exe = scratch / ("catalog_startup.exe" if os.name == "nt" else "catalog_startup")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling Core startup source publication with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                 "-I", str(scratch), "-I", str(SERVER / "game/Loot"), str(TESTS / "catalog_startup_sources.cpp"),
                 "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
