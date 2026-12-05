#!/usr/bin/env python3
"""TEST-ONLY: D1-A explicit LOCK TABLES contention, bounded admission, release and recovery (CS01 #80 7423123607 D1).

D1-A grants LOCK TABLES on the dedicated custody schema to the designated writer and operator only. MySQL needs that
privilege (or UPDATE/DELETE) for FOR UPDATE reads. The same privilege lets either account hold an explicit table
lock. CS01 asked for that availability risk to be tested: contention, bounded admission, release on disconnect and
operational recovery.

On a disposable, socket-only MySQL, the runner:
- provisions the exact custody templates, base character tables and plan accounts as run_roles_db_acceptance.py does
  (R7's inactive role is left out), and adds exactly the D1-A grant;
- checks who can take explicit locks, and that a lock adds no write power;
- holds LOCK TABLES ... READ or WRITE on pb59_custody_store in one `mysql` client, then runs the exact Writer, the
  exact boot scan or a raw probe as the blocked side (lock_tables_case.cpp);
- confirms the blocked side is waiting on a metadata lock, releases the lock (UNLOCK TABLES, client disconnect,
  client crash, administrator KILL) and checks the blocked side then completes;
- checks which timeouts bound the wait, and that a timed-out writer leaves nothing durable and can retry.

Passwords are random, live only in this process and the children's environment, and are never written to disk or to
the report. The instance is deleted afterwards. The report sets release_acceptance false.
"""
import argparse
import hashlib
import json
import os
import re
import secrets
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "writer_db"))
from run_collector_db_acceptance import (DATABASE, HEADERS, MIGRATION, PLAYER, SOURCE, STABLE_CORE,  # noqa: E402
                                         TABLES, section)
from run_roles_db_acceptance import ACCOUNTS, CHAR_DB, CUSTODY_DB, TEMPLATES, plan_grants  # noqa: E402
from run_writer_db_acceptance import EXPECTED_VERSION, MYSQLD, Server, die  # noqa: E402

HOLD = 4.0                      # seconds the blocked side must still be waiting before the lock is released
DEFAULT_LOCK_WAIT = "31536000"  # MySQL 8.0's default lock_wait_timeout (one year)
STORE = "pb59_custody_store"
D1A_GRANTS = [f"GRANT LOCK TABLES ON {CUSTODY_DB}.* TO '{a}'@'localhost'" for a in ("pb59_writer", "pb59_operator")]
# The exact text of PB59DurableInventoryWriter.h's store read, with its parameters bound.
NOWAIT_READ = (f"SELECT last_generation FROM {STORE} WHERE installation_id = 7 AND realm_id = 1 AND format_version = 1 "
               "AND restore_epoch = 0x0102030405060708090A0B0C0D0E0F10 FOR SHARE NOWAIT")


def build(work, source="lock_tables_case.cpp"):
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
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(work),
                    "-I", str(DATABASE / "Implementation"), "-I", str(SOURCE / "tests/pb59/custody_db"), *cflags,
                    str(HERE / source), "-o", str(binary), *libs], check=True)
    return binary


def provision(server, passwords, grants):
    """The custody and character schemas, the store row, the plan accounts and `grants`, as root over the socket."""
    def root_sql(statement, db="mysql"):
        if server.sql(statement, db) is None:
            die(f"root statement failed: {statement[:80]}")

    root_sql(f"CREATE DATABASE {CUSTODY_DB}")
    root_sql(f"CREATE DATABASE {CHAR_DB}")
    for path in TEMPLATES:
        text = "\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
        if server.sql("", CUSTODY_DB, stdin=text) is None:
            die(path)
    for table in TABLES:
        if server.sql("", CHAR_DB, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text()) is None:
            die(table)
    migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                               capture_output=True, text=True, check=True).stdout
    if server.sql("", CHAR_DB, stdin=migration) is None:
        die("migration")
    root_sql(f"INSERT INTO {CUSTODY_DB}.{STORE} (installation_id, realm_id, format_version, restore_epoch, "
             "last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)")
    for name in ACCOUNTS:  # over stdin, so no password appears on a command line
        if server.sql("", "mysql", stdin=f"CREATE USER '{name}'@'localhost' IDENTIFIED BY "
                                         f"'{passwords[name]}';") is None:
            die(f"create user {name}")
    for sql in grants:
        root_sql(sql)


def preflight(args):
    """The shared isolation and approval checks; returns the new evidence directory and the daemon user."""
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
    return root, user


def client(server, account, password, extra=()):
    return (["mysql", "--no-defaults", f"--socket={server.sock}", f"--user={account}", "--batch",
             "--skip-column-names", *extra, CUSTODY_DB], dict(os.environ, MYSQL_PWD=password))


def error_code(stderr):
    found = re.search(r"ERROR (\d+)", stderr or "")
    return int(found.group(1)) if found else 0


class Holder:
    """One `mysql` client holding an explicit table lock until released."""

    def __init__(self, server, account, password, statement):
        argv, env = client(server, account, password, ["--unbuffered"])
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     text=True, env=env)
        self.proc.stdin.write(f"{statement};\nSELECT CONNECTION_ID();\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline().strip()
        self.connection = int(line) if line.isdigit() else None

    def release(self, how, server):
        if how == "unlock":
            self.proc.stdin.write("UNLOCK TABLES;\nSELECT 'released';\n")
            self.proc.stdin.flush()
            ok = self.proc.stdout.readline().strip() == "released"
            self.proc.stdin.close()
        elif how == "disconnect":        # the client exits normally (COM_QUIT) without UNLOCK TABLES
            self.proc.stdin.close()
            ok = True
        elif how == "client_crash":      # the client dies; the server sees the socket close
            self.proc.send_signal(signal.SIGKILL)
            ok = True
        elif how == "admin_kill":        # the administrator ends the holder's connection
            ok = server.sql(f"KILL CONNECTION {self.connection}", "mysql") is not None
            self.proc.stdin.close()      # the client only notices on its next statement; let it exit
        else:
            raise ValueError(how)
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        return ok


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root, user = preflight(args)
    binary = build(root / "build")
    server = Server(root, user)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    checks, grants = [], [g for g in plan_grants() if "pb59_custody_all" not in g] + D1A_GRANTS

    def check(case, name, ok, detail="", **extra):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail), **extra})

    def root_sql(statement, db="mysql"):
        out = server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:80]}")
        return out

    def statement(account, sql, timeout=30):
        argv, env = client(server, account, passwords[account], ["-e", sql])
        started = time.monotonic()
        r = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=timeout)
        return error_code(r.stderr), r.stdout.strip(), time.monotonic() - started

    def actor(case_name, account):
        env = dict(os.environ, PB59_PASSWORD=passwords[account])
        return subprocess.Popen([str(binary), str(server.sock), EXPECTED_VERSION, case_name, account, "500"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)

    def finish(proc, timeout=30):
        try:
            out, err = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
            return None, err
        return {c["check"]: c for c in (json.loads(line) for line in out.splitlines() if line.startswith("{"))}, err

    def pending():
        return root_sql("SELECT COUNT(*) FROM performance_schema.metadata_locks WHERE OBJECT_SCHEMA = "
                        f"'{CUSTODY_DB}' AND OBJECT_NAME = '{STORE}' AND LOCK_STATUS = 'PENDING'")

    def custody():
        return root_sql(f"SELECT CONCAT_WS('|', (SELECT last_generation FROM {STORE}), (SELECT COUNT(*) FROM "
                        "pb59_custody_attempt), (SELECT COUNT(*) FROM pb59_custody_active_owner))", CUSTODY_DB)

    def reset():
        for sql in ("DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                    "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt",
                    f"UPDATE {STORE} SET last_generation = 0"):
            root_sql(sql, CUSTODY_DB)

    def blocked_then_released(case, holder_account, lock, blocked, release, expect):
        """Hold `lock`, start `blocked`, show it waits on the lock, release, and check it then completes."""
        reset()
        holder = Holder(server, holder_account, passwords[holder_account], f"LOCK TABLES {STORE} {lock}")
        check(case, "lock_held", holder.connection is not None, f"{holder_account} {lock}")
        kind, account = blocked
        proc = actor(kind, account)
        time.sleep(HOLD)
        waiting = proc.poll() is None
        queue = pending()
        check(case, "still_waiting_after_hold", waiting, f"{HOLD}s")
        check(case, "waits_on_metadata_lock", queue == "1", queue)
        released_at = time.monotonic()
        check(case, f"released_by_{release}", holder.release(release, server))
        results, err = finish(proc)
        took = time.monotonic() - released_at
        check(case, "completes_after_release", results is not None and all(results.get(k, {}).get("ok") for k in
                                                                           expect),
              json.dumps({k: (results or {}).get(k, {}).get("detail") for k in expect}) + f" {err.strip()[-120:]}")
        check(case, "completes_within_2s_of_release", took < 2.0, f"{took:.2f}s")
        return results

    try:
        server.start()
        provision(server, passwords, grants)
        default_wait = root_sql("SELECT @@GLOBAL.lock_wait_timeout")
        check("setup", "default_lock_wait_timeout", default_wait == DEFAULT_LOCK_WAIT, default_wait)

        # Who can take an explicit lock, and what it grants.
        case = "privileges"
        code, _, _ = statement("acore_world", f"LOCK TABLES {STORE} READ")
        check(case, "world_cannot_lock_custody", code in (1044, 1142), code)
        for account in ("pb59_writer", "pb59_operator"):
            code, _, _ = statement(account, f"LOCK TABLES {CHAR_DB}.character_inventory READ")
            check(case, f"{account}_cannot_lock_character_tables", code in (1044, 1142), code)
            code, _, _ = statement(account, f"LOCK TABLES {STORE} READ; UNLOCK TABLES")
            check(case, f"{account}_can_lock_custody", code == 0, code)
        code, _, _ = statement("pb59_operator", f"LOCK TABLES {STORE} WRITE; UPDATE {STORE} SET last_generation = "
                                                "last_generation WHERE 1 = 0")
        check(case, "write_lock_adds_no_write_power", code in (1142, 1143), code)
        code, _, _ = statement("pb59_operator", "SELECT COUNT(*) FROM performance_schema.metadata_locks")
        check(case, "operator_cannot_see_lock_holders", code in (1142, 1143), code)

        writer = ("writer_flow", "pb59_writer")
        written = ["allocate_generation", "insert_forward"]
        for release in ("unlock", "disconnect", "client_crash", "admin_kill"):
            blocked_then_released(f"write_lock_blocks_writer/{release}", "pb59_operator", "WRITE", writer, release,
                                  written)
        blocked_then_released("read_lock_blocks_writer", "pb59_writer", "READ", writer, "unlock", written)
        blocked_then_released("write_lock_blocks_boot", "pb59_writer", "WRITE", ("boot", "pb59_operator"),
                              "unlock", ["boot_scan"])

        # A READ lock lets readers through: the boot scan finishes while it is held.
        case = "read_lock_allows_boot"
        reset()
        holder = Holder(server, "pb59_writer", passwords["pb59_writer"], f"LOCK TABLES {STORE} READ")
        results, _ = finish(actor("boot", "pb59_operator"), timeout=HOLD)
        check(case, "boot_completes_under_read_lock", results is not None and results["boot_scan"]["ok"],
              (results or {}).get("boot_scan", {}).get("detail"))
        holder.release("unlock", server)

        # NOWAIT bounds row locks only: the ordinary writer's exact store read still waits for a table lock.
        case = "nowait_does_not_bound_table_lock"
        reset()
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        argv, env = client(server, "pb59_writer", passwords["pb59_writer"], ["-e", NOWAIT_READ])
        probe = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        time.sleep(HOLD)
        check(case, "nowait_read_still_waiting", probe.poll() is None, f"{HOLD}s")
        holder.release("unlock", server)
        out, err = probe.communicate(timeout=30)
        check(case, "nowait_read_completes_after_release", probe.returncode == 0 and out.strip() == "0",
              f"{out.strip()} {err.strip()[-120:]}")

        # innodb_lock_wait_timeout bounds row-lock waits, not this one.
        case = "innodb_lock_wait_timeout_does_not_bound"
        root_sql("SET GLOBAL innodb_lock_wait_timeout = 1")
        blocked_then_released(case, "pb59_operator", "WRITE", writer, "unlock", written)
        root_sql("SET GLOBAL innodb_lock_wait_timeout = 50")

        # lock_wait_timeout does bound it. The timed-out writer leaves nothing durable, and a retry after release
        # succeeds.
        case = "lock_wait_timeout_bounds"
        reset()
        root_sql("SET GLOBAL lock_wait_timeout = 2")
        before = custody()
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        started = time.monotonic()
        results, err = finish(actor("writer_flow", "pb59_writer"), timeout=HOLD + 4)
        took = time.monotonic() - started
        allocate = (results or {}).get("allocate_generation", {})
        check(case, "writer_refused_within_bound", results is not None and not allocate.get("ok", True) and
              took < HOLD, f"{allocate.get('detail')} {took:.2f}s")
        check(case, "timeout_error_1205", "1205" in str(allocate.get("detail")), allocate.get("detail"))
        holder.release("unlock", server)
        check(case, "nothing_durable_after_timeout", custody() == before, f"{before} -> {custody()}")
        root_sql(f"SET GLOBAL lock_wait_timeout = {DEFAULT_LOCK_WAIT}")
        results, err = finish(actor("writer_flow", "pb59_writer"))
        check(case, "retry_after_release_succeeds", results is not None and all(results[k]["ok"] for k in written),
              json.dumps({k: (results or {}).get(k, {}).get("detail") for k in written}))

        # A WRITE lock that is still waiting (here behind a reader's open transaction) already queues new readers:
        # the boot scan waits although nothing holds the table exclusively yet.
        case = "pending_write_lock_queues_readers"
        reset()
        reader = Holder(server, "pb59_operator", passwords["pb59_operator"],
                        f"START TRANSACTION; SELECT COUNT(*) FROM {STORE} FOR SHARE")
        argv, env = client(server, "pb59_writer", passwords["pb59_writer"], ["-e", f"LOCK TABLES {STORE} WRITE"])
        locker = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        time.sleep(1)
        check(case, "write_lock_waits_for_reader", locker.poll() is None)
        proc = actor("boot", "pb59_operator")
        time.sleep(HOLD)
        check(case, "boot_queued_behind_pending_write_lock", proc.poll() is None, f"{HOLD}s")
        reader.release("disconnect", server)     # the reader's transaction ends; the WRITE lock is granted and,
        locker.communicate(timeout=30)           # with its client exiting, released at once
        results, _ = finish(proc)
        check(case, "boot_completes_after_both", results is not None and results["boot_scan"]["ok"],
              (results or {}).get("boot_scan", {}).get("detail"))

        # What an administrator sees during a stall: the holder's connection, from performance_schema.
        case = "administrator_finds_holder"
        reset()
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        proc = actor("writer_flow", "pb59_writer")
        time.sleep(1)
        found = root_sql("SELECT GROUP_CONCAT(DISTINCT t.PROCESSLIST_ID, ':', t.PROCESSLIST_USER) FROM "
                         "performance_schema.metadata_locks m JOIN performance_schema.threads t ON "
                         "t.THREAD_ID = m.OWNER_THREAD_ID WHERE m.OBJECT_SCHEMA = 'acore_pb59_custody' AND "
                         f"m.OBJECT_NAME = '{STORE}' AND m.LOCK_STATUS = 'GRANTED'")
        check(case, "holder_identified", found == f"{holder.connection}:pb59_operator", found)
        holder.release("admin_kill", server)
        results, _ = finish(proc)
        check(case, "writer_completes_after_kill", results is not None and all(results[k]["ok"] for k in written))
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    blobs = {}
    for rel in (["tests/pb59/roles_db/lock_tables_case.cpp", "tests/pb59/roles_db/run_lock_tables_d1a.py",
                 "tests/pb59/roles_db/run_roles_db_acceptance.py", "tests/pb59/custody_db/mysql_marker_session.h"] +
                TEMPLATES + [f"src/server/database/Database/Implementation/{h}" for h in
                             ("PB59CustodyWriter.h", "PB59CustodyBoot.h", "PB59DurableInventoryWriter.h")]):
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head,
              "scope": "test-only D1-A explicit LOCK TABLES contention on a disposable MySQL; passwords not recorded",
              "sources": blobs, "grants": grants, "hold_seconds": HOLD, "checks": checks,
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
