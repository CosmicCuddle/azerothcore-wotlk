#!/usr/bin/env python3
"""TEST-ONLY query-plan and lock-footprint comparison for Core #182's collector, with and without the secondary keys
Codex proposed in #80 7421926846. This is a disposable proposal only: it adds no release migration.

The proposed keys are recovery_item(ItemGuid), item_loot_storage(containerGUID), character_aura(itemGuid) and
character_inventory(bag, guid).

For each of the following, the runner records the collector result, the elapsed time and the InnoDB record locks per
table and lock mode (from performance_schema.data_locks, while the operator transaction is open):
- index set {none, proposed};
- isolation {REPEATABLE READ, READ COMMITTED};
- key set {1 miss, 1 hit, 65 keys over two pages};
- held lock {none, unrelated row in each scanned table, relevant row}.

It also records which key MySQL chooses for the exact reference statement text (print_reference_sql.cpp) through
EXPLAIN on a prepared statement. Same isolation and approval rules as run_collector_db_acceptance.py.
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_collector_db_acceptance import (EXPECTED_VERSION, MYSQLD, SMALL, UNRELATED, Holder, Server,  # noqa: E402
                                         build, die, provision)

KEYSETS = {"one_miss": [7002], "one_hit": [7003], "keys_65": list(range(8000, 8064))}
UNRELATED_LOCKS = {
    "recovery_item": f"SELECT * FROM recovery_item WHERE Guid = {UNRELATED} AND ItemGuid = 50003 FOR UPDATE",
    "item_loot_storage": "SELECT * FROM item_loot_storage WHERE containerGUID = 40007 FOR UPDATE",
    "character_aura": f"SELECT * FROM character_aura WHERE guid = {UNRELATED} AND spell = 5 FOR UPDATE",
    "character_inventory": "SELECT * FROM character_inventory WHERE item = 20005 FOR UPDATE",
}
RELEVANT_LOCKS = {
    # A locking read through another index, a delete and an unindexed-column update of the same row.
    "relevant_recovery_item_lock": f"SELECT * FROM recovery_item WHERE Guid = {SMALL} AND ItemGuid = 7003 FOR UPDATE",
    "relevant_recovery_item_delete": f"DELETE FROM recovery_item WHERE Guid = {SMALL} AND ItemGuid = 7003",
    "relevant_recovery_item_update": f"UPDATE recovery_item SET Count = 2 WHERE Guid = {SMALL} AND ItemGuid = 7003",
}
BULK = 20000
BULK_SQL = [
    "SET SESSION cte_max_recursion_depth = 100000",
    f"INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL "
    f"SELECT i + 1 FROM n WHERE i < {BULK}) SELECT 9500 + i % 500, 2589, 200000 + i, 1 FROM n",
    "INSERT INTO item_loot_storage (containerGUID, itemid, count, randomPropertyId, randomSuffix, follow_loot_rules, "
    "freeforall, is_blocked, is_counted, is_underthreshold, needs_quest) WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL "
    f"SELECT i + 1 FROM n WHERE i < {BULK}) SELECT 300000 + i, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0 FROM n",
    "INSERT INTO character_aura (guid, casterGuid, itemGuid, spell, effectMask, recalculateMask, stackCount, amount0, "
    "amount1, amount2, base_amount0, base_amount1, base_amount2, maxDuration, remainTime, remainCharges) "
    f"WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < {BULK}) SELECT 9500 + i % 500, "
    "9500 + i % 500, (0x4000 << 48) | (400000 + i), 1000 + i, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 FROM n",
    "INSERT INTO character_inventory (guid, bag, slot, item) WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL "
    f"SELECT i + 1 FROM n WHERE i < {BULK}) SELECT 10000 + i DIV 100, 0, i % 100, 600000 + i FROM n",
    "ANALYZE TABLE recovery_item, item_loot_storage, character_aura, character_inventory",
]


def explain(server, db, printer, count):
    plans = {}
    for line in subprocess.run([str(printer), str(count)], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        table, sql = line.split("\t", 1)
        if table in plans:
            table += "_aux"
        params = [str(7003 + i) for i in range(sql.count("?"))]
        script = ("PREPARE s FROM '" + ("EXPLAIN " + sql).replace("'", "''") + "';\n"
                  + "".join(f"SET @p{i} = {v};\n" for i, v in enumerate(params))
                  + "EXECUTE s USING " + ", ".join(f"@p{i}" for i in range(len(params))) + ";\n")
        out = subprocess.run(["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root", "--batch", db],
                             input=script, capture_output=True, text=True)
        rows = [r.split("\t") for r in out.stdout.splitlines()]
        if len(rows) >= 2:
            head, values = rows[0], rows[1]
            plans[table] = {k: values[head.index(k)] for k in ("type", "key", "rows") if k in head}
        else:
            plans[table] = {"error": out.stderr.strip()[:200]}
    return plans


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
    case_binary = build(root / "build")
    printer = build(root / "build", "print_reference_sql.cpp")
    server = Server(root, user)
    matrix, plans = [], {}

    def run(db, keys, isolation):
        r = subprocess.run([str(case_binary), str(server.sock), db, isolation, "same", str(SMALL), *map(str, keys)],
                           capture_output=True, text=True, timeout=120)
        return json.loads(r.stdout) if r.stdout.strip() else {"exit": r.returncode}

    try:
        server.start()
        for variant, indexes, bulk in (("no_index", False, False), ("proposed_index", True, False),
                                       ("no_index_20k", False, True), ("proposed_index_20k", True, True)):
            db = f"pb59x_{variant}"
            provision(server, db, indexes=indexes)
            if bulk and server.sql("", db, stdin=";\n".join(BULK_SQL) + ";") is None:
                die(f"bulk rows for {db}")
            plans[variant] = {"keys_1": explain(server, db, printer, 1), "keys_64": explain(server, db, printer, 64)}
            for isolation in ("REPEATABLE READ", "READ COMMITTED"):
                for keyset, keys in KEYSETS.items():
                    locks = [("none", None)] + list(UNRELATED_LOCKS.items())
                    if keyset == "one_hit":
                        locks += list(RELEVANT_LOCKS.items())
                    for held, statement in locks:
                        holder = Holder(server, db, statement) if statement else None
                        out = run(db, keys, isolation)
                        if holder:
                            holder.release()
                        matrix.append({"variant": variant, "isolation": isolation, "keyset": keyset,
                                       "held": held, "held_ok": holder.held if holder else True,
                                       "refused": out.get("result", "x") is None, "ms": out.get("ms"),
                                       "locks": out.get("locks"), "lock_modes": out.get("lock_modes"),
                                       "references": out.get("references")})
    finally:
        server.stop()
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only disposable index proposal; no release migration", "plans": plans,
              "matrix": matrix}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for variant in plans:
        print(variant, json.dumps({k: {t: (v.get("key"), v.get("type")) for t, v in tbl.items()}
                                   for k, tbl in plans[variant].items()}))
    print(f"{len(matrix)} runs; report {root / 'report.json'}")


if __name__ == "__main__":
    main()
