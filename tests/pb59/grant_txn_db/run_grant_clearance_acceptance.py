#!/usr/bin/env python3
"""TEST-ONLY: whole-inventory clearance after a #190 grant COMMIT lost its acknowledgement, on a disposable MySQL.

W4 showed that a lost acknowledgement leaves either both grant rows durable ("applied") or none ("not_applied"),
with #190 reporting Unconfirmed and retaining custody in both. This runner proves what the operator can then do:
#179/#181/#182 clearance succeeds only when the reviewed grant disposition matches what the database holds.

Each case gets a new database holding the exact base character schemas, the stable recovery_item migration and the
exact custody and grant ledger templates (provision() of run_clearance_e2e_acceptance.py). grant_clearance_case.cpp
seals the grants with the exact Writer, runs the exact ProtectedGrantWriter and MySqlGrantTransaction through
run_grant_txn_db_acceptance.py's lossy proxy, then runs WholeInventoryClearance on a direct connection.

The drivers connect as the disposable instance's root over its socket: no account or password is created. Isolation,
approval and teardown rules are those of the other pb59 runners. The report sets release_acceptance false.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "collector_db"))
from run_grant_txn_db_acceptance import Proxy, build  # noqa: E402
from run_clearance_e2e_acceptance import CUSTODY, GRANTS, provision  # noqa: E402
from run_collector_db_acceptance import (EXPECTED_VERSION, MIGRATION, MYSQLD, SOURCE, STABLE_CORE,  # noqa: E402
                                         TABLES, Server, die)

INPUTS = ["tests/pb59/grant_txn_db/grant_clearance_case.cpp", "tests/pb59/grant_txn_db/grant_txn_session.h",
          "tests/pb59/grant_txn_db/run_grant_clearance_acceptance.py",
          "tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py",
          "tests/pb59/collector_db/run_clearance_e2e_acceptance.py",
          "tests/pb59/custody_db/mysql_marker_session.h",
          "src/server/database/Database/Implementation/PB59MySqlGrantTransaction.h",
          "src/server/database/Database/Implementation/PB59ProtectedGrantWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyBoot.h",
          "src/server/database/Database/Implementation/PB59CustodyClearance.h",
          "src/server/game/Entities/Player/PB59WholeInventoryClearance.h",
          "src/server/game/Entities/Player/PB59MySqlWholeInventoryCollector.h", CUSTODY, GRANTS]
INPUTS += [f"data/sql/base/db_characters/{table}.sql" for table in TABLES]


def blob(rel):
    data = (SOURCE / rel).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--override", help="mutant runs only: <header name>=<path>")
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
    (root / "build").mkdir(mode=0o700)
    binary = build(root / "build", args.override, "grant_clearance_case.cpp")
    listed = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.splitlines()
    cases = [line.split() for line in listed]
    server = Server(root, user)
    checks, runs = [], []
    try:
        server.start()
        for index, (case, mode) in enumerate(cases):
            db = f"pb59g_{index}"
            provision(server, db)
            grant_socket = root / "run" / "proxy.sock"
            proxy = Proxy(grant_socket, server.sock, mode)
            try:
                r = subprocess.run([str(binary), str(server.sock), str(grant_socket), EXPECTED_VERSION, case, db],
                                   capture_output=True, text=True, timeout=120)
            finally:
                proxy.close()
                grant_socket.unlink()
            produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
            checks += produced
            expected_events = (["commit_seen", "commit_reply_swallowed"] if mode == "applied"
                               else ["commit_seen", "commit_dropped_before_server"])
            checks.append({"case": case, "check": f"proxy_{mode}", "ok": proxy.events[:2] == expected_events,
                           "detail": str(proxy.events)})
            checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0 and bool(produced),
                           "detail": f"{r.returncode} {r.stderr.strip()[-200:]}"})
            runs.append({"case": case, "mode": mode, "proxy_events": proxy.events})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head, "override": args.override,
              "scope": "test-only: #179/#181/#182 clearance of a root after a #190 lost COMMIT acknowledgement, on a "
                       "real disposable MySQL; harness review evidence; synthetic rows; root over the socket only",
              "sources": {rel: blob(rel) for rel in INPUTS}, "migration": f"{STABLE_CORE}:{MIGRATION}",
              "runs": runs, "checks": checks, "cases": len(cases), "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
