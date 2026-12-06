#!/usr/bin/env python3
"""TEST-ONLY W4 acceptance of Codex's Core #190 protected grant transaction on a disposable, socket-only MySQL.

Codex asked (#68 7423746917) for these database assertions, under the approved role and two schema pins:
- a GUID collision;
- a slot collision after the instance INSERT, and rollback of the first row;
- physical connection replacement;
- a lost COMMIT acknowledgement, with custody retained.

Each case gets fresh `acore_pb59_custody` (the exact custody and grant ledger templates) and `acore_characters`
(the exact base item_instance and character_inventory) databases. grant_txn_db_case.cpp first seals a grant with
the exact custody Writer, then runs the exact ProtectedGrantWriter and MySqlGrantTransaction under the disposable
writer account. The runner then reads the database back.

The lost-acknowledgement cases put a Unix-socket proxy between the grant connection and the server. "applied"
forwards the client's COMMIT, swallows the server's reply and drops the client; "not_applied" drops the COMMIT
itself. The client can't tell the two apart.

The writer starts with exactly the R1 grants plus the R8 LOCK TABLES (owner approval #80 7422774902). The first case
records what those grants alone allow. The runner then adds the smallest character-table grant the inserts need.
Passwords are random, are never written anywhere, and the instance is deleted afterwards. The report sets
release_acceptance false.
"""
import argparse
import hashlib
import json
import os
import secrets
import select
import shutil
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "roles_db"))
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "writer_db"))
from run_collector_db_acceptance import DATABASE, HEADERS, PLAYER, SOURCE, section  # noqa: E402
from run_roles_db_acceptance import CUSTODY_TABLES  # noqa: E402
from run_writer_db_acceptance import EXPECTED_VERSION, MYSQLD, TABLES, TEMPLATES, Server, die  # noqa: E402

CUSTODY, CHARS, WRITER = "acore_pb59_custody", "acore_characters", "pb59_writer"
ENCHANTMENTS = "0 " * 40
CHARACTER_GRANTS = [f"GRANT INSERT ON {CHARS}.item_instance TO '{WRITER}'@'localhost'",
                    f"GRANT INSERT ON {CHARS}.character_inventory TO '{WRITER}'@'localhost'"]
FOREIGN_ITEM = "INSERT INTO item_instance (guid, itemEntry, owner_guid, enchantments) VALUES ({}, 1, 900, '')"
# case: (pre-state statements as root in acore_characters, proxy mode, expected status, expect items durable)
CASES = {
    "commit": ([], None, "Committed", True),
    "guid_collision_first": ([FOREIGN_ITEM.format(777)], None,
                             "Unconfirmed", False),
    "guid_collision_second": ([FOREIGN_ITEM.format(778)], None,
                              "Unconfirmed", False),
    "slot_collision_second": (["INSERT INTO character_inventory (guid, bag, slot, item) VALUES (500, 0, 24, 990001)"],
                              None, "Unconfirmed", False),
    "link_guid_collision_second": (["INSERT INTO character_inventory (guid, bag, slot, item) VALUES (600, 0, 30, 778)"],
                                   None, "Unconfirmed", False),
    "kill_between_items": ([], None, "Unconfirmed", False),
    "kill_before_commit": ([], None, "Unconfirmed", False),
    "reconnect_enabled": ([], None, "Refused", False),
    "foreign_connection_id": ([], None, "Refused", False),
    "concurrent_duplicate_waits": ([], None, "Committed", True),
    "lost_ack_applied": ([], "applied", "Unconfirmed", True),
    "lost_ack_not_applied": ([], "not_applied", "Unconfirmed", False),
    # #195: on a server with a non-strict sql_mode, an over-long value is truncated with a warning instead of an
    # error. The grant transaction doesn't pin sql_mode, so its warning check must refuse the INSERT.
    "server_warning_on_insert": (["SET GLOBAL sql_mode = ''"], None, "Unconfirmed", False),
}


class Proxy:
    """Relays one MySQL client over a Unix socket and can lose the COMMIT acknowledgement."""

    def __init__(self, path, target, mode, skip=0):
        # skip: how many matching COMMITs (across all relayed connections) pass through before the fault.
        self.path, self.target, self.mode, self.events = str(path), str(target), mode, []
        self.skip, self.lock = skip, threading.Lock()
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.path)
        self.listener.listen(8)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while True:
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self.relay, args=(client,), daemon=True).start()

    def relay(self, client):
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.connect(self.target)
        pending, dropping = b"", False
        try:
            while True:
                ready, _, _ = select.select([client, server], [], [], 30)
                if not ready:
                    return
                if server in ready:
                    data = server.recv(65536)
                    if not data:
                        return
                    if dropping:
                        self.events.append("commit_reply_swallowed")
                        time.sleep(0.2)
                        return                       # the client never sees the server's OK
                    client.sendall(data)
                if client in ready:
                    data = client.recv(65536)
                    if not data:
                        return
                    pending += data
                    while len(pending) >= 4:
                        size = int.from_bytes(pending[:3], "little")
                        if len(pending) < 4 + size:
                            break
                        packet, pending = pending[:4 + size], pending[4 + size:]
                        payload = packet[4:]
                        # COM_QUERY "commit"; with CLIENT_QUERY_ATTRIBUTES the text follows two attribute bytes.
                        if self.mode and payload[:1] == b"\x03" and len(payload) <= 9 and \
                                payload.lower().endswith(b"commit"):
                            with self.lock:
                                passing = self.skip > 0
                                self.skip -= passing
                            if passing:
                                self.events.append("commit_passed")
                                server.sendall(packet)
                                continue
                            self.events.append("commit_seen")
                            if self.mode == "not_applied":
                                self.events.append("commit_dropped_before_server")
                                return
                            dropping = True
                        server.sendall(packet)
        finally:
            client.close()
            server.close()

    def close(self):
        self.listener.close()


def build(work, override=None, source="grant_txn_db_case.cpp"):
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
    # Mutant runs only: the build directory precedes the source headers. One "<header>=<path>" or a list of them.
    overrides = [override] if isinstance(override, str) else list(override or [])
    if overrides:
        # Quoted includes resolve beside the includer first, so the includer must sit in the build directory too
        # (an override of the includer itself replaces this copy below).
        for includer in ("PB59MySqlGrantTransaction.h", "PB59GrantJournalCodec.h"):
            shutil.copyfile(DATABASE / "Implementation" / includer, work / includer)
    for entry in overrides:
        name, path = entry.split("=", 1)
        shutil.copyfile(path, work / name)
    cflags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    binary = work / Path(source).stem
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(work),
                    "-I", str(DATABASE / "Implementation"), "-I", str(DATABASE),
                    "-I", str(SOURCE / "tests/pb59/custody_db"), *cflags, str(HERE / source),
                    "-o", str(binary), *libs, "-lsqlite3"], check=True)
    return binary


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
    if len(str(root / "run/mysqld.sock").encode()) > 107:
        die("socket path too long")
    root.mkdir(mode=0o700)
    (root / "build").mkdir(mode=0o700)
    binary = build(root / "build", args.override)
    server = Server(root, user)
    password = secrets.token_urlsafe(24)
    checks, runs = [], []

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:400]})

    def sql(statement, db="mysql"):
        out = server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:100]}")
        return out

    def rows(statement, db):
        out = sql(statement, db)
        return [line.split("\t") for line in out.splitlines()] if out else []

    def fresh(pre):
        sql(f"DROP DATABASE IF EXISTS {CUSTODY}")
        sql(f"DROP DATABASE IF EXISTS {CHARS}")
        sql(f"CREATE DATABASE {CUSTODY}")
        sql(f"CREATE DATABASE {CHARS}")
        for path in TEMPLATES:
            text = "\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
            if server.sql("", CUSTODY, stdin=text) is None:
                die(path)
        for path in TABLES:
            if server.sql("", CHARS, stdin=(SOURCE / path).read_text()) is None:
                die(path)
        sql(f"INSERT INTO {CUSTODY}.pb59_custody_store (installation_id, realm_id, format_version, restore_epoch, "
            "last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)")
        for statement in pre:
            sql(statement, CHARS)

    def denied_1142():
        out = sql("SELECT COALESCE(SUM(SUM_ERROR_RAISED), 0) FROM performance_schema."
                  "events_errors_summary_by_user_by_error WHERE USER = 'pb59_writer' AND ERROR_NUMBER = 1142")
        return int(out)

    def run_case(name, grant_socket):
        env = dict(os.environ, PB59_PASSWORD=password)
        r = subprocess.run([str(binary), str(server.sock), str(grant_socket), EXPECTED_VERSION, name, WRITER],
                           capture_output=True, text=True, timeout=120, env=env)
        lines = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
        result = next((x["result"] for x in lines if "result" in x), None)
        return result, [x for x in lines if "check" in x], r.returncode

    def state():
        items = rows("SELECT guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, charges, "
                     "flags, enchantments, randomPropertyId, durability, playedTime, QUOTE(text) FROM item_instance "
                     "ORDER BY guid", CHARS)
        links = rows("SELECT guid, bag, slot, item FROM character_inventory ORDER BY item", CHARS)
        custody = {t: sql(f"SELECT COUNT(*) FROM {t}", CUSTODY) for t in CUSTODY_TABLES[1:]}
        custody["uncleared_roots"] = sql("SELECT COUNT(*) FROM pb59_custody_attempt WHERE kind = 1 AND "
                                         "cleared_at IS NULL", CUSTODY)
        return items, links, custody

    sealed_custody = {"pb59_custody_attempt": "1", "pb59_custody_member": "3", "pb59_custody_active_owner": "1",
                      "pb59_custody_active_item": "3", "pb59_custody_grant_set": "1",
                      "pb59_custody_grant_candidate": "2", "uncleared_roots": "1"}
    granted = [["777", "2589", "500", "0", "0", "1", "0", "0 0 0 0 0 ", "1", ENCHANTMENTS, "-7", "40", "3", "''"],
               ["778", "2589", "500", "0", "0", "1", "0", "0 0 0 0 0 ", "1", ENCHANTMENTS, "-7", "41", "3", "''"]]
    granted_links = [["500", "0", "23", "777"], ["500", "0", "24", "778"]]

    try:
        server.start()
        if server.sql("", "mysql", stdin=f"CREATE USER '{WRITER}'@'localhost' IDENTIFIED BY '{password}';") is None:
            die("create user")
        c, w = CUSTODY, f"'{WRITER}'@'localhost'"
        r1 = [f"GRANT SELECT, UPDATE (last_generation) ON {c}.pb59_custody_store TO {w}"]
        r1 += [f"GRANT SELECT, INSERT ON {c}.{t} TO {w}" for t in CUSTODY_TABLES[1:]]
        r1 += [f"GRANT LOCK TABLES ON {c}.* TO {w}"]
        fresh([])                        # table-level grants need the tables; they survive DROP DATABASE
        for statement in r1:
            sql(statement)

        # 1. The approved R1 grants alone: the custody reads work, the character inserts are denied.
        before = denied_1142()
        result, emitted, _ = run_case("commit", server.sock)
        items, links, custody = state()
        runs.append({"case": "commit_with_r1_grants_only", "result": result, "emitted": emitted})
        check("r1_grants_only", "status_unconfirmed", result and result["status"] == "Unconfirmed", result)
        check("r1_grants_only", "insert_denied_1142", denied_1142() > before, denied_1142() - before)
        check("r1_grants_only", "nothing_durable", items == [] and links == [], (items, links))
        check("r1_grants_only", "custody_retained", custody == sealed_custody, custody)
        for statement in CHARACTER_GRANTS:
            sql(statement)

        for name, (pre, mode, status, durable) in CASES.items():
            fresh(pre)
            pre_items, pre_links, _ = state()
            proxy = None
            grant_socket = server.sock
            if mode:
                grant_socket = root / "run" / "proxy.sock"
                proxy = Proxy(grant_socket, server.sock, mode)
            result, emitted, code = run_case(name, grant_socket)
            if name == "server_warning_on_insert":
                sql("SET GLOBAL sql_mode = DEFAULT")
            if proxy:
                proxy.close()
                grant_socket.unlink()
            items, links, custody = state()
            runs.append({"case": name, "result": result, "emitted": emitted,
                         "proxy_events": proxy.events if proxy else None})
            check(name, "driver_exit_0", code == 0, code)
            check(name, f"status_{status.lower()}", result and result["status"] == status, result)
            for e in emitted:
                check(name, e["check"], e["ok"], e["detail"])
            if status == "Unconfirmed":
                check(name, "custody_retained_by_session", result and result["retains"] == 1, result)
            if status == "Refused":
                check(name, "no_insert_attempted", result and result["saves"] == 0, result)
            check(name, "custody_rows_unchanged", custody == sealed_custody, custody)
            if durable:
                check(name, "exact_rows_durable_once", items == granted and links == granted_links, (items, links))
            else:
                check(name, "nothing_new_durable_preexisting_rows_untouched",
                      items == pre_items and links == pre_links, (pre_items, items, pre_links, links))
            if mode == "applied":
                check(name, "proxy_swallowed_commit_reply",
                      proxy.events[:2] == ["commit_seen", "commit_reply_swallowed"], proxy.events)
            if mode == "not_applied":
                check(name, "proxy_dropped_commit", proxy.events == ["commit_seen", "commit_dropped_before_server"],
                      proxy.events)
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    inputs = ["tests/pb59/grant_txn_db/grant_txn_db_case.cpp", "tests/pb59/grant_txn_db/grant_txn_session.h",
              "tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py",
              "tests/pb59/custody_db/mysql_marker_session.h",
              "src/server/database/Database/Implementation/PB59MySqlGrantTransaction.h",
              "src/server/database/Database/Implementation/PB59ProtectedGrantWriter.h",
              "src/server/database/Database/Implementation/PB59CustodyWriter.h",
              "src/server/database/Database/Implementation/PB59DurableInventoryWriter.h"] + TEMPLATES + TABLES
    blobs = {}
    for rel in inputs:
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "override": args.override,
              "scope": "test-only W4 acceptance of Core #190 on a disposable MySQL; passwords not recorded",
              "head": head, "sources": blobs, "r1_grants": r1, "added_character_grants": CHARACTER_GRANTS,
              "shim": None,  # #195 removed the mysql_stmt_warning_count call; the exact header compiles as is
              "runs": runs, "checks": checks, "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for r in runs:
        print(f"{r['case']:28} {json.dumps(r['result'])} {r.get('proxy_events') or ''}")
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail'][:300]}")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
