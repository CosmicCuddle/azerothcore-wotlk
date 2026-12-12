#!/usr/bin/env python3
"""Compile the Core query row-evidence code against a disposable C API fixture."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


TESTS = Path(__file__).resolve().parent
SERVER = TESTS.parents[1] / "src/server"


def body(source, signature):
    start = source.index("\n" + signature) + 1
    return source[start:source.index("\n}", start) + 2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    db = SERVER / "database/Database"
    raw = (db / "MySQLConnection.cpp").read_text(encoding="utf-8")
    prepared = (db / "QueryResult.cpp").read_text(encoding="utf-8")
    sections = (
        *(body(raw, sig) for sig in (
            "ResultSet* MySQLConnection::Query(std::string_view", "bool MySQLConnection::_Query(std::string_view",
        )),
        *(body(prepared, sig) for sig in ("PreparedResultSet::PreparedResultSet(", "bool PreparedResultSet::_NextRow(")),
    )
    with tempfile.TemporaryDirectory(prefix="acore-query-evidence-") as directory:
        scratch = Path(directory)
        (scratch / "QueryStatusFixture.inc").write_text("\n\n".join(sections), encoding="utf-8")
        exe = scratch / ("query_status.exe" if os.name == "nt" else "query_status")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling Core query evidence with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                 "-I", str(scratch), "-I", str(SERVER / "game/Loot"), str(TESTS / "catalog_query_status.cpp"),
                 "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
