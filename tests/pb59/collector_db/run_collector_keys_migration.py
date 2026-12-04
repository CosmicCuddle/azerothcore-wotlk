#!/usr/bin/env python3
"""TEST-ONLY disposable acceptance of the review-only collector key migration (sql/*.sql.in; CS01 #80 7423123607 D4).

On a new socket-only MySQL with the exact base character tables, the stable recovery_item migration and 20,000
synthetic rows per table, it applies the exact draft and rollback and records:
- each statement's result and time;
- the index sizes and the keys present (information_schema.STATISTICS);
- CHECKSUM TABLE before and after (the data must be unchanged);
- a rerun of the apply and of the rollback;
- the reapply;
- the metadata-lock (MDL) behaviour when a transaction is left open on a table during the ALTER.

Same isolation and approval rules as run_collector_db_acceptance.py.
"""
import argparse
import json
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_collector_db_acceptance import (EXPECTED_VERSION, KEYS_ROLLBACK, KEYS_SQL, MYSQLD, Holder, Server,  # noqa
                                         die, provision, statements)
from run_collector_index_matrix import BULK_SQL  # noqa: E402

TABLES = ["recovery_item", "item_loot_storage", "character_aura", "character_inventory"]


def mysql(server, db, sql, timeout=None):
    cmd = ["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root", "--batch", "--skip-column-names", db]
    start = time.monotonic()
    r = subprocess.run(cmd, input=sql, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout.strip(), r.stderr.strip(), int((time.monotonic() - start) * 1000)


def error_code(stderr):
    return int(stderr.split()[1]) if stderr.startswith("ERROR ") else 0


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
    server = Server(root, user)
    checks, observations = [], {}

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)})

    def keys(db):
        _, out, _, _ = mysql(server, db, "SELECT TABLE_NAME, INDEX_NAME, GROUP_CONCAT(COLUMN_NAME ORDER BY "
                             "SEQ_IN_INDEX) FROM information_schema.STATISTICS WHERE TABLE_SCHEMA = DATABASE() AND "
                             "INDEX_NAME LIKE 'idx\\_pb59\\_%' GROUP BY TABLE_NAME, INDEX_NAME ORDER BY 1, 2;")
        return out.splitlines()

    def checksums(db):
        _, out, _, _ = mysql(server, db, "CHECKSUM TABLE " + ", ".join(TABLES) + ";")
        return out

    def sizes(db):
        mysql(server, db, "ANALYZE TABLE " + ", ".join(TABLES) + ";")
        _, out, _, _ = mysql(server, db, "SELECT TABLE_NAME, INDEX_LENGTH FROM information_schema.TABLES WHERE "
                             "TABLE_SCHEMA = DATABASE() AND TABLE_NAME IN ('" + "', '".join(TABLES) + "') ORDER BY 1;")
        return dict(line.split("\t") for line in out.splitlines())

    def run_file(db, path):
        results = []
        for statement in statements(path):
            code, _, err, ms = mysql(server, db, statement + ";")
            results.append({"statement": statement.split(" ADD ")[0].split(" DROP ")[0], "error": error_code(err),
                            "ms": ms})
        return results

    expected = ["character_aura\tidx_pb59_item_guid\titemGuid", "character_inventory\tidx_pb59_bag_guid\tbag,guid",
                "item_loot_storage\tidx_pb59_container_guid\tcontainerGUID",
                "recovery_item\tidx_pb59_item_guid\tItemGuid"]
    try:
        server.start()
        db = "pb59m"
        provision(server, db)
        if server.sql("", db, stdin=";\n".join(BULK_SQL) + ";") is None:
            die("bulk rows")
        before_sum, before_size = checksums(db), sizes(db)
        check("baseline", "no_pb59_keys_before", keys(db) == [], keys(db))

        applied = run_file(db, KEYS_SQL)
        observations["apply"] = applied
        check("apply", "every_statement_succeeds_inplace_lock_none", all(r["error"] == 0 for r in applied), applied)
        check("apply", "exact_keys_present", keys(db) == expected, keys(db))
        check("apply", "data_unchanged", checksums(db) == before_sum)
        after_size = sizes(db)
        observations["index_length_bytes"] = {"before": before_size, "after": after_size}

        again = run_file(db, KEYS_SQL)
        check("apply_rerun", "rejected_duplicate_key_name_1061", all(r["error"] == 1061 for r in again), again)
        check("apply_rerun", "keys_unchanged", keys(db) == expected)

        rolled = run_file(db, KEYS_ROLLBACK)
        observations["rollback"] = rolled
        check("rollback", "every_statement_succeeds", all(r["error"] == 0 for r in rolled), rolled)
        check("rollback", "keys_gone", keys(db) == [], keys(db))
        check("rollback", "data_unchanged", checksums(db) == before_sum)
        rerolled = run_file(db, KEYS_ROLLBACK)
        check("rollback_rerun", "rejected_cannot_drop_1091", all(r["error"] == 1091 for r in rerolled), rerolled)

        reapplied = run_file(db, KEYS_SQL)
        check("reapply", "succeeds_after_rollback", all(r["error"] == 0 for r in reapplied) and keys(db) == expected)
        rolled_again = run_file(db, KEYS_ROLLBACK)
        check("reapply", "rolled_back_again", all(r["error"] == 0 for r in rolled_again) and keys(db) == [])

        # Metadata lock: an idle transaction that has read recovery_item holds its MDL. The ALTER then waits for the
        # MDL upgrade, and a new reader queues behind the pending ALTER.
        holder = Holder(server, db, "SELECT COUNT(*) FROM recovery_item")
        alter_result = {}

        def run_alter():
            alter_result["r"] = mysql(server, db, "SET SESSION lock_wait_timeout = 4; " + statements(KEYS_SQL)[0]
                                      + ";")
        thread = threading.Thread(target=run_alter)
        thread.start()
        time.sleep(1.0)
        reader = mysql(server, db, "SET SESSION lock_wait_timeout = 1; SELECT COUNT(*) FROM recovery_item;")
        thread.join()
        holder.release()
        alter_code = error_code(alter_result["r"][2])
        check("mdl_with_open_transaction", "alter_times_out_waiting_for_metadata_lock", alter_code == 1205,
              alter_result["r"][2][:120])
        check("mdl_with_open_transaction", "new_reader_blocked_behind_pending_alter", error_code(reader[2]) == 1205,
              reader[2][:120])
        check("mdl_with_open_transaction", "no_key_added", keys(db) == [], keys(db))
        after = run_file(db, KEYS_SQL)
        check("mdl_with_open_transaction", "alter_succeeds_once_transaction_ends",
              all(r["error"] == 0 for r in after) and keys(db) == expected)
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only disposable migration acceptance of a review-only draft; not applied anywhere else",
              "sql": {"apply": statements(KEYS_SQL), "rollback": statements(KEYS_ROLLBACK)},
              "observations": observations, "checks": checks, "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail'][:200]}")
    print(json.dumps(observations, indent=1)[:1500])
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
