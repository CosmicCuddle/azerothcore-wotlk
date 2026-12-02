#!/usr/bin/env python3
"""TEST-ONLY character inventory transaction acceptance on a disposable, socket-only MySQL instance.

Applies the exact base `character_inventory`, `item_instance` and `character_gifts` schemas of this checkout and runs
the exact Core prepared-statement texts from CharacterDatabase.cpp (as server-side prepared statements through SQL
PREPARE/EXECUTE) in the order Player::_SaveInventory emits them, for one AutoGear-shaped save: an over-cap original
moves from its equipment slot to the backpack and a new grant is equipped in its place. Readback uses the exact
PB59ReadbackQueryPlan SQL, printed by print_readback_plan.cpp. Startup GUID allocation uses the exact
ObjectMgr::SetHighestGuids query text.

Harness-only parts: the parameter values (synthetic rows), SQL-level PREPARE instead of the C API binary protocol, the
mysql client as the connection, and the scenario orchestration. Each case runs in its own new database. Same
isolation and approval rules as tests/pb59/custody_db/run_custody_db_acceptance.py, whose Server class it reuses.
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parents[2]
sys.path.insert(0, str(SOURCE / "tests/pb59/custody_db"))
from run_custody_db_acceptance import EXPECTED_VERSION, MYSQLD, Server, die, git_blob  # noqa: E402

CHARACTER_DB = "src/server/database/Database/Implementation/CharacterDatabase.cpp"
OBJECT_MGR = "src/server/game/Globals/ObjectMgr.cpp"
PLAYER_STORAGE = "src/server/game/Entities/Player/PlayerStorage.cpp"
ITEM = "src/server/game/Entities/Item/Item.cpp"
PLAN = "src/server/game/Entities/Player/PB59ReadbackQueryPlan.h"
SCHEMAS = ["data/sql/base/db_characters/character_inventory.sql", "data/sql/base/db_characters/item_instance.sql",
           "data/sql/base/db_characters/character_gifts.sql"]
INPUTS = [CHARACTER_DB, OBJECT_MGR, PLAYER_STORAGE, ITEM, PLAN, *SCHEMAS,
          "tests/pb59/inventory_db/print_readback_plan.cpp", "tests/pb59/inventory_db/run_inventory_db_acceptance.py"]
NAMES = ["CHAR_REP_INVENTORY_ITEM", "CHAR_REP_ITEM_INSTANCE", "CHAR_UPD_ITEM_INSTANCE", "CHAR_DEL_ITEM_INSTANCE",
         "CHAR_DEL_CHAR_INVENTORY_BY_ITEM"]

BOT, OTHER = 9001, 9002
ENCHANTS = " ".join(["0"] * 36) + " "
CHARGES = "0 0 0 0 0 "


def statements():
    text = (SOURCE / CHARACTER_DB).read_text()
    found = {}
    for name, sql in re.findall(r'PrepareStatement\((CHAR_[A-Z0-9_]+), "((?:[^"\\]|\\.)*)"', text):
        if name in NAMES:
            if name in found:
                die(f"{name} prepared twice")
            found[name] = sql
    if set(found) != set(NAMES):
        die(f"missing statements {sorted(set(NAMES) - set(found))}")
    # The save order and statement choice this run models, pinned to the source it was read from.
    storage = (SOURCE / PLAYER_STORAGE).read_text()
    item = (SOURCE / ITEM).read_text()
    for anchor, where in [("case ITEM_NEW:\n            case ITEM_CHANGED:\n                stmt = CharacterDatabase."
                           "GetPreparedStatement(CHAR_REP_INVENTORY_ITEM);", storage),
                          ("item->SaveToDB(trans);                                   // item have unchanged", storage),
                          ("state == ITEM_NEW ? CHAR_REP_ITEM_INSTANCE : CHAR_UPD_ITEM_INSTANCE", item)]:
        if anchor not in where:
            die(f"save-order anchor not found: {anchor[:60]}")
    mgr = (SOURCE / OBJECT_MGR).read_text()
    for anchor in ['CharacterDatabase.Query("SELECT MAX(guid) FROM {}", table);',
                   'setNextGuid(GetGuidSequenceGenerator<HighGuid::Item>(), HighGuid::Item, "item_instance");',
                   'CharacterDatabase.Execute("DELETE FROM character_inventory WHERE item >= \'{}\'"']:
        if anchor not in mgr:
            die(f"ObjectMgr anchor not found: {anchor[:60]}")
    found["STARTUP_MAX_ITEM"] = "SELECT MAX(guid) FROM item_instance"
    found["STARTUP_INVENTORY_CLEANUP"] = "DELETE FROM character_inventory WHERE item >= '{}'"
    return found


class Conn:
    """One mysql client connection driven statement by statement; stops at the first error (batch mode)."""

    def __init__(self, server, db):
        # --skip-reconnect: a lost connection must never be reopened inside a transaction.
        self.proc = subprocess.Popen(["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root", "--batch",
                                      "--skip-reconnect", "--unbuffered", "--skip-column-names", db],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.mark = 0
        self.thread = self.query("SELECT CONNECTION_ID()")[0]

    def query(self, sql):
        self.mark += 1
        try:
            self.proc.stdin.write(f"{sql};\nSELECT 'MARK{self.mark}';\n")
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError):
            return None
        out = []
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            if line == f"MARK{self.mark}":
                return out
            out.append(line)
        return None

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        err = self.proc.stderr.read()
        self.proc.wait(timeout=30)
        return err


def literal(value):
    return str(value) if isinstance(value, int) else "'" + value.replace("\\", "\\\\").replace("'", "''") + "'"


def prepared(stmts, name, params):
    sets = "; ".join(f"SET @p{i} = {literal(v)}" for i, v in enumerate(params))
    using = ", ".join(f"@p{i}" for i in range(len(params)))
    return f"PREPARE s FROM {literal(stmts[name])}; {sets}; EXECUTE s USING {using}; DEALLOCATE PREPARE s"


def instance_params(guid, entry, owner, count=1):
    return [entry, owner, 0, 0, count, 0, CHARGES, 1, ENCHANTS, 0, 100, 0, "", guid]


def save_item(stmts, guid, entry, state, bag, slot, owner=BOT, count=1):
    """The statements _SaveInventory + Item::SaveToDB append for one NEW or CHANGED item."""
    rep = "CHAR_REP_ITEM_INSTANCE" if state == "NEW" else "CHAR_UPD_ITEM_INSTANCE"
    return [prepared(stmts, "CHAR_REP_INVENTORY_ITEM", [owner, bag, slot, guid]),
            prepared(stmts, rep, instance_params(guid, entry, owner, count))]


# Saved state before the command: the bot wears over-cap 501 (19019) in main hand (slot 15) and has a hearthstone 502
# in backpack slot 23. Another character owns 776, the highest item GUID in use.
INITIAL = [(501, 19019, 0, 15, BOT), (502, 6948, 0, 23, BOT), (776, 2589, 0, 23, OTHER)]
# The command in memory: 501 moves to backpack slot 24 (CHANGED), new grant 777 (2489) is equipped in slot 15 (NEW).
ORIGINAL = (501, 19019, "CHANGED", 0, 24)
GRANT = (777, 2489, "NEW", 0, 15)
EXPECTED_LINKS = ["9001\t0\t15\t777", "9001\t0\t23\t502", "9001\t0\t24\t501", "9002\t0\t23\t776"]
INITIAL_LINKS = ["9001\t0\t15\t501", "9001\t0\t23\t502", "9002\t0\t23\t776"]


class Run:
    def __init__(self, server, stmts, plan_binary, report):
        self.server, self.stmts, self.plan, self.report = server, stmts, plan_binary, report
        self.case = None

    def check(self, name, ok, detail=""):
        self.report.append({"case": self.case, "check": name, "ok": bool(ok), "detail": str(detail)})

    def provision(self, case):
        self.case = case
        db = f"pb59i_{case}"
        admin = Conn(self.server, "mysql")
        admin.query(f"CREATE DATABASE `{db}`")
        admin.close()
        for schema in SCHEMAS:
            with open(SOURCE / schema, "rb") as handle:
                r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.server.sock}", "--user=root", db],
                                   stdin=handle, capture_output=True)
            if r.returncode:
                die(f"schema {schema}: {r.stderr.decode()[:300]}")
        c = Conn(self.server, db)
        for guid, entry, bag, slot, owner in INITIAL:
            for sql in save_item(self.stmts, guid, entry, "NEW", bag, slot, owner):
                if c.query(sql) is None:
                    die("provision failed")
        c.close()
        return db

    def links(self, db):
        c = Conn(self.server, db)
        rows = c.query("SELECT guid, bag, slot, item FROM character_inventory ORDER BY guid, bag, slot")
        c.close()
        return rows

    def instances(self, db):
        c = Conn(self.server, db)
        rows = c.query("SELECT guid, itemEntry, owner_guid FROM item_instance ORDER BY guid")
        c.close()
        return rows

    def readback(self, db, items):
        plan = subprocess.run([str(self.plan), *map(str, items)], capture_output=True, text=True, check=True)
        links, instances, _ = plan.stdout.splitlines()
        c = Conn(self.server, db)
        got = (sorted(c.query(links)), sorted(c.query(instances)))
        c.close()
        return got

    def transaction(self, db, items, before_commit=None, after_statement=None):
        """Runs one _SaveInventory transaction for the queued items in order. Returns (committed, conn)."""
        c = Conn(self.server, db)
        c.query("START TRANSACTION")
        n = 0
        for guid, entry, state, bag, slot in items:
            for sql in save_item(self.stmts, guid, entry, state, bag, slot):
                if c.query(sql) is None:
                    return False, c
                n += 1
                if after_statement and after_statement(n, c) is False:
                    return False, c
        if before_commit and before_commit(c) is False:
            return False, c
        return c.query("COMMIT") is not None, c


def case_complete(run, name, order):
    db = run.provision(name)
    committed, c = run.transaction(db, order)
    c.close()
    run.check("committed", committed)
    run.check("inventory_exact", run.links(db) == EXPECTED_LINKS, run.links(db))
    run.check("instances_exact", run.instances(db) == ["501\t19019\t9001", "502\t6948\t9001", "776\t2589\t9002",
                                                       "777\t2489\t9001"], run.instances(db))
    links, instances = run.readback(db, [501, 777])
    run.check("core_readback_links", links == ["9001\t0\t15\t777", "9001\t0\t24\t501"], links)
    run.check("core_readback_instances", [r.split("\t")[:3] for r in instances] ==
              [["501", "19019", "9001"], ["777", "2489", "9001"]], instances)


def case_original_filtered(run):
    db = run.provision("original_filtered")
    committed, c = run.transaction(db, [GRANT])
    c.close()
    run.check("grant_only_transaction_committed", committed)
    links = run.links(db)
    run.check("original_501_inventory_row_deleted_by_replace", "9001\t0\t15\t501" not in links and
              all(not r.endswith("\t501") for r in links), links)
    run.check("original_501_instance_orphaned", "501\t19019\t9001" in run.instances(db), run.instances(db))
    rb_links, _ = run.readback(db, [777])
    run.check("readback_of_submitted_members_only_looks_correct", rb_links == ["9001\t0\t15\t777"], rb_links)
    rb_links, _ = run.readback(db, [501, 777])
    run.check("readback_including_displaced_original_detects_loss", rb_links == ["9001\t0\t15\t777"], rb_links)


def case_grant_filtered(run):
    db = run.provision("grant_filtered")
    committed, c = run.transaction(db, [ORIGINAL])
    c.close()
    run.check("original_only_transaction_committed", committed)
    run.check("original_kept_in_backpack_slot_15_empty", run.links(db) == ["9001\t0\t23\t502", "9001\t0\t24\t501",
                                                                          "9002\t0\t23\t776"], run.links(db))
    run.check("grant_777_never_persisted", all(not r.startswith("777\t") for r in run.instances(db)))


def case_kill(run):
    db = run.provision("connection_killed")
    killer = Conn(run.server, db)

    def kill_after_first(n, c):
        if n == 1:
            killer.query(f"KILL CONNECTION {c.thread}")
            return None
        return None
    committed, c = run.transaction(db, [GRANT, ORIGINAL], after_statement=kill_after_first)
    c.close()
    killer.close()
    run.check("transaction_not_committed", not committed)
    run.check("initial_state_restored", run.links(db) == INITIAL_LINKS, run.links(db))
    run.check("no_grant_instance", all(not r.startswith("777\t") for r in run.instances(db)))


def case_crash(run, name, before):
    db = run.provision(name)
    crashed = {"done": False}

    def crash_now(c):
        run.server.crash()
        crashed["done"] = True
        return False if before else None

    if before:
        committed, c = run.transaction(db, [GRANT, ORIGINAL], before_commit=crash_now)
    else:
        committed, c = run.transaction(db, [GRANT, ORIGINAL])
        run.server.crash()
        crashed["done"] = True
    c.close()
    run.check("mysqld_sigkilled", crashed["done"])
    run.server.start()
    if before:
        run.check("not_committed", not committed)
        run.check("initial_state_after_restart", run.links(db) == INITIAL_LINKS, run.links(db))
    else:
        run.check("committed_before_crash", committed)
        run.check("committed_state_after_restart", run.links(db) == EXPECTED_LINKS, run.links(db))


def case_guid_reuse(run):
    db = run.provision("guid_reuse")
    # The grant 777 existed only in memory when the server stopped; restart allocates from MAX(guid) + 1.
    run.server.crash()
    run.server.start()
    c = Conn(run.server, db)
    highest = int(c.query(run.stmts["STARTUP_MAX_ITEM"])[0])
    c.close()
    run.check("startup_next_item_guid_is_777", highest + 1 == 777, highest + 1)
    # A different item for another character now takes 777 (a mail, loot or vendor item would do the same).
    c = Conn(run.server, db)
    c.query("START TRANSACTION")
    for sql in save_item(run.stmts, 777, 6948, "NEW", 0, 24, OTHER):
        c.query(sql)
    c.query("COMMIT")
    c.close()
    links, instances = run.readback(db, [777])
    run.check("guid_777_now_present_for_another_owner", [r.split("\t")[:3] for r in instances] ==
              [["777", "6948", "9002"]], instances)
    run.check("guid_presence_alone_cannot_prove_the_grant", len(instances) == 1)


def case_stack_merge(run):
    db = run.provision("stack_merge_grant")
    # The bot carries a bag 504 in bag slot 19 holding an original stack 503 of 5 (entry 2589). A stackable grant of
    # 3 merges into 503 (StoreNewItem returns the existing stack): the only save is 503 CHANGED, inside the bag.
    c = Conn(run.server, db)
    for sql in (save_item(run.stmts, 504, 4500, "NEW", 0, 19) +
                save_item(run.stmts, 503, 2589, "NEW", 504, 0, count=5)):
        c.query(sql)
    before = c.query(run.stmts["STARTUP_MAX_ITEM"])[0]
    c.query("START TRANSACTION")
    for sql in save_item(run.stmts, 503, 2589, "CHANGED", 504, 0, count=8):
        c.query(sql)
    committed = c.query("COMMIT") is not None
    after = c.query(run.stmts["STARTUP_MAX_ITEM"])[0]
    c.close()
    run.check("merge_committed", committed)
    run.check("no_new_item_row_for_merged_grant", before == after == "776", f"{before}->{after}")
    links, instances = run.readback(db, [503])
    run.check("bag_link_unchanged", links == ["9001\t504\t0\t503"], links)
    run.check("original_stack_count_is_only_evidence", [r.split("\t")[5] for r in instances] == ["8"], instances)


def case_commit_order(run):
    db = run.provision("commit_order_inverted")
    # T1 (the recovery save) and T2 (a later save that moves 501 to 26 and the hearthstone 502 to 24) are submitted
    # in that order, but with more than one CharacterDatabase async worker they can commit in the opposite order.
    t1 = [GRANT, ORIGINAL]
    t2 = [(501, 19019, "CHANGED", 0, 26), (502, 6948, "CHANGED", 0, 24)]
    a = Conn(run.server, db)
    b = Conn(run.server, db)
    b.query("START TRANSACTION")
    for guid, entry, state, bag, slot in t2:
        for sql in save_item(run.stmts, guid, entry, state, bag, slot):
            b.query(sql)
    b.query("COMMIT")
    a.query("START TRANSACTION")
    for guid, entry, state, bag, slot in t1:
        for sql in save_item(run.stmts, guid, entry, state, bag, slot):
            a.query(sql)
    a.query("COMMIT")
    a.close()
    b.close()
    links = run.links(db)
    run.check("hearthstone_502_row_deleted_when_older_save_commits_last",
              all(not r.endswith("\t502") for r in links), links)
    run.check("original_501_left_at_stale_slot_24", "9001\t0\t24\t501" in links, links)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--daemon-user", default=None)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--keep", action="store_true")
    args = p.parse_args()
    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    version = subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True, text=True).stdout
    if EXPECTED_VERSION not in version:
        die(f"mysqld is not {EXPECTED_VERSION}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = args.daemon_user or subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --daemon-user or --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists; every run needs a new root")
    if len(str(root / "run" / "mysqld.sock").encode()) > 107:
        die("socket path exceeds sun_path; use a shorter --root")
    stmts = statements()
    root.mkdir(mode=0o700)
    build = root / "build"
    build.mkdir(mode=0o700)
    plan = build / "print_readback_plan"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I",
                    str(SOURCE / "src/server/game/Entities/Player"),
                    str(HERE / "print_readback_plan.cpp"), "-o", str(plan)], check=True)
    server = Server(root, user)
    server.initialize()
    checks = []
    run = Run(server, stmts, plan, checks)
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only character inventory transactions with exact Core statement texts; synthetic rows",
              "sources": {i: git_blob(SOURCE / i) for i in INPUTS},
              "statements": {k: v for k, v in stmts.items()},
              "started": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    try:
        server.start()
        case_complete(run, "complete_grant_first", [GRANT, ORIGINAL])
        case_complete(run, "complete_original_first", [ORIGINAL, GRANT])
        case_original_filtered(run)
        case_grant_filtered(run)
        case_kill(run)
        case_crash(run, "crash_before_commit", True)
        case_crash(run, "crash_after_commit", False)
        case_guid_reuse(run)
        case_commit_order(run)
        case_stack_merge(run)
    finally:
        server.stop()
    report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    report["checks"] = checks
    failed = [c for c in checks if not c["ok"]]
    report["total_checks"], report["failed_checks"] = len(checks), len(failed)
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    if not args.keep:
        shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len({c['case'] for c in checks})} cases, {len(checks)} checks, {len(failed)} failed; "
          f"report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
