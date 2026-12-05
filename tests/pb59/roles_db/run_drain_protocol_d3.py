#!/usr/bin/env python3
"""TEST-ONLY: CS01's D3 drain protocol as isolated fixture controls on a disposable MySQL (#68 7438496262).

drain_protocol_case.cpp holds a HARNESS prototype of the protocol CS01 set out (fence, enumerate, verify, terminate,
post-check, reconcile the exact durable state, attest grants under a closed application gate, reopen) and runs it
against the exact Core OperatorClearance. This runner provisions as run_drain_barrier_d3.py does, adds the
application gate row (pb59_test_gate), seeds root (1,1) with the exact Writer before each case, and resets the gate
and the account afterwards. For the restart case it really restarts mysqld on the same data directory between the
two halves.

Passwords are random, live only in this process and the children's environment, and are never written out. The
instance is deleted afterwards. The report sets release_acceptance false.
"""
import argparse
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_lock_tables_d1a import (ACCOUNTS, CUSTODY_DB, D1A_GRANTS, SOURCE, STORE, TEMPLATES, build,  # noqa: E402
                                 plan_grants, preflight, provision)
from run_writer_db_acceptance import EXPECTED_VERSION, MYSQLD, Server, die  # noqa: E402

AFTER_RESTART = "restart_after"


def restart(server):
    """Stop mysqld and start it again on the same data directory (Server.start would initialize a new one)."""
    server.stop()
    server.proc = subprocess.Popen([MYSQLD, "--no-defaults", f"--user={server.user}", f"--datadir={server.data}",
                                    f"--socket={server.sock}", f"--pid-file={server.root / 'run/mysqld.pid'}",
                                    f"--log-error={server.log}", "--skip-networking", "--mysqlx=OFF",
                                    f"--secure-file-priv={server.root / 'nofiles'}"],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(600):
        if server.proc.poll() is not None:
            die(f"mysqld exited early on restart; see {server.log}")
        if server.sock.exists() and server.sql("SELECT 1", "mysql") == "1":
            return
        time.sleep(0.1)
    die("mysqld did not come back")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root, user = preflight(args)
    binary = build(root / "build", "drain_protocol_case.cpp")
    cases = [c for c in subprocess.run([str(binary), "--list"], capture_output=True, text=True,
                                       check=True).stdout.split() if c not in ("seed", AFTER_RESTART)]
    server = Server(root, user)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    grants = [g for g in plan_grants() if "pb59_custody_all" not in g] + D1A_GRANTS
    checks = []

    def root_sql(statement, db="mysql"):
        out = server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:80]}")
        return out

    def run(case, account, extra_env=None):
        env = dict(os.environ, PB59_PASSWORD=passwords[account], PB59_WRITER_PASSWORD=passwords["pb59_writer"],
                   PB59_WORLD_PASSWORD=passwords["acore_world"], **(extra_env or {}))
        r = subprocess.run([str(binary), str(server.sock), EXPECTED_VERSION, case, account], capture_output=True,
                           text=True, timeout=180, env=env)
        produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
        checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0 and bool(produced),
                       "detail": f"{r.returncode} {r.stderr.strip()[-200:]}"})
        return produced

    try:
        server.start()
        provision(server, passwords, grants)
        root_sql("CREATE TABLE pb59_test_gate (id INT PRIMARY KEY, open TINYINT NOT NULL) ENGINE=InnoDB", CUSTODY_DB)
        root_sql("INSERT INTO pb59_test_gate VALUES (1, 1)", CUSTODY_DB)
        for case in cases:
            for sql in ("DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                        "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt",
                        f"UPDATE {STORE} SET last_generation = 0", "UPDATE pb59_test_gate SET open = 1"):
                root_sql(sql, CUSTODY_DB)
            root_sql("ALTER USER 'pb59_operator'@'localhost' ACCOUNT UNLOCK")
            seeded = run("seed", "pb59_writer")
            checks.extend(dict(c, case=case, check="seed/" + c["check"]) for c in seeded)
            produced = run(case, "pb59_operator")
            checks.extend(produced)
            if case == "restart_closed":
                baseline = next((c["detail"] for c in produced if c["check"] == "baseline_grants"), "")
                restart(server)
                checks.append({"case": case, "check": "mysqld_restarted_same_datadir", "ok": True, "detail": ""})
                checks.extend(run(AFTER_RESTART, "pb59_operator", {"PB59_BASELINE_GRANTS": baseline}))
            # No session of the case may survive it, and nothing may change the bystander accounts.
            left = root_sql("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER IN ('pb59_operator', "
                            "'pb59_writer', 'acore_world')")
            checks.append({"case": case, "check": "no_sessions_left", "ok": left == "0", "detail": left})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    blobs = {}
    for rel in (["tests/pb59/roles_db/drain_protocol_case.cpp", "tests/pb59/roles_db/run_drain_protocol_d3.py",
                 "tests/pb59/roles_db/run_lock_tables_d1a.py", "tests/pb59/roles_db/run_roles_db_acceptance.py",
                 "tests/pb59/custody_db/mysql_marker_session.h"] + TEMPLATES +
                [f"src/server/database/Database/Implementation/{h}" for h in
                 ("PB59CustodyWriter.h", "PB59CustodyBoot.h", "PB59CustodyClearance.h")]):
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head,
              "scope": "test-only D3 drain protocol prototype (harness) against the exact OperatorClearance on a "
                       "disposable MySQL; passwords not recorded",
              "sources": blobs, "grants": grants, "cases": cases + [AFTER_RESTART], "checks": checks,
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(cases) + 1} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
