#!/usr/bin/env python3
"""TEST-ONLY D5 invariants (CS01 #80 7423123607) for the #182 collector, with and without the review-only keys.

The collector scans owner 9003 (link 7001), with requested key 7002 (a miss everywhere) and 7003 (a hit in every
reference table), inside an operator transaction at REPEATABLE READ or READ COMMITTED. A NON-COOPERATING writer then
tries each change that could invalidate the proof, while that transaction is still open. The writer takes no store
lock, uses lock_wait_timeout = 1, and rolls back.

"blocked" means the server made the writer wait, which protects the proof. "allowed" means the change could land
before the operator commits. Each "before scan" case leaves an uncommitted change in flight before the scan starts;
the question is whether the collector refuses (NOWAIT).

Characterization rule:
- with the keys under REPEATABLE READ, every proof-relevant change must be blocked, and the unindexed payload update
  of the hit row is allowed (D5);
- under READ COMMITTED the results are recorded. Gap-less locking there means enforced writer exclusion is required.

Same isolation and approval rules as run_collector_db_acceptance.py.
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_collector_db_acceptance import (EXPECTED_VERSION, MYSQLD, SMALL, Holder, Server, build, die,  # noqa: E402
                                         provision)
from run_collector_index_matrix import BULK_SQL  # noqa: E402

PREFIX = 0x4000 << 48
# (scenario, name, statement, proof-relevant?)
# "miss": requested key 7002 plus owner link 7001, with no reference anywhere. The scan proves absence, which is the
# verdict that can lead to clearance, so any change that would create a reference or alter a consumed value is
# proof-relevant. "hit": requested key 7003 has references, so the verdict is already "refuse". Later changes there
# can't make clearance unsafe and are recorded only.
AFTER = [
    ("miss", "insert_recovery_ref_on_missed_key", "INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) "
     "VALUES (9999, 1, 7002, 1)", True),
    ("miss", "insert_recovery_ref_on_owner_item", "INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) "
     "VALUES (9999, 1, 7001, 1)", True),
    ("miss", "update_unrelated_recovery_row_into_missed_key", "UPDATE recovery_item SET ItemGuid = 7002 "
     "WHERE Guid = 9100 AND ItemGuid = 50010", True),
    ("miss", "insert_foreign_bag_on_missed_key", "INSERT INTO character_inventory (guid, bag, slot, item) "
     "VALUES (9999, 7002, 0, 990001)", True),
    ("miss", "insert_foreign_bag_on_owner_item", "INSERT INTO character_inventory (guid, bag, slot, item) "
     "VALUES (9999, 7001, 0, 990003)", True),
    ("miss", "insert_aura_on_missed_key", "INSERT INTO character_aura (guid, casterGuid, itemGuid, spell, effectMask, "
     "recalculateMask, stackCount, amount0, amount1, amount2, base_amount0, base_amount1, base_amount2, "
     f"maxDuration, remainTime, remainCharges) VALUES (9999, 9999, {PREFIX | 7002}, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, "
     "0, 0, 0)", True),
    ("miss", "insert_loot_on_missed_key", "INSERT INTO item_loot_storage (containerGUID, itemid, count, "
     "randomPropertyId, randomSuffix, follow_loot_rules, freeforall, is_blocked, is_counted, is_underthreshold, "
     "needs_quest) VALUES (7002, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0)", True),
    ("miss", "insert_mail_on_missed_key", "INSERT INTO mail_items (mail_id, item_guid, receiver) "
     "VALUES (99, 7002, 9999)", True),
    ("miss", "insert_mail_on_owner_item", "INSERT INTO mail_items (mail_id, item_guid, receiver) "
     "VALUES (98, 7001, 9999)", True),
    ("miss", "insert_owner_link", "INSERT INTO character_inventory (guid, bag, slot, item) "
     "VALUES (9003, 0, 60, 990002)", True),
    ("miss", "move_owner_link_slot", "UPDATE character_inventory SET slot = 61 WHERE item = 7001", True),
    ("miss", "update_owner_instance_payload", "UPDATE item_instance SET count = 2 WHERE guid = 7001", True),
    ("miss", "update_unrelated_recovery_payload", "UPDATE recovery_item SET Count = 5 WHERE Guid = 9100 "
     "AND ItemGuid = 50011", False),
    ("hit", "delete_hit_recovery_ref", "DELETE FROM recovery_item WHERE Guid = 9003 AND ItemGuid = 7003", False),
    ("hit", "change_hit_recovery_ref_key", "UPDATE recovery_item SET ItemGuid = 999999 WHERE Guid = 9003 "
     "AND ItemGuid = 7003", False),
    ("hit", "update_hit_recovery_payload_only", "UPDATE recovery_item SET Count = 5 WHERE Guid = 9003 "
     "AND ItemGuid = 7003", False),
]
BEFORE = [
    ("miss", "uncommitted_insert_ref_on_missed_key", "INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) "
     "VALUES (9999, 1, 7002, 1)", True),
    ("miss", "uncommitted_insert_owner_link", "INSERT INTO character_inventory (guid, bag, slot, item) "
     "VALUES (9003, 0, 60, 990002)", True),
    ("miss", "uncommitted_unrelated_recovery_payload", "UPDATE recovery_item SET Count = 5 WHERE Guid = 9100 "
     "AND ItemGuid = 50011", False),
]
KEYSETS = {"miss": ["7002"], "hit": ["7003"]}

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
    rows, checks = [], []

    def writer(db, statement):
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root", "--batch", db],
                           input=f"SET SESSION lock_wait_timeout = 1; SET SESSION innodb_lock_wait_timeout = 1; "
                                 f"START TRANSACTION; {statement}; ROLLBACK;", capture_output=True, text=True,
                           timeout=60)
        if r.returncode == 0:
            return "allowed"
        code = r.stderr.split()[1] if r.stderr.startswith("ERROR ") else "?"
        return "blocked" if code in ("1205", "3572") else f"error {code}"

    def held_scan(db, isolation, scenario):
        proc = subprocess.Popen([str(binary), str(server.sock), db, isolation, "hold", str(SMALL),
                                 *KEYSETS[scenario]],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        status = None
        for line in proc.stdout:
            if line.startswith("HOLD "):
                status = line.split()[1]
                break
        return proc, status

    try:
        server.start()
        for variant, keys in (("no_keys_20k", False), ("keys_20k", True)):
            db = f"pb59i_{variant}"
            provision(server, db, indexes=keys)
            if server.sql("", db, stdin=";\n".join(BULK_SQL) + ";") is None:
                die("bulk rows")
            for isolation in ("REPEATABLE READ", "READ COMMITTED"):
                iso = "rr" if isolation.startswith("REPEATABLE") else "rc"
                for scenario, name, statement, relevant in AFTER:
                    proc, status = held_scan(db, isolation, scenario)
                    outcome = writer(db, statement) if status == "ok" else f"scan {status}"
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                    proc.communicate(timeout=60)
                    rows.append({"variant": variant, "isolation": iso, "phase": "after_scan", "scenario": scenario,
                                 "change": name, "relevant": relevant, "outcome": outcome})
                for scenario, name, statement, relevant in BEFORE:
                    holder = Holder(server, db, statement)
                    r = subprocess.run([str(binary), str(server.sock), db, isolation, "same", str(SMALL),
                                        *KEYSETS[scenario]], capture_output=True, text=True, timeout=60)
                    holder.release()
                    out = json.loads(r.stdout) if r.stdout.strip() else {}
                    outcome = "refused" if out.get("result", "x") is None else "scanned"
                    rows.append({"variant": variant, "isolation": iso, "phase": "before_scan", "scenario": scenario,
                                 "change": name, "relevant": relevant, "outcome": outcome, "held": holder.held})
    finally:
        server.stop()
    for row in rows:
        # Requirement: under REPEATABLE READ every proof-relevant change is blocked or refused, both with and without
        # the keys. With the keys, an unrelated payload change is not blocked (no realm-wide footprint).
        if row["isolation"] == "rr" and (row["relevant"] or row["variant"] == "keys_20k") and row["scenario"] == "miss":
            want = ("blocked" if row["phase"] == "after_scan" else "refused") if row["relevant"] else \
                ("allowed" if row["phase"] == "after_scan" else "scanned")
            checks.append({"case": f"{row['variant']}_rr/{row['phase']}", "check": row["change"],
                           "ok": row["outcome"] == want,
                           "detail": f"{row['outcome']} (want {want})"})
    failed = [c for c in checks if not c["ok"]]
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only D5 invariants on a disposable MySQL; non-cooperating writer", "rows": rows,
              "checks": checks, "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for row in rows:
        print(f"{row['variant']:12} {row['isolation']} {row['phase']:11} {row['scenario']:4} {row['change']:46} "
              f"{'R' if row['relevant'] else '-'} {row['outcome']}")
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(rows)} observations, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
