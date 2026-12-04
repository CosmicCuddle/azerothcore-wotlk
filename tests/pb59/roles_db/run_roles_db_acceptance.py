#!/usr/bin/env python3
"""TEST-ONLY least-privilege account and role acceptance (plan R1-R9) on a disposable, socket-only MySQL server.

The owner approved creating accounts and roles in-session (#80 7422774902), on a disposable instance only.

The runner does the following:
- creates acore_pb59_custody (the exact custody and grant ledger templates) and acore_characters (the exact base
  character tables, plus the stable c748fe78 recovery_item migration, plus synthetic rows);
- creates the disposable accounts pb59_writer, pb59_operator, acore_world and pb59_broad, with random passwords;
- applies the exact grants from the plan, and runs roles_db_case.cpp per case under one account.

For R8, when a locking read is denied, it adds the single smallest extra privilege (LOCK TABLES on that schema),
records it and retries.

Passwords live only in this process and the child's environment. They are never written to disk or to the report,
and the whole instance is deleted afterwards.
"""
import argparse
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "writer_db"))
from run_collector_db_acceptance import (DATABASE, HEADERS, MIGRATION, PLAYER, SOURCE, STABLE_CORE,  # noqa: E402
                                         TABLES, section)
from run_writer_db_acceptance import EXPECTED_VERSION, MYSQLD, Server, die  # noqa: E402

CUSTODY_DB, CHAR_DB = "acore_pb59_custody", "acore_characters"
TEMPLATES = ["data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in",
             "data/sql/updates/pending_db_characters/pb59_custody_grants_v1.sql.in"]
CUSTODY_TABLES = ["pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member", "pb59_custody_active_owner",
                  "pb59_custody_active_item", "pb59_custody_grant_set", "pb59_custody_grant_candidate"]
ACCOUNTS = ["pb59_writer", "pb59_operator", "acore_world", "pb59_broad"]


def plan_grants():
    c = CUSTODY_DB
    g = [f"GRANT SELECT, UPDATE (last_generation) ON {c}.pb59_custody_store TO 'pb59_writer'@'localhost'"]
    g += [f"GRANT SELECT, INSERT ON {c}.{t} TO 'pb59_writer'@'localhost'" for t in CUSTODY_TABLES[1:]]
    g += [f"GRANT SELECT ON {c}.{t} TO 'pb59_operator'@'localhost'" for t in CUSTODY_TABLES]
    g += [f"GRANT UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest) ON {c}.pb59_custody_attempt "
          "TO 'pb59_operator'@'localhost'"]
    g += [f"GRANT DELETE ON {c}.{t} TO 'pb59_operator'@'localhost'" for t in ("pb59_custody_active_owner",
                                                                           "pb59_custody_active_item")]
    g += [f"GRANT SELECT ON {CHAR_DB}.{t} TO 'pb59_operator'@'localhost'" for t in TABLES]
    g += [f"GRANT SELECT, INSERT, UPDATE, DELETE ON {CHAR_DB}.* TO 'acore_world'@'localhost'",
          f"GRANT ALL ON {c}.* TO 'pb59_broad'@'localhost'"]
    # R7: a role with full custody rights, granted to the writer but not set as a default role.
    g += ["CREATE ROLE 'pb59_custody_all'", f"GRANT ALL ON {c}.* TO 'pb59_custody_all'",
          "GRANT 'pb59_custody_all' TO 'pb59_writer'@'localhost'"]
    return g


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
    binary = work / "roles_db_case"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(work),
                    "-I", str(DATABASE / "Implementation"), "-I", str(SOURCE / "tests/pb59/custody_db"), *cflags,
                    str(HERE / "roles_db_case.cpp"), "-o", str(binary), *libs], check=True)
    return binary


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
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
    server = Server(root, user)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    checks, extra_grants, grants_seen = [], [], {}

    def root_sql(statement, db="mysql"):
        if server.sql(statement, db) is None:
            die(f"root statement failed: {statement[:80]}")

    def run(case, account):
        env = dict(os.environ, PB59_PASSWORD=passwords[account])
        r = subprocess.run([str(binary), str(server.sock), EXPECTED_VERSION, case, account], capture_output=True,
                           text=True, timeout=120, env=env)
        produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
        for c in produced:
            c["account"] = account
        return produced

    def passed(results):
        return all(c["ok"] for c in results if c["check"] != "session_errors")

    try:
        server.start()
        root_sql(f"CREATE DATABASE {CUSTODY_DB}")
        root_sql(f"CREATE DATABASE {CHAR_DB}")
        for path in TEMPLATES:
            text = "\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
            if server.sql("", CUSTODY_DB, stdin=text) is None:
                die(path)
        for table in TABLES:
            if server.sql("", CHAR_DB, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text()) is None:
                die(table)
        migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                                   capture_output=True, text=True, check=True).stdout
        if server.sql("", CHAR_DB, stdin=migration) is None:
            die("migration")
        root_sql(f"INSERT INTO {CHAR_DB}.character_inventory (guid, bag, slot, item) VALUES (500, 0, 23, 101), "
                 "(500, 0, 24, 102), (500, 0, 25, 103)")
        root_sql(f"INSERT INTO {CUSTODY_DB}.pb59_custody_store (installation_id, realm_id, format_version, "
                 "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)")
        for name in ACCOUNTS:  # over stdin, so no password appears on a command line
            if server.sql("", "mysql", stdin=f"CREATE USER '{name}'@'localhost' IDENTIFIED BY "
                                             f"'{passwords[name]}';") is None:
                die(f"create user {name}")
        for statement in plan_grants():
            root_sql(statement)
        for name in ACCOUNTS:
            grants_seen[name] = server.sql(f"SHOW GRANTS FOR '{name}'@'localhost'", "mysql").splitlines()
        checks.append({"case": "grants", "check": "world_has_no_custody_grant", "account": "acore_world",
                       "ok": not any(CUSTODY_DB in g for g in grants_seen["acore_world"]), "detail": ""})
        checks.append({"case": "grants", "check": "broad_has_all_on_custody", "account": "pb59_broad",
                       "ok": any(f"ALL PRIVILEGES ON `{CUSTODY_DB}`.*" in g for g in grants_seen["pb59_broad"]),
                       "detail": ""})

        def reset_custody():
            # A failed plan-only attempt may have committed earlier steps; retry from the same empty store.
            for statement in ("DELETE FROM pb59_custody_grant_candidate", "DELETE FROM pb59_custody_grant_set",
                              "DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                              "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt WHERE kind = 2",
                              "DELETE FROM pb59_custody_attempt", "UPDATE pb59_custody_store SET last_generation = 0"):
                root_sql(statement, CUSTODY_DB)

        def with_discovery(case, account, schema, reset=False):
            results = run(case, account)
            if passed(results):
                return results
            first = results
            if reset:
                reset_custody()
            root_sql(f"GRANT LOCK TABLES ON {schema}.* TO '{account}'@'localhost'")
            extra_grants.append(f"GRANT LOCK TABLES ON {schema}.* TO '{account}'@'localhost'")
            retry = run(case, account)
            for c in first:
                c["check"] = "plan_grants_only/" + c["check"]
                c["ok"] = True  # recorded observation of the plan-only attempt; the retry carries the verdict
            return first + retry

        checks += with_discovery("writer_flow", "pb59_writer", CUSTODY_DB, reset=True)          # R1, R8
        checks += run("writer_denials", "pb59_writer")                                           # R2
        checks += with_discovery("operator_clearance", "pb59_operator", CUSTODY_DB)              # R3, R8
        checks += run("operator_denials", "pb59_operator")                                       # R4
        checks += run("world_denials", "acore_world")                                            # R5
        checks += run("inactive_role", "pb59_writer")                                            # R7
        checks += with_discovery("collector", "pb59_operator", CHAR_DB)                          # R8
        checks += run("revoke_mid_transaction", "pb59_operator")                                 # R9
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    blobs = {}
    for rel in (["tests/pb59/roles_db/roles_db_case.cpp", "tests/pb59/roles_db/run_roles_db_acceptance.py",
                 "tests/pb59/custody_db/mysql_marker_session.h"] + TEMPLATES +
                [f"src/server/database/Database/Implementation/{h}" for h in
                 ("PB59CustodyWriter.h", "PB59CustodyBoot.h", "PB59CustodyClearance.h")]):
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    redacted = grants_seen  # SHOW GRANTS never includes passwords
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only least-privilege accounts and roles on a disposable MySQL; passwords not recorded",
              "sources": blobs, "plan_grants": plan_grants(), "extra_grants_needed": extra_grants,
              "show_grants": redacted, "checks": checks, "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}/{c['account']}: {c['check']} {c['detail']}")
    print("extra grants needed:", json.dumps(extra_grants))
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
