#!/usr/bin/env python3
"""TEST-ONLY: end-to-end whole-inventory clearance on a real, disposable, socket-only MySQL server.

The exact Core parts are:
- the custody Writer, boot scan and #179 OperatorClearance statements;
- the #181 WholeInventoryClearance adapter and row verdict;
- the #182 locked collector.

They run together through a harness transport (clearance_e2e_case.cpp). Each case gets a new database holding the
exact base character schemas, the stable c748fe78 recovery_item ItemGuid migration and the exact custody schema
template. Isolation, approval and teardown rules are the same as run_collector_db_acceptance.py.
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_collector_db_acceptance import (DATABASE, EXPECTED_VERSION, HEADERS, INDEXES, MIGRATION, MYSQLD,  # noqa
                                         PLAYER, SOURCE, STABLE_CORE, TABLES, Server, blob, die, section)

CUSTODY = "data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in"
GRANTS = "data/sql/updates/pending_db_characters/pb59_custody_grants_v1.sql.in"


def build(work):
    aliases = "\n".join(f"using {s}{w} = std::{s}{w}_t;" for s in ("int", "uint") for w in (8, 16, 32, 64))
    preamble = "#pragma once\n#include <cstdint>\n#include <cstddef>\n" + aliases + "\n"
    enum = section(DATABASE / "Implementation/CharacterDatabase.h", "enum CharacterDatabaseStatements", "\n};")
    (work / "CharacterDatabase.h").write_text(preamble + enum + "\n")
    binding = section(DATABASE / "PreparedStatement.h", "struct PreparedStatementData", "\n};")
    (work / "PreparedStatement.h").write_text(preamble + "#include <string>\n#include <variant>\n#include <vector>\n"
                                              + binding + "\n")
    for name in HEADERS:
        shutil.copyfile(PLAYER / name, work / name)
    shutil.copyfile(DATABASE / "DatabaseTransactionResult.h", work / "DatabaseTransactionResult.h")
    cflags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    binary = work / "clearance_e2e_case"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(work),
                    "-I", str(DATABASE / "Implementation"), "-I", str(SOURCE / "tests/pb59/custody_db"), *cflags,
                    str(Path(__file__).with_name("clearance_e2e_case.cpp")), "-o", str(binary), *libs], check=True)
    return binary


def provision(server, db, keys=False):
    if server.sql(f"CREATE DATABASE {db}", "mysql") is None:
        die(f"create {db}")
    for table in TABLES:
        if server.sql("", db, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text()) is None:
            die(f"schema {table}")
    migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                               capture_output=True, text=True, check=True).stdout
    templates = ["\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
                 for path in (CUSTODY, GRANTS)]
    for label, sql in (("migration", migration), ("custody schema", templates[0]), ("grant ledger", templates[1])):
        if server.sql("", db, stdin=sql) is None:
            die(f"{label} for {db}")
    if keys and server.sql("", db, stdin=";\n".join(INDEXES) + ";") is None:
        die(f"review-only collector keys for {db}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--with-keys", action="store_true", help="apply the review-only collector key draft")
    args = p.parse_args()
    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    if EXPECTED_VERSION not in subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True,
                                              text=True).stdout:
        die(f"mysqld is not {EXPECTED_VERSION}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists")
    if len(str(root / "run/mysqld.sock").encode()) > 107:
        die("socket path too long")
    root.mkdir(mode=0o700)
    (root / "build").mkdir(mode=0o700)
    binary = build(root / "build")
    cases = subprocess.run([str(binary), "x", "x", "x", "--list"], capture_output=True, text=True,
                           check=True).stdout.split()
    server = Server(root, user)
    checks = []
    try:
        server.start()
        for index, case in enumerate(cases):
            db = f"pb59e_{index}"
            provision(server, db, keys=args.with_keys)
            r = subprocess.run([str(binary), str(server.sock), db, EXPECTED_VERSION, case], capture_output=True,
                               text=True, timeout=120)
            produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
            checks += produced
            checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0 and bool(produced),
                           "detail": f"{r.returncode} {r.stderr.strip()[-200:]}"})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    sources = {f"src/server/game/Entities/Player/{h}": blob((PLAYER / h).read_bytes()) for h in HEADERS}
    for rel in ("src/server/database/Database/Implementation/PB59CustodyWriter.h",
                "src/server/database/Database/Implementation/PB59CustodyBoot.h",
                "src/server/database/Database/Implementation/PB59CustodyClearance.h", CUSTODY, GRANTS,
                "tests/pb59/custody_db/mysql_marker_session.h", "tests/pb59/collector_db/clearance_e2e_case.cpp",
                "tests/pb59/collector_db/run_clearance_e2e_acceptance.py"):
        sources[rel] = blob((SOURCE / rel).read_bytes())
    report = {"approval": args.approval, "release_acceptance": False, "with_keys": args.with_keys,
              "scope": "test-only: #179/#181/#182 whole-inventory clearance end to end on a real disposable MySQL; "
                       "harness review/grant evidence; synthetic rows",
              "sources": sources, "checks": checks, "cases": len(cases), "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
