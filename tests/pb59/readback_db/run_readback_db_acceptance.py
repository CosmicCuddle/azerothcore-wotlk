#!/usr/bin/env python3
"""TEST-ONLY: Core's exact snapshot readback executor against a real, disposable, socket-only MySQL server.

Builds readback_db_case.cpp with the exact PB59 readback headers of this checkout and the real libmysqlclient. Only
CharacterDatabase.h and PreparedStatement.h are replaced, by their exact extracted sections, as
tests/pb59/test_real_gate_snapshot.py does. The runner applies the exact base character_inventory, item_instance and
character_gifts schemas to a new datadir under --root, inserts synthetic rows, and runs each case through
ExecuteSnapshotReadback:
- connection setup;
- REPEATABLE READ, then a consistent read-only snapshot;
- the query plan;
- the buffered fetch;
- the decoder.

It never reads an option file, never opens a TCP port and never touches an existing database. The report sets
release_acceptance false.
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
           "PB59DecodeCompleteReadback.h", "PB59ReadbackConnectionSetup.h"]
SCHEMAS = ["data/sql/base/db_characters/character_inventory.sql", "data/sql/base/db_characters/item_instance.sql",
           "data/sql/base/db_characters/character_gifts.sql"]


def die(message):
    sys.exit(f"refused: {message}")


def blob(path):
    data = Path(path).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def section(path, start, finish):
    text = path.read_text(encoding="utf-8")
    a = text.index(start)
    return text[a:text.index(finish, a + len(start)) + len(finish)]


def build(work):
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
    binary = work / "readback_db_case"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O1", "-I", str(work), *cflags,
                    str(Path(__file__).with_name("readback_db_case.cpp")), "-o", str(binary), *libs], check=True)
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
                            "--skip-column-names", db] + ([] if stdin else ["-e", statement]),
                           input=stdin, capture_output=True, text=True)
        return r.stdout.strip() if r.returncode == 0 else None

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait()


def instance(guid, entry="2589", owner=9001, charges="'0 0 0 0 0 '", flags="1", text="''"):
    return (f"({guid}, {entry}, {owner}, 0, 0, 1, 0, {charges}, {flags}, "
            f"'{' '.join(['0'] * 36)} ', 0, 100, 0, {text})")


def provision(server):
    db = "pb59r"
    server.sql(f"CREATE DATABASE {db}", "mysql")
    for schema in SCHEMAS:
        if server.sql("", db, stdin=(SOURCE / schema).read_text()) is None:
            die(f"schema {schema}")
    links, instances, gifts = [], [], []
    for i in range(1, 66):                     # items 1001..1065, all present
        guid = 1000 + i
        links.append(f"(9001, 0, {i}, {guid})")
        instances.append(instance(guid))
        if i <= 10:
            gifts.append(f"({guid}, 9001, 5043, 0)")
    # 2001: every nullable column NULL. 2002: 513-byte text. 2003: 512-byte text. 2004: 256 x U+00E9 = 512 bytes.
    # 2005: link without an instance row. 2006: an instance owned by another character. 2007: a 4-byte character.
    for guid, slot in [(2001, 101), (2002, 102), (2003, 103), (2004, 104), (2005, 105), (2006, 106), (2007, 107)]:
        links.append(f"(9001, 0, {slot}, {guid})")
    instances += [instance(2001, entry="NULL", charges="NULL", flags="NULL", text="NULL"),
                  instance(2002, text="REPEAT('a', 513)"), instance(2003, text="REPEAT('a', 512)"),
                  instance(2004, text="REPEAT(_utf8mb4 0xC3A9, 256)"), instance(2006, owner=9999),
                  instance(2007, text="_utf8mb4 0xF09F9880")]
    sql = ("SET NAMES utf8mb4;\n"
           f"INSERT INTO character_inventory (guid, bag, slot, item) VALUES {', '.join(links)};\n"
           "INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, "
           "charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES "
           f"{', '.join(instances)};\n"
           f"INSERT INTO character_gifts (item_guid, guid, entry, flags) VALUES {', '.join(gifts)};\n")
    if server.sql("", db, stdin=sql) is None:
        die("provision rows failed")
    duplicate = server.sql("INSERT INTO character_inventory (guid, bag, slot, item) VALUES (9001, 0, 200, 1001)", db)
    return db, duplicate is None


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
    checks = []

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)})

    def run(case, items, thread="same"):
        r = subprocess.run([str(binary), str(server.sock), db, thread, *map(str, items)], capture_output=True,
                           text=True, timeout=60)
        out = json.loads(r.stdout) if r.stdout.strip() else {}
        check(case, "executor_ran", r.returncode == 0 and "connect" not in out, r.returncode)
        return out

    try:
        server.start()
        db, duplicate_refused = provision(server)
        check("schema", "duplicate_item_link_refused_by_primary_key", duplicate_refused)
        for count in (19, 20, 64):
            out = run(f"items_{count}", range(1001, 1001 + count))
            check(f"items_{count}", "all_rows_read", (out.get("links"), out.get("instances"), out.get("gifts")) ==
                  (count, count, min(count, 10)), out)
        out = run("items_65", range(1001, 1066))
        check("items_65", "refused_over_64", out.get("result", "x") is None, out)
        out = run("nullable_columns", [2001])
        facts = out.get("facts", [{}])[0]
        check("nullable_columns", "nulls_decoded_as_absent", facts.get("entry_null") and facts.get("charges_null")
              and facts.get("flags_null") and facts.get("text_null"), out)
        out = run("text_513", [2002])
        check("text_513", "overflow_sentinel_refuses", out.get("result", "x") is None, out)
        out = run("text_512", [2003])
        check("text_512", "boundary_accepted", out.get("facts", [{}])[0].get("text_bytes") == 512, out)
        out = run("text_512_multibyte", [2004])
        check("text_512_multibyte", "bytes_not_characters", out.get("facts", [{}])[0].get("text_bytes") == 512, out)
        out = run("text_4byte", [2007])
        check("text_4byte", "utf8mb4_preserved", out.get("facts", [{}])[0].get("text_bytes") == 4, out)
        out = run("missing_instance", [2005])
        check("missing_instance", "missing_row_visible", (out.get("links"), out.get("instances")) == (1, 0), out)
        out = run("wrong_owner", [2006])
        check("wrong_owner", "wrong_owner_row_reaches_comparator", out.get("facts", [{}])[0].get("owner") == 9999,
              out)
        out = run("wrong_connection", [1001], thread="wrong")
        check("wrong_connection", "refused_for_other_thread", out.get("result", "x") is None, out)
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only: Core ExecuteSnapshotReadback on a real disposable MySQL; synthetic rows",
              "sources": {**{f"src/server/game/Entities/Player/{h}": blob(PLAYER / h) for h in HEADERS},
                          **{s: blob(SOURCE / s) for s in SCHEMAS},
                          "tests/pb59/readback_db/readback_db_case.cpp": blob(Path(__file__).with_name(
                              "readback_db_case.cpp")),
                          "tests/pb59/readback_db/run_readback_db_acceptance.py": blob(__file__)},
              "checks": checks, "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
