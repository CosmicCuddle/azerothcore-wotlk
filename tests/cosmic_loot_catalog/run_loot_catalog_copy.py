#!/usr/bin/env python3
"""Compile the actual Core loot traversal and storage methods in a standalone fixture."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


TEST_DIR = Path(__file__).resolve().parent
GAME_DIR = TEST_DIR.parents[1] / "src" / "server" / "game"


def block(source, signature):
    """Select a top-level class, struct or function with an unindented closing brace."""
    start = source.index("\n" + signature) + 1
    end = source.index("\n}", start) + 2
    if source[end] == ";":
        end += 1
    return source[start:end]


def alias(source, name):
    return re.search(rf"(?m)^typedef [^\n]+ {name};$", source)[0]


def fixture_header():
    loot = GAME_DIR / "Loot"
    header = (loot / "LootMgr.h").read_text(encoding="utf-8")
    source = (loot / "LootMgr.cpp").read_text(encoding="utf-8")
    conditions = (GAME_DIR / "Conditions" / "ConditionMgr.h").read_text(encoding="utf-8")

    # The generated fixture gains a seed seam. Production declarations stay private.
    store = block(header, "class LootStore\n").replace(
        "\nprivate:\n", "\nprivate:\n    friend struct LootCatalogFixture;\n", 1
    )
    declarations = (
        alias(conditions, "ConditionList"),
        block(header, "struct LootStoreItem\n"),
        *(alias(header, name) for name in ("LootStoreItemList", "LootTemplateMap", "LootIdSet")),
        block(header, "struct LootCatalogRow\n"),
        store,
        block(header, "class LootTemplate\n"),
        block(source, "class LootTemplate::LootGroup "),
    )
    definitions = (
        "static void AppendLootCatalogItems(",
        "void LootTemplate::LootGroup::AppendCatalogRows(",
        "void LootTemplate::AppendCatalogRows(",
        "std::vector<LootCatalogRow> LootStore::CopyCatalogRows(",
        "void LootStore::Clear(",
        "LootTemplate::LootGroup::~LootGroup(",
        "void LootTemplate::LootGroup::AddEntry(",
        "LootTemplate::~LootTemplate(",
        "void LootTemplate::AddEntry(",
    )
    return "\n\n".join((*declarations, *(block(source, signature) for signature in definitions))) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="acore-loot-catalog-") as directory:
        scratch = Path(directory)
        (scratch / "LootCatalogFixture.inc").write_text(fixture_header(), encoding="utf-8")
        executable = scratch / ("loot_catalog.exe" if os.name == "nt" else "loot_catalog")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling Core loot extraction with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic",
                 *flags, "-I", str(scratch), "-I", str(GAME_DIR / "Loot"),
                 str(TEST_DIR / "loot_catalog_copy.cpp"), "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
