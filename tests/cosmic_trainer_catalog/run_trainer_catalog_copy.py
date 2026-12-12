#!/usr/bin/env python3
"""Compile the Core trainer catalogue method against native trainer records."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


TEST_DIR = Path(__file__).resolve().parent
GAME_DIR = TEST_DIR.parents[1] / "src" / "server" / "game"
TRAINER_DIR = GAME_DIR / "Entities" / "Creature"


def block(source, signature):
    start = source.index("\n" + signature) + 1
    indent = signature[:len(signature) - len(signature.lstrip())]
    end = source.index("\n" + indent + "}", start) + len(indent) + 2
    return source[start:end]


def fixture_header():
    globals_dir = GAME_DIR / "Globals"
    header = (globals_dir / "ObjectMgr.h").read_text(encoding="utf-8")
    source = (globals_dir / "ObjectMgr.cpp").read_text(encoding="utf-8")
    trainer = (TRAINER_DIR / "Trainer.cpp").read_text(encoding="utf-8")

    def member(name):
        return re.search(rf"(?m)^    [^\n]+\b{re.escape(name)};$", header)[0]

    entry = block(header, "struct CreatureDefaultTrainerCatalogEntry\n")
    copy = block(source, "std::vector<CreatureDefaultTrainerCatalogEntry> ObjectMgr::CopyCreatureDefaultTrainerCatalog()")
    constructor = block(trainer, "    Trainer::Trainer(uint32 trainerId,")
    return f"""{entry};

class ObjectMgr
{{
public:
{member('CopyCreatureDefaultTrainerCatalog() const')}

private:
{member('_trainers')}
{member('_creatureDefaultTrainers')}
    friend struct TrainerCatalogFixture;
}};

namespace Trainer
{{
{constructor}
}}

{copy}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="acore-trainer-catalog-") as directory:
        scratch = Path(directory)
        (scratch / "TrainerCatalogFixture.inc").write_text(fixture_header(), encoding="utf-8")
        # Supply just the declarations normally provided to Trainer.h by Common.h.
        (scratch / "Common.h").write_text("""#pragma once
#include <cstdint>
#include <string>
#define AC_GAME_API
using uint8 = std::uint8_t;
using uint32 = std::uint32_t;
enum LocaleConstant { DEFAULT_LOCALE = 0, TOTAL_LOCALES = 9 };
""", encoding="utf-8")
        executable = scratch / ("trainer_catalog.exe" if os.name == "nt" else "trainer_catalog")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling Core trainer extraction with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                 "-I", str(scratch), "-I", str(TRAINER_DIR), str(TEST_DIR / "trainer_catalog_copy.cpp"),
                 "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
