#!/usr/bin/env python3
"""TEST-ONLY: the exact #200 RestartGrantMarker<Transport>::Record on a real disposable MySQL, after a restart.

restart_marker_case.cpp runs each case as two processes on one fresh database. "setup" writes the root and seal with
the exact custody Writer, materializes the grants with the exact #190/#195 code (optionally through the proxy, which
loses the grant COMMIT's acknowledgement), writes the harness selected-set journal and the case's faults, then exits
as a crash would. "record" is the restarted operator, connected as the disposable principal pb59_restart_operator with
only the privileges #200's design names; its marker COMMIT can go through the proxy too.

The three proposed tables come from restart_marker_tables.test.sql (test-only DDL; #200 supplies none). The operator's
password is random, lives only in this process and the child's environment, and is never written out. Provisioning,
isolation, approval and teardown follow run_recovery_marker_acceptance.py. The report sets release_acceptance false.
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
sys.path.insert(0, str(HERE.parent / "collector_db"))
from run_grant_txn_db_acceptance import Proxy, build  # noqa: E402
from run_clearance_e2e_acceptance import CUSTODY, GRANTS, provision  # noqa: E402
from run_collector_db_acceptance import (EXPECTED_VERSION, MIGRATION, MYSQLD, PLAYER, SOURCE,  # noqa: E402
                                         STABLE_CORE, TABLES, Server, die)

DDL = HERE / "restart_marker_tables.test.sql"
INPUTS = ["tests/pb59/grant_txn_db/restart_marker_case.cpp", "tests/pb59/grant_txn_db/restart_marker_tables.test.sql",
          "tests/pb59/grant_txn_db/run_restart_marker_acceptance.py", "tests/pb59/grant_txn_db/grant_txn_session.h",
          "tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py",
          "tests/pb59/collector_db/run_clearance_e2e_acceptance.py",
          "tests/pb59/custody_db/mysql_marker_session.h",
          "src/server/game/Entities/Player/PB59RestartGrantMarker.h",
          "src/server/game/Entities/Player/PB59WholeInventoryClearance.h",
          "src/server/game/Entities/Player/PB59MySqlWholeInventoryCollector.h",
          "src/server/database/Database/Implementation/PB59MySqlGrantTransaction.h",
          "src/server/database/Database/Implementation/PB59ProtectedGrantWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyWriter.h",
          "src/server/database/Database/Implementation/PB59CustodyBoot.h",
          "src/server/database/Database/Implementation/PB59CustodyClearance.h",
          "src/server/database/Database/Implementation/PB59SealedGrantRead.h", CUSTODY, GRANTS]
INPUTS += [f"data/sql/base/db_characters/{table}.sql" for table in TABLES]
OPERATOR = "pb59_restart_operator"


def blob(rel):
    data = (SOURCE / rel).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def run_phase(binary, server, target, case, db, phase, env):
    r = subprocess.run([str(binary), str(server.sock), str(target), EXPECTED_VERSION, case, db, phase],
                       capture_output=True, text=True, timeout=180, env=env)
    lines = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
    return r, lines


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--override", help="mutant runs only: <header name>=<path>")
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
    # The marker header isn't in the shared header list; an --override of it replaces this copy inside build().
    shutil.copyfile(PLAYER / "PB59RestartGrantMarker.h", work / "PB59RestartGrantMarker.h")
    binary = build(work, args.override, "restart_marker_case.cpp")
    listed = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.splitlines()
    cases = [line.split() for line in listed]
    if args.only:
        wanted = set(args.only.split(","))
        cases = [c for c in cases if c[0] in wanted]
    password = secrets.token_urlsafe(24)
    record_env = dict(os.environ, PB59_OPERATOR_PASSWORD=password)
    setup_env = {k: v for k, v in os.environ.items() if k != "PB59_OPERATOR_PASSWORD"}
    server = Server(root, user)
    checks, runs = [], []
    try:
        server.start()
        if server.sql("", "mysql", stdin=f"CREATE USER '{OPERATOR}'@'localhost' IDENTIFIED BY '{password}';") is None:
            die("create operator")
        for index, (case, setup_mode, record_mode) in enumerate(cases):
            db = f"pb59m_{index}"
            provision(server, db)
            if server.sql("", db, stdin=DDL.read_text()) is None:
                die(f"restart-marker DDL for {db}")
            socket_path = root / "run" / "proxy.sock"
            events, codes = {}, []
            for phase, mode, env in (("setup", setup_mode, setup_env), ("record", record_mode, record_env)):
                proxy = Proxy(socket_path, server.sock, None if mode == "none" else mode, 0)
                try:
                    r, lines = run_phase(binary, server, socket_path, case, db, phase, env)
                finally:
                    proxy.close()
                    if socket_path.exists():
                        socket_path.unlink()
                events[phase] = proxy.events
                codes.append(f"{phase}={r.returncode} {r.stderr.strip()[-300:]}".strip())
                checks.append({"case": case, "check": f"{phase}_exit_status_0", "phase": phase,
                               "ok": r.returncode == 0 and bool(lines), "detail": codes[-1]})
                checks += [dict(c, phase=phase) for c in lines]
                if mode != "none":
                    want = (["commit_seen", "commit_reply_swallowed"] if mode == "applied"
                            else ["commit_seen", "commit_dropped_before_server"])
                    checks.append({"case": case, "check": f"proxy_{phase}_{mode}", "phase": phase,
                                   "ok": proxy.events[:2] == want, "detail": str(proxy.events)})
            runs.append({"case": case, "setup_mode": setup_mode, "record_mode": record_mode, "proxy_events": events})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head, "override": args.override,
              "only": args.only,
              "scope": "test-only: exact #200 RestartGrantMarker::Record after a restart on a real disposable MySQL; "
                       "exact Writer root and seal, exact #190/#195 materialization; HARNESS selected-set journal, "
                       "DDL, approval source and transport; disposable operator principal with the design's grants; "
                       "synthetic rows",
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
