#!/usr/bin/env python3
"""TEST-ONLY: the native journal writer (format 2), RecordMySqlRestartGrantMarker and ClearMySqlRestartGrant (#206)
on a disposable MySQL.

native_journal_case.cpp runs each case as two processes on fresh databases:
- "setup" writes the root, seal and grants. The exact grant transaction writes the selected-set journal in the same
  transaction as the items. Setup then applies the case's faults. Optionally it goes through the proxy, which loses
  the grant COMMIT's acknowledgement.
- "record" is the restarted operator. It hands a dedicated connection to the exact RecordMySqlRestartGrantMarker.
  Optionally that connection goes through the proxy too, which loses the marker COMMIT's acknowledgement.
- "clear", for the cases that have it, is a third process: the restarted clearance operator hands a new connection to
  the exact ClearMySqlRestartGrant with a fresh approval. Optionally through the proxy, which loses the clearance
  COMMIT's acknowledgement.

The custody and Characters schemas are separate, as #203 requires. Principals:
- pb59_writer: holds nothing itself. #208 requires an active role on the writer lease too, so its default role
  pb59_writer_role has the R1 custody grants, INSERT only on the two journal tables, and INSERT and SELECT on the two
  inventory tables (the writer rereads its rows before commit).
- pb59_restart_operator: holds nothing itself. Its default role pb59_restart_role has the scoped custody and inventory
  reads, LOCK TABLES on the custody schema, and INSERT on the marker table only.
- pb59_restart_clearer: holds nothing itself. Its default role pb59_restart_clearance_role has the same scoped reads
  and LOCK TABLES, UPDATE on the four clearance columns of pb59_custody_attempt, and DELETE on the two active-key
  tables. No journal, marker or inventory write.
- acore_world: the Characters schema only.

Each case recreates the databases, principals and role. Passwords are random, live only in this process and the
children's environment, and are never written out. The journal DDL is test-only (native_journal_tables.test.sql).
The report sets release_acceptance false.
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
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
from test_approval_ledger import initialize_approval_ledger  # noqa: E402  (Codex #240 ledger schema)
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "roles_db"))
from run_grant_txn_db_acceptance import Proxy, build  # noqa: E402
from run_roles_db_acceptance import CUSTODY_TABLES  # noqa: E402
from run_collector_db_acceptance import (EXPECTED_VERSION, MIGRATION, MYSQLD, PLAYER, SOURCE,  # noqa: E402
                                         STABLE_CORE, TABLES, Server, die)

CUSTODY, CHARS = "acore_pb59_custody", "acore_characters"
DDL = HERE / "native_journal_tables.test.sql"
TEMPLATES = ["data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in",
             "data/sql/updates/pending_db_characters/pb59_custody_grants_v1.sql.in"]
WRITER, OPERATOR, WORLD, ROLE = "pb59_writer", "pb59_restart_operator", "acore_world", "pb59_restart_role"
CLEARER, CLEAR_ROLE = "pb59_restart_clearer", "pb59_restart_clearance_role"
WRITER_ROLE = "pb59_writer_role"
JOURNAL = ["pb59_custody_grant_write_set", "pb59_custody_grant_write_member"]
MARKER = "pb59_custody_restart_marker"
INPUTS = ["tests/pb59/grant_txn_db/native_journal_case.cpp", "tests/pb59/grant_txn_db/native_journal_tables.test.sql",
          "tests/pb59/grant_txn_db/run_native_journal_acceptance.py", "tests/pb59/grant_txn_db/grant_txn_session.h",
          "tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py",
          "tests/pb59/custody_db/mysql_marker_session.h",
          "src/server/game/Entities/Player/PB59MySqlRestartGrantMarker.h",
          "src/server/game/Entities/Player/PB59RestartGrantMarker.h",
          "src/server/game/Entities/Player/PB59MySqlRestartGrantClearance.h",
          "src/server/game/Entities/Player/PB59RestartGrantClearance.h",
          "src/server/game/Entities/Player/PB59RecoveryProofPolicy.h",
          "src/server/game/Entities/Player/PB59MySqlRecoveryFence.h",
          "src/server/game/Entities/Player/PB59MySqlRecoveryStatusOwner.h",
          "src/server/game/Entities/Player/PB59MySqlRecoveryStatusSession.h",
          "src/server/game/Entities/Player/PB59DurableRecoveryStatus.h",
          "src/server/game/Entities/Player/PB59AuthenticatedRecoveryStatus.h",
          "src/server/game/Entities/Player/PB59DurableApprovalLedger.h",
          "src/server/game/Entities/Player/PB59SignedRecoveryEvidence.h",
          "src/server/game/Entities/Player/PB59GatewayReconciliation.h",
          "src/server/game/Entities/Player/PB59RestartRecoveryGateway.h",
          "src/server/game/Entities/Player/PB59RestartReviewEncoding.h",
          "src/server/game/Entities/Player/PB59RestartRecoverySnapshot.h",
          "src/server/game/Entities/Player/PB59UnchangedRecoverySnapshot.h",
          "src/server/game/Entities/Player/PB59MySqlRestartRecoverySnapshot.h",
          "src/server/game/Entities/Player/PB59MySqlUnchangedRecoverySnapshot.h",
          "src/server/game/Entities/Player/PB59LegacyRecoveryGateway.h",
          "src/server/database/Database/Implementation/PB59MySqlCustodyObserver.h",
          "src/server/database/Database/Implementation/PB59GatewayStartup.h",
          "tests/pb59/fixtures/PB59Ed25519Fixture.h",
          "tests/pb59/test_approval_ledger.py",
          "src/server/game/Entities/Player/PB59WholeInventoryClearance.h",
          "src/server/game/Entities/Player/PB59WholeInventoryCollector.h",
          "src/server/game/Entities/Player/PB59MySqlWholeInventoryCollector.h",
          "src/server/database/Database/Implementation/PB59GrantJournalCodec.h",
          "src/server/database/Database/Implementation/PB59MySqlCustodyConnection.h",
          "src/server/database/Database/Implementation/PB59MySqlGrantTransaction.h",
          "src/server/database/Database/Implementation/PB59ProtectedGrantWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyBoot.h",
          "src/server/database/Database/Implementation/PB59CustodyClearance.h",
          "src/server/database/Database/Implementation/PB59SealedGrantRead.h"] + TEMPLATES
INPUTS += [f"data/sql/base/db_characters/{table}.sql" for table in TABLES]
# Core #252/#253: the settlement authority exists only from that pin on.
INPUTS += [rel for rel in ["src/server/game/Entities/Player/PB59RecoverySettlementAuthority.h"]
           if (SOURCE / rel).exists()]


def blob(rel):
    data = (SOURCE / rel).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def grants():
    w, o = WRITER_ROLE, ROLE
    out = [f"GRANT SELECT, UPDATE (last_generation) ON {CUSTODY}.pb59_custody_store TO {w}"]
    out += [f"GRANT SELECT, INSERT ON {CUSTODY}.{t} TO {w}" for t in CUSTODY_TABLES[1:]]
    out += [f"GRANT LOCK TABLES ON {CUSTODY}.* TO {w}"]
    out += [f"GRANT INSERT ON {CUSTODY}.{t} TO {w}" for t in JOURNAL]
    # #210 (CS01 #68 7440166192, draft and disposable role only): SELECT on exactly the compared journal columns.
    key = "installation_id, realm_id, generation, ordinal"
    out += [f"GRANT SELECT ({key}, restore_epoch, allocator_incarnation, selection_digest, format_version, "
            f"selected_count, plan_serial) ON {CUSTODY}.{JOURNAL[0]} TO {w}",
            f"GRANT SELECT ({key}, `position`, item_guid, payload) ON {CUSTODY}.{JOURNAL[1]} TO {w}"]
    out += [f"GRANT SELECT, INSERT ON {CHARS}.{t} TO {w}" for t in ("item_instance", "character_inventory")]
    out += [f"GRANT {w} TO '{WRITER}'@'localhost'", f"SET DEFAULT ROLE {w} TO '{WRITER}'@'localhost'"]
    out += [f"GRANT SELECT ON {CUSTODY}.{t} TO {o}" for t in CUSTODY_TABLES + JOURNAL + [MARKER]]
    out += [f"GRANT LOCK TABLES ON {CUSTODY}.* TO {o}", f"GRANT INSERT ON {CUSTODY}.{MARKER} TO {o}"]
    out += [f"GRANT SELECT ON {CHARS}.{t} TO {o}" for t in TABLES]
    out += [f"GRANT {o} TO '{OPERATOR}'@'localhost'", f"SET DEFAULT ROLE {o} TO '{OPERATOR}'@'localhost'"]
    c = CLEAR_ROLE
    out += [f"GRANT SELECT ON {CUSTODY}.{t} TO {c}" for t in CUSTODY_TABLES + JOURNAL + [MARKER]]
    out += [f"GRANT LOCK TABLES ON {CUSTODY}.* TO {c}",
            f"GRANT UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest) "
            f"ON {CUSTODY}.pb59_custody_attempt TO {c}"]
    out += [f"GRANT DELETE ON {CUSTODY}.{t} TO {c}" for t in ("pb59_custody_active_item", "pb59_custody_active_owner")]
    out += [f"GRANT SELECT ON {CHARS}.{t} TO {c}" for t in TABLES]
    out += [f"GRANT {c} TO '{CLEARER}'@'localhost'", f"SET DEFAULT ROLE {c} TO '{CLEARER}'@'localhost'"]
    out += [f"GRANT SELECT, INSERT, UPDATE, DELETE ON {CHARS}.* TO '{WORLD}'@'localhost'"]
    return out


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--override", action="append", help="mutant runs only: <header name>=<path>, repeatable")
    p.add_argument("--only", help="comma-separated case names (debugging)")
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
    if len(str(root / "run/proxy.sock").encode()) > 107:
        die("socket path too long")
    root.mkdir(mode=0o700)
    work = root / "build"
    work.mkdir(mode=0o700)
    # #240, #243: the status owner and transports pull in most PB59 player headers; copy them all.
    for header in sorted(PLAYER.glob("PB59*.h")):
        shutil.copyfile(header, work / header.name)
    binary = build(work, args.override, "native_journal_case.cpp")   # an override replaces the copies above
    listed = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.splitlines()
    cases = [line.split() for line in listed]
    if args.only:
        wanted = set(args.only.split(","))
        cases = [c for c in cases if c[0] in wanted]
    passwords = {name: secrets.token_urlsafe(24) for name in (WRITER, OPERATOR, WORLD, CLEARER)}
    env = dict(os.environ, PB59_PASSWORD=passwords[WRITER], PB59_OPERATOR_PASSWORD=passwords[OPERATOR],
               PB59_WORLD_PASSWORD=passwords[WORLD], PB59_CLEARER_PASSWORD=passwords[CLEARER])
    migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                               capture_output=True, text=True, check=True).stdout
    server = Server(root, user)
    checks, runs = [], []

    def sql(statement, db="mysql", stdin=None):
        out = server.sql(statement, db, stdin=stdin) if stdin is not None else server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:100] or 'stdin script (not echoed)'}")
        return out

    def fresh():
        for name in (WRITER, OPERATOR, WORLD, CLEARER):
            sql(f"DROP USER IF EXISTS '{name}'@'localhost'")
        sql(f"DROP ROLE IF EXISTS {ROLE}, {CLEAR_ROLE}, {WRITER_ROLE}")
        for db in (CUSTODY, CHARS):
            sql(f"DROP DATABASE IF EXISTS {db}")
            sql(f"CREATE DATABASE {db}")
        for table in TABLES:
            sql("", CHARS, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text())
        sql("", CHARS, stdin=migration)
        for path in TEMPLATES:
            sql("", CUSTODY, stdin="\n".join(line for line in (SOURCE / path).read_text().splitlines()
                                             if not line.startswith("--")))
        sql("", CUSTODY, stdin=DDL.read_text())
        # Passwords go over stdin to the root client, never on a command line.
        sql("", "mysql", stdin="".join(f"CREATE USER '{n}'@'localhost' IDENTIFIED BY '{pw}';\n"
                                       for n, pw in passwords.items())
                + f"CREATE ROLE {ROLE}, {CLEAR_ROLE}, {WRITER_ROLE};\n")
        for statement in grants():
            sql(statement)

    try:
        server.start()
        for case, setup_mode, record_mode, clear_mode in cases:
            fresh()
            # #240: a fresh real SQLite approval ledger per case, initialized by Codex's own fixture helper.
            ledger = root / "run" / "status-ledger.sqlite"
            ledger.unlink(missing_ok=True)
            initialize_approval_ledger(ledger)
            env["PB59_STATUS_LEDGER"] = str(ledger)
            socket_path = root / "run" / "proxy.sock"
            events = {}
            phases = [("setup", setup_mode), ("record", record_mode)]
            phases += [] if clear_mode == "skip" else [("clear", clear_mode)]
            for phase, mode in phases:
                proxy = Proxy(socket_path, server.sock, None if mode == "none" else mode, 0)
                try:
                    r = subprocess.run([str(binary), str(server.sock), str(socket_path), EXPECTED_VERSION, case,
                                        phase], capture_output=True, text=True, timeout=180, env=env)
                finally:
                    proxy.close()
                    if socket_path.exists():
                        socket_path.unlink()
                lines = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
                events[phase] = proxy.events
                checks.append({"case": case, "check": f"{phase}_exit_status_0", "phase": phase,
                               "ok": r.returncode == 0 and bool(lines),
                               "detail": f"{r.returncode} {r.stderr.strip()[-300:]}".strip()})
                checks += [dict(c, phase=phase) for c in lines]
                if mode != "none":
                    want = (["commit_seen", "commit_reply_swallowed"] if mode == "applied"
                            else ["commit_seen", "commit_dropped_before_server"])
                    checks.append({"case": case, "check": f"proxy_{phase}_{mode}", "phase": phase,
                                   "ok": proxy.events[:2] == want, "detail": str(proxy.events)})
            left = sql("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER IN "
                       f"('{WRITER}', '{OPERATOR}', '{WORLD}', '{CLEARER}')")
            checks.append({"case": case, "check": "no_sessions_left", "phase": "after", "ok": left == "0",
                           "detail": left})
            runs.append({"case": case, "setup_mode": setup_mode, "record_mode": record_mode,
                         "clear_mode": clear_mode, "proxy_events": events})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head, "only": args.only,
              "override": args.override,
              "scope": "test-only: exact native journal writer (format 2), exact RecordMySqlRestartGrantMarker and "
                       "exact ClearMySqlRestartGrant with #208 session attestation and the #210 stored-journal "
                       "readback on a real disposable MySQL "
                       "with separate custody and Characters "
                       "schemas; exact Writer root and seal; HARNESS DDL, principals, roles, fixture-only review and "
                       "approval sources and connection set-up; synthetic rows, none an authentic committed "
                       "selection; passwords not recorded",
              "sources": {rel: blob(rel) for rel in INPUTS}, "migration": f"{STABLE_CORE}:{MIGRATION}",
              "grants": grants(), "runs": runs, "checks": checks, "cases": len(cases), "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
