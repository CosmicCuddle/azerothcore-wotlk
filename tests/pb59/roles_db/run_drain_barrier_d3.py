#!/usr/bin/env python3
"""TEST-ONLY: D3 admission and drain barrier controls (CS01 #80 7423123607 D3) on a disposable MySQL.

CS01 chose D3 (a) with an enforced administrative admission and drain barrier: disable new operations, drain or
terminate affected sessions, confirm transaction outcomes while custody is retained, only then revoke or change
authority, and reattest fresh sessions before reopening. This runner shows what each step does and does not achieve
for the exact OperatorClearance while an operator transaction is in flight (drain_barrier_case.cpp).

Provisioning, isolation and approval are run_lock_tables_d1a.py's: the plan accounts and grants plus the D1-A
LOCK TABLES grant, which the operator's FOR UPDATE reads need. Before each case the store is emptied and the exact
Writer writes root (1,1). Afterwards the runner reads the durable outcome as root: whether the root was cleared and
whether owner 500 is still held.

Passwords are random, live only in this process and the children's environment, and are never written to disk or to
the report. The instance is deleted afterwards. The report sets release_acceptance false.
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
from run_lock_tables_d1a import (ACCOUNTS, CUSTODY_DB, D1A_GRANTS, SOURCE, STORE, TEMPLATES, build,  # noqa: E402
                                 plan_grants, preflight, provision)
from run_writer_db_acceptance import EXPECTED_VERSION, Server, die  # noqa: E402

# Durable outcome each case must leave: "cleared" (root cleared, owner released) or "retained".
OUTCOME = {
    "control": "cleared",
    "account_lock_mid_transaction": "cleared",
    "revoke_before_release": "retained",
    "revoke_before_commit": "cleared",
    "kill_query_is_not_drain": "cleared",
    "drain_kill_mid_transaction": "retained",
    "drain_kill_before_commit": "retained",
    "client_disconnect_mid_transaction": "retained",
    "commit_ack_lost": "cleared",            # the operator saw Unconfirmed; only the durable read tells the truth
    "failed_drain_other_account": "cleared",
    "same_account_can_kill": "retained",
    "reattest_fresh_session": "retained",
}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root, user = preflight(args)
    binary = build(root / "build", "drain_barrier_case.cpp")
    cases = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.split()
    if sorted(c for c in cases if c != "seed") != sorted(OUTCOME):
        die("case list and expected outcomes differ")
    server = Server(root, user)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    grants = [g for g in plan_grants() if "pb59_custody_all" not in g] + D1A_GRANTS
    checks = []

    def root_sql(statement, db="mysql"):
        out = server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:80]}")
        return out

    def run(case, account):
        env = dict(os.environ, PB59_PASSWORD=passwords[account], PB59_WRITER_PASSWORD=passwords["pb59_writer"])
        r = subprocess.run([str(binary), str(server.sock), EXPECTED_VERSION, case, account], capture_output=True,
                           text=True, timeout=120, env=env)
        produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
        checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0 and bool(produced),
                       "detail": f"{r.returncode} {r.stderr.strip()[-200:]}"})
        return produced

    try:
        server.start()
        provision(server, passwords, grants)
        for case in sorted(OUTCOME):
            for sql in ("DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                        "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt",
                        f"UPDATE {STORE} SET last_generation = 0"):
                root_sql(sql, CUSTODY_DB)
            seeded = run("seed", "pb59_writer")
            checks += [dict(c, case=case, check="seed/" + c["check"]) for c in seeded]
            checks += run(case, "pb59_operator")
            state = root_sql("SELECT CONCAT_WS('|', (SELECT cleared_at IS NOT NULL FROM pb59_custody_attempt WHERE "
                             "generation = 1 AND ordinal = 1), (SELECT COUNT(*) FROM pb59_custody_active_owner "
                             "WHERE owner_guid = 500), (SELECT COUNT(*) FROM pb59_custody_active_item))", CUSTODY_DB)
            want = "1|0|0" if OUTCOME[case] == "cleared" else "0|1|3"
            checks.append({"case": case, "check": f"durable_outcome_{OUTCOME[case]}", "ok": state == want,
                           "detail": state})
            # The barrier's last step: grants and account state are as provisioned again before the next case.
            locked = root_sql("SELECT account_locked FROM mysql.user WHERE user = 'pb59_operator'")
            checks.append({"case": case, "check": "operator_unlocked_after", "ok": locked == "N", "detail": locked})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    blobs = {}
    for rel in (["tests/pb59/roles_db/drain_barrier_case.cpp", "tests/pb59/roles_db/run_drain_barrier_d3.py",
                 "tests/pb59/roles_db/run_lock_tables_d1a.py", "tests/pb59/roles_db/run_roles_db_acceptance.py",
                 "tests/pb59/custody_db/mysql_marker_session.h"] + TEMPLATES +
                [f"src/server/database/Database/Implementation/{h}" for h in
                 ("PB59CustodyWriter.h", "PB59CustodyBoot.h", "PB59CustodyClearance.h")]):
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head,
              "scope": "test-only D3 admission and drain barrier controls on a disposable MySQL; passwords not "
                       "recorded",
              "sources": blobs, "grants": grants, "expected_outcomes": OUTCOME, "checks": checks,
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(OUTCOME)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
