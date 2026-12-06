#!/usr/bin/env python3
"""TEST-ONLY: the recovery-marker procedure for a root whose grants may be durable (CS01 #68 7425977446 §5).

recovery_marker_case.cpp runs each case as two processes on one fresh disposable database. "setup" writes the root,
seals and materializes the grants with the exact Writer and #190 code, writes recovery markers with that same Writer
and applies the case's fault, then exits as a crash would. "clear" is the restarted operator: it checks the restarted
Writer, rebuilds any marker from the database alone and runs the exact #179/#181/#182 clearance.

Checks named "contract:..." record what the protected-grant contract requires (CS01 #68 7429362201). They are
reported apart from the characterization and are not counted as failures.

Faults come from run_grant_txn_db_acceptance.py's proxy: a grant COMMIT whose acknowledgement is lost ("applied") or
which never reaches the server ("not_applied"), or the same for the custody writer's first marker after its first
three COMMITs pass. Provisioning, isolation, approval and teardown follow run_grant_clearance_acceptance.py. The
drivers connect as the disposable instance's root over its socket. The report sets release_acceptance false.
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

INPUTS = ["tests/pb59/grant_txn_db/recovery_marker_case.cpp", "tests/pb59/grant_txn_db/grant_txn_session.h",
          "tests/pb59/grant_txn_db/run_recovery_marker_acceptance.py",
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
    binary = build(root / "build", args.override, "recovery_marker_case.cpp")
    listed = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.splitlines()
    cases = [line.split() for line in listed]
    server = Server(root, user)
    checks, runs, contract = [], [], []
    try:
        server.start()
        for index, (case, mode, skip) in enumerate(cases):
            db = f"pb59r_{index}"
            provision(server, db)
            fault = None if mode == "none" else mode
            grant_socket = root / "run" / "proxy.sock"
            proxy = Proxy(grant_socket, server.sock, fault, int(skip))
            produced, codes = [], []
            try:
                for phase in ("setup", "clear"):
                    # The crash: setup exits, its connections close and the proxy goes away before clear starts.
                    target = grant_socket if phase == "setup" else server.sock
                    r = subprocess.run([str(binary), str(server.sock), str(target), EXPECTED_VERSION, case, db,
                                        phase], capture_output=True, text=True, timeout=120)
                    lines = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
                    produced += [dict(c, phase=phase) for c in lines if not c["check"].startswith("contract:")]
                    contract += [dict(c, phase=phase) for c in lines if c["check"].startswith("contract:")]
                    codes.append(f"{phase}={r.returncode} {r.stderr.strip()[-200:]}".strip())
                    checks.append({"case": case, "check": f"{phase}_exit_status_0", "phase": phase,
                                   "ok": r.returncode == 0 and bool(lines), "detail": codes[-1]})
                    if phase == "setup":
                        proxy.close()
            finally:
                proxy.close()
                if grant_socket.exists():
                    grant_socket.unlink()
            checks += produced
            if fault:
                faulted = proxy.events[int(skip):int(skip) + 2]
                expected_events = (["commit_seen", "commit_reply_swallowed"] if fault == "applied"
                                   else ["commit_seen", "commit_dropped_before_server"])
                checks.append({"case": case, "check": f"proxy_{fault}_after_{skip}", "ok":
                               proxy.events[:int(skip)] == ["commit_passed"] * int(skip) and
                               faulted == expected_events, "detail": str(proxy.events)})
            runs.append({"case": case, "mode": mode, "skip": int(skip), "proxy_events": proxy.events})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head, "override": args.override,
              "scope": "test-only: the recovery-marker procedure (exact Writer markers, restart, exact clearance) "
                       "for a root whose #190 grants may be durable, on a real disposable MySQL; harness review "
                       "evidence; synthetic rows; root over the socket only",
              "sources": {rel: blob(rel) for rel in INPUTS}, "migration": f"{STABLE_CORE}:{MIGRATION}",
              "runs": runs, "checks": checks,
              # CS01 #68 7429362201: the protected-grant contract, reported apart from the characterization above.
              "contract": contract, "contract_gaps": [c["case"] for c in contract if not c["ok"]],
              "cases": len(cases), "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    for c in contract:
        print(f"CONTRACT {'met ' if c['ok'] else 'GAP '} {c['case']}: {c['check']} actual {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; "
          f"{len(contract)} contract checks, {sum(not c['ok'] for c in contract)} gaps; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
