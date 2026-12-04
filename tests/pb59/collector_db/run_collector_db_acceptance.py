#!/usr/bin/env python3
"""TEST-ONLY: Core #182's locked whole-inventory collector against a real, disposable, socket-only MySQL server.

Builds collector_db_case.cpp with the exact PB59 collector and readback headers of this checkout and the real
libmysqlclient. CharacterDatabase.h and PreparedStatement.h are replaced by their exact extracted sections, as
tests/pb59/test_real_gate_snapshot.py does. Applies the exact base character schemas of this checkout, then the
stable Core c748fe78 recovery_item migration (2026_11_03_00.sql, read from git) that adds ItemGuid, and runs each
case on synthetic rows. Lock footprints come from performance_schema.data_locks while the operator transaction is
open.

The runner never reads an option file, never opens a TCP port and never touches an existing database. The report
sets release_acceptance false.
"""
import argparse
import hashlib
import json
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

EXPECTED_VERSION = "8.0.46-0ubuntu0.24.04.5"
STABLE_CORE = "c748fe789af005e0911134bfcc89e49ad9955d16"
MIGRATION = "data/sql/updates/db_characters/2026_11_03_00.sql"
MYSQLD = "/usr/sbin/mysqld"
SOURCE = Path(__file__).resolve().parents[3]
PLAYER = SOURCE / "src/server/game/Entities/Player"
DATABASE = SOURCE / "src/server/database/Database"
HEADERS = ["PB59ExpectedInventoryWrites.h", "PB59InventoryReadbackComparison.h", "PB59InventoryReadbackRequest.h",
           "PB59RetainedInventoryReadback.h", "PB59RecoveryEvidence.h", "PB59InventoryBatchPlan.h",
           "PB59InventorySlotFacts.h", "PB59CharacterSaveEvidence.h", "PB59BoundSnapshotReadback.h",
           "PB59SnapshotReadback.h", "PB59ReadbackTransactionControl.h", "PB59ExecuteDecodedReadback.h",
           "PB59ExecuteReadbackQueries.h", "PB59BufferedReadbackFetch.h", "PB59CompleteReadbackResult.h",
           "PB59ReadbackQueryPlan.h", "PB59ReadbackRowDecoder.h", "PB59ReadbackWireValues.h",
           "PB59DecodeCompleteReadback.h", "PB59WholeInventoryClearance.h", "PB59WholeInventoryCollector.h",
           "PB59MySqlWholeInventoryCollector.h"]
TABLES = ["character_inventory", "item_instance", "character_gifts", "mail_items", "auctionhouse", "guild_bank_item",
          "item_refund_instance", "item_soulbound_trade_data", "item_loot_storage", "character_aura",
          "recovery_item"]
ENCHANTS = " ".join(["0"] * 36) + " "
OWNER, FOREIGN, UNRELATED, BIG, SMALL = 9001, 9002, 9100, 9200, 9003
KEYS_SQL = Path(__file__).resolve().parent / "sql" / "pb59_collector_reference_keys.sql.in"
KEYS_ROLLBACK = Path(__file__).resolve().parent / "sql" / "pb59_collector_reference_keys_rollback.sql.in"


def statements(path):
    """The exact statements of a review-only .sql.in draft, without comments."""
    text = "\n".join(line for line in path.read_text().splitlines() if not line.startswith("--"))
    return [part.strip() for part in text.split(";") if part.strip()]


INDEXES = statements(KEYS_SQL)


def die(message):
    sys.exit(f"refused: {message}")


def blob(data):
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def section(path, start, finish):
    text = path.read_text(encoding="utf-8")
    a = text.index(start)
    return text[a:text.index(finish, a + len(start)) + len(finish)]


def build(work, source="collector_db_case.cpp"):
    aliases = "\n".join(f"using {s}{w} = std::{s}{w}_t;" for s in ("int", "uint") for w in (8, 16, 32, 64))
    preamble = "#pragma once\n#include <cstdint>\n#include <cstddef>\n" + aliases + "\n"
    enum = section(DATABASE / "Implementation/CharacterDatabase.h", "enum CharacterDatabaseStatements", "\n};")
    (work / "CharacterDatabase.h").write_text(preamble + enum + "\n")
    binding = section(DATABASE / "PreparedStatement.h", "struct PreparedStatementData", "\n};")
    (work / "PreparedStatement.h").write_text(preamble + "#include <string>\n#include <variant>\n#include <vector>\n"
                                              + binding + "\n")
    for name in HEADERS:
        shutil.copyfile(PLAYER / name, work / name)
    shutil.copyfile(DATABASE / "DatabaseTransactionResult.h", work / "DatabaseTransactionResult.h")
    cflags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    binary = work / Path(source).stem
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O1", "-I", str(work),
                    "-I", str(DATABASE / "Implementation"), *cflags,
                    str(Path(__file__).with_name(source)), "-o", str(binary), *libs], check=True)
    return binary


class Server:
    def __init__(self, root, user):
        self.root, self.user = root, user
        self.data, self.sock = root / "data", root / "run" / "mysqld.sock"
        self.log, self.proc = root / "error.log", None

    def start(self):
        (self.root / "run").mkdir(mode=0o700)
        (self.root / "nofiles").mkdir(mode=0o700)
        subprocess.run([MYSQLD, "--no-defaults", "--initialize-insecure", f"--user={self.user}",
                        f"--datadir={self.data}", f"--log-error={self.log}"], check=True)
        self.data.chmod(0o700)
        self.proc = subprocess.Popen([MYSQLD, "--no-defaults", f"--user={self.user}", f"--datadir={self.data}",
                                      f"--socket={self.sock}", f"--pid-file={self.root / 'run/mysqld.pid'}",
                                      f"--log-error={self.log}", "--skip-networking", "--mysqlx=OFF",
                                      f"--secure-file-priv={self.root / 'nofiles'}"],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(600):
            if self.proc.poll() is not None:
                die(f"mysqld exited early; see {self.log}")
            if self.sock.exists() and self.sql("SELECT 1", "mysql") == "1":
                return
            time.sleep(0.1)
        die("mysqld did not come up")

    def sql(self, statement, db, stdin=None):
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.sock}", "--user=root", "--batch",
                            "--skip-column-names", db] + ([] if stdin is not None else ["-e", statement]),
                           input=stdin, capture_output=True, text=True)
        if r.returncode:
            return None
        return r.stdout.strip()

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait()


class Holder:
    """A second connection that holds a row lock until released."""

    def __init__(self, server, db, statement):
        self.proc = subprocess.Popen(["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root", "--batch",
                                      "--skip-reconnect", "--unbuffered", "--skip-column-names", db],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     text=True)
        self.proc.stdin.write(f"START TRANSACTION;\n{statement};\nSELECT 'HELD';\n")
        self.proc.stdin.flush()
        self.held = False
        for line in self.proc.stdout:
            if line.strip() == "HELD":
                self.held = True
                break

    def release(self):
        try:
            self.proc.stdin.write("ROLLBACK;\n")
            self.proc.stdin.close()
        except OSError:
            pass
        self.proc.wait(timeout=30)


def instance(guid, owner, entry=2589, count=1):
    return f"({guid}, {entry}, {owner}, 0, 0, {count}, 0, '0 0 0 0 0 ', 1, '{ENCHANTS}', 0, 100, 0, '')"


def provision(server, db, migrate=True, big=0, indexes=False):
    if server.sql(f"CREATE DATABASE {db}", "mysql") is None:
        die(f"create {db}")
    for table in TABLES:
        if server.sql("", db, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text()) is None:
            die(f"schema {table}")
    if migrate:
        migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                                   capture_output=True, text=True, check=True).stdout
        if server.sql("", db, stdin=migration) is None:
            die("stable recovery_item migration")
    links, instances = [], []
    # Owner: 70 items, with keys that sort differently as text (2, 10, 100) and as numbers.
    owner_items = [2, 10, 100] + list(range(1000, 1067))
    for slot, guid in enumerate(owner_items):
        links.append(f"({OWNER}, 0, {slot}, {guid})")
        instances.append(instance(guid, OWNER))
    # A foreign character's item, orphan instances, and a foreign character using owner item 1000 as a bag.
    links.append(f"({FOREIGN}, 0, 0, 5001)")
    instances.append(instance(5001, FOREIGN))
    links.append(f"({FOREIGN}, 1000, 0, 5002)")
    instances.append(instance(5002, FOREIGN))
    for guid in (6001, 6002, 6003, 6004):
        instances.append(instance(guid, OWNER))
    # A one-item owner (7001) for single-key cases; 7003 is an unlinked key with a hit in every reference table.
    links.append(f"({SMALL}, 0, 0, 7001)")
    instances.append(instance(7001, SMALL))
    instances.append(instance(7003, SMALL))
    links.append(f"({FOREIGN}, 7003, 0, 5003)")
    instances.append(instance(5003, FOREIGN))
    # An unrelated character with many rows in every scanned table.
    for slot in range(200):
        links.append(f"({UNRELATED}, 0, {slot}, {20000 + slot})")
        instances.append(instance(20000 + slot, UNRELATED))
    for n in range(big):
        links.append(f"({BIG}, {n // 200}, {n % 200}, {100000 + n})")
    sql = [f"INSERT INTO character_inventory (guid, bag, slot, item) VALUES {', '.join(links)};",
           "INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, "
           "charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES "
           f"{', '.join(instances)};",
           f"INSERT INTO character_gifts (guid, item_guid, entry, flags) VALUES ({OWNER}, 1001, 5043, 0);",
           f"INSERT INTO mail_items (mail_id, item_guid, receiver) VALUES (1, 6003, {OWNER}), "
           f"(2, 21000, {UNRELATED});",
           f"INSERT INTO character_aura (guid, casterGuid, itemGuid, spell, effectMask, recalculateMask, stackCount, "
           f"amount0, amount1, amount2, base_amount0, base_amount1, base_amount2, maxDuration, remainTime, "
           f"remainCharges) VALUES ({OWNER}, {OWNER}, {(0x4000 << 48) | 6004}, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0)"
           + "".join(f", ({UNRELATED}, {UNRELATED}, {(0x4000 << 48) | (30000 + n)}, {n + 2}, 1, 0, 1, 0, 0, 0, 0, "
                     f"0, 0, 0, 0, 0)" for n in range(50))
           + f", ({SMALL}, {SMALL}, {(0x4000 << 48) | 7003}, 99, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0);",
           "INSERT INTO item_loot_storage (containerGUID, itemid, count, randomPropertyId, randomSuffix, "
           "follow_loot_rules, freeforall, is_blocked, is_counted, is_underthreshold, needs_quest) VALUES "
           + ", ".join(f"({40000 + n}, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0)" for n in range(20))
           + ", (7003, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);"]
    if migrate:
        sql.append(f"INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) VALUES ({OWNER}, 2589, 6002, 1)"
                   + "".join(f", ({UNRELATED}, 2589, {50000 + n}, 1)" for n in range(50))
                   + f", ({SMALL}, 2589, 7003, 1);")
    if indexes:
        sql += [statement + ";" for statement in INDEXES]
    if server.sql("", db, stdin="\n".join(sql)) is None:
        die(f"rows for {db}: " + subprocess.run(["mysql", "--no-defaults", f"--socket={server.sock}", "--user=root",
                                                  db], input="\n".join(sql), capture_output=True,
                                                 text=True).stderr[:400])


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
    checks, observations = [], {}

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)})

    def run(db, owner, keys=(), isolation="REPEATABLE READ", mode="same"):
        r = subprocess.run([str(binary), str(server.sock), db, isolation, mode, str(owner), *map(str, keys)],
                           capture_output=True, text=True, timeout=120)
        return json.loads(r.stdout) if r.stdout.strip() else {"exit": r.returncode, "stderr": r.stderr[-300:]}

    try:
        server.start()
        provision(server, "pb59k")
        provision(server, "pb59k_nomig", migrate=False)
        provision(server, "pb59k_big", big=4097)

        out = run("pb59k", OWNER)
        items = [link[3] for link in out.get("links", [])]
        check("owner_scan_70", "all_70_links_over_two_pages", len(items) == 70, len(items))
        check("owner_scan_70", "numeric_order_2_10_100", items[:3] == [2, 10, 100], items[:4])
        check("owner_scan_70", "all_70_instances", len(out.get("instances", [])) == 70, len(out.get("instances", [])))
        check("owner_scan_70", "gift_row_read", out.get("gifts") == 1, out.get("gifts"))
        check("owner_scan_70", "bag_used_by_foreign_character_reported", 1000 in out.get("references", []),
              out.get("references"))
        observations["owner_scan_70_repeatable_read"] = {"ms": out.get("ms"), "locks": out.get("locks")}
        locks = out.get("locks", {})
        check("owner_scan_70", "repeatable_read_locks_every_recovery_item_row", locks.get("recovery_item", 0) >= 51,
              locks)
        check("owner_scan_70", "repeatable_read_locks_beyond_owner_inventory",
              locks.get("character_inventory", 0) > 272, locks)

        out = run("pb59k", OWNER, [5001, 6001, 6002, 6003, 6004, 7777])
        links = {link[3]: link[0] for link in out.get("links", [])}
        inst = {i[0]: i[1] for i in out.get("instances", [])}
        refs = out.get("references", [])
        check("requested_keys", "foreign_link_reaches_comparison", links.get(5001) == FOREIGN, links.get(5001))
        check("requested_keys", "orphan_instances_read", all(k in inst for k in (6001, 6002, 6003, 6004)), inst)
        check("requested_keys", "recovery_item_ItemGuid_reference", 6002 in refs, refs)
        check("requested_keys", "mail_reference", 6003 in refs, refs)
        check("requested_keys", "character_aura_reference_for_unlinked_key", 6004 in refs, refs)
        check("requested_keys", "absent_key_has_no_rows", 7777 not in links and 7777 not in inst)

        out = run("pb59k", OWNER, isolation="READ COMMITTED")
        check("owner_scan_read_committed", "same_70_links", len(out.get("links", [])) == 70)
        observations["owner_scan_70_read_committed"] = {"ms": out.get("ms"), "locks": out.get("locks")}
        check("owner_scan_read_committed", "unmatched_recovery_item_locks_released",
              out.get("locks", {}).get("recovery_item", 0) == 0, out.get("locks"))

        for case, statement in [
                ("nowait_owner_row", f"SELECT * FROM character_inventory WHERE item = 1000 FOR UPDATE"),
                ("nowait_unrelated_inventory_row", f"SELECT * FROM character_inventory WHERE item = 20005 FOR UPDATE"),
                ("nowait_unrelated_recovery_row", f"SELECT * FROM recovery_item WHERE Guid = {UNRELATED} "
                                                  "AND ItemGuid = 50003 FOR UPDATE"),
                ("nowait_unrelated_aura_row", f"SELECT * FROM character_aura WHERE guid = {UNRELATED} "
                                              "AND spell = 5 FOR UPDATE"),
                ("nowait_unrelated_aura_row_no_match", f"SELECT * FROM character_aura WHERE guid = {UNRELATED} "
                                                       "AND spell = 5 FOR UPDATE"),
                ("nowait_unrelated_loot_row", "SELECT * FROM item_loot_storage WHERE containerGUID = 40007 "
                                              "FOR UPDATE")]:
            for isolation in ("REPEATABLE READ", "READ COMMITTED"):
                holder = Holder(server, "pb59k", statement)
                keys = [6001] if case.endswith("no_match") else [6004] if "aura" in case or "loot" in case else []
                out = run("pb59k", OWNER, keys, isolation)
                holder.release()
                label = f"{case}/{isolation.replace(' ', '_').lower()}"
                observations[label] = {"held": holder.held, "result_null": out.get("result", "x") is None,
                                       "error": out.get("error"), "ms": out.get("ms")}
                check(label, "lock_held", holder.held)
                refused = out.get("result", "x") is None
                # Characterization of the exact statements on this server (see COLLECTOR_DB_ACCEPTANCE.md): a lock on
                # the owner's row, or on ANY row an unindexed reference scan must visit, refuses the scan.
                expect = case in ("nowait_owner_row", "nowait_unrelated_recovery_row", "nowait_unrelated_loot_row",
                                  "nowait_unrelated_aura_row_no_match")
                check(label, "refused" if expect else "not_refused", refused == expect, out.get("ms"))
                if refused:
                    check(label, "refused_without_waiting", out.get("ms", 9e9) < 2000, out.get("ms"))

        out = run("pb59k_nomig", OWNER)
        check("missing_ItemGuid_column", "refused", out.get("result", "x") is None, out.get("error"))
        out = run("pb59k", OWNER, mode="wrong")
        check("wrong_connection", "refused", out.get("result", "x") is None)
        out = run("pb59k_big", BIG)
        check("over_4096_owner_links", "refused", out.get("result", "x") is None, out.get("ms"))
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    sources = {f"src/server/game/Entities/Player/{h}": blob((PLAYER / h).read_bytes()) for h in HEADERS}
    sources.update({f"data/sql/base/db_characters/{t}.sql": blob((SOURCE / f"data/sql/base/db_characters/{t}.sql")
                                                                  .read_bytes()) for t in TABLES})
    sources[f"{STABLE_CORE[:8]}:{MIGRATION}"] = blob(subprocess.run(
        ["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"], capture_output=True, check=True).stdout)
    for name in ("collector_db_case.cpp", "run_collector_db_acceptance.py"):
        sources[f"tests/pb59/collector_db/{name}"] = blob(Path(__file__).with_name(name).read_bytes())
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only: Core #182 locked collector on a real disposable MySQL; synthetic rows",
              "sources": sources, "checks": checks, "observations": observations,
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(json.dumps(observations, indent=1))
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
