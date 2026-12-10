#!/usr/bin/env python3
"""TEST-ONLY: CS01's unchanged PreparedCallScalarStorage (Core #267) against a real, disposable MySQL 8.0.46.

The header under test is taken from the pinned commit and its blob hash is checked before every build; it is never
copied into this branch or edited. pcs_client.cpp wraps it in a test owner built against the real libmysqlclient,
once plain and once with AddressSanitizer and UndefinedBehaviorSanitizer. The suite runs once per build.

Every scenario is a stored procedure that (unless stated) first inserts a marker row tagged with the run. For each
scenario the owner opens a connection, starts its transaction, prepares and executes the CALL and hands the
connection, statement and connection id to Read(). Each case then gets three separate answers:

  wire shape   what Read() returned (the value, or a refusal).
  continuity   the oracle's view of the owner's transaction before and after Read(): Performance Schema
               EVENT_ID and STATE, and the InnoDB transaction. A changed EVENT_ID means a transaction boundary
               fell inside the CALL, whatever Read() said.
  effect       the marker readback on a root connection after the owner committed (accepted) or closed without
               COMMIT (refused).

Bound buffer lifetime: the storage is placement-constructed alone in its own mmap'd pages. Right after Read()
returns, the pages are set to PROT_NONE, and only then does the owner COMMIT (accepted), close the statement and
close the connection (also when the connection already failed). Any access by libmysqlclient to the bound buffer
in that window faults; the client reports it and exits 3. A control case fetches a pending row after a refusal
with the pages protected and must fault, which shows the detector works.

After a refusal the Performance Schema statement history of the owner's thread must show nothing after the CALL's
Execute other than the statement close and the session's Quit. A negative control sends an application statement
after a refusal and must be caught.

Check prefixes: HELPER (Read()'s return), CLIENT_API (libmysqlclient return seen by the owner), REAL_MYSQL (server
state read back by the root oracle), LIFETIME (protected-page evidence), CONTROL (detector controls), HARNESS.
Nothing here is a production adapter or acceptance of one.
"""
import argparse
import hashlib
import json
import os
import pathlib
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import disposable_mysql as dm  # noqa: E402
import run_call_conformance as rc  # noqa: E402  (oracle helpers: Worker, transaction, statements, wait_state)

PIN = "e149b3c8fc11a1baf149fa95ff29ac977c0d8d20"
HEADER = ("src/server/database/Database/Implementation/PB59PreparedCallScalar.h",
          "b78c41fc6779f34656ba0ac50067f65ff3e21067")
WORKAROUND = ("src/server/database/Database/MySQLWorkaround.h", "04bfad2072f0468f235ddc0023475d827e90f602")
DB = "pb59_pcs"
LONGLONG, NEWDECIMAL, VAR_STRING, NULL_TYPE = 8, 246, 253, 6
UNSIGNED_FLAG = 32
IN_TRANS, IN_TRANS_READONLY = 1, 8192
MAX = "18446744073709551615"
MARK = f"INSERT INTO {DB}.marker (tag) VALUES (t);"
U42 = "SELECT CAST(42 AS UNSIGNED) AS v;"
SIGNAL = "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'pb59 refusal';"
LOCK = f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 1;"

# name: (procedure body, mode, expectations)
#   value: Read()'s expected return (None = refused)
#   applied: marker committed in the end (accepted: after the owner's COMMIT; refused: after close without COMMIT)
#   boundary: whether the oracle sees the owner's transaction end or restart inside the CALL (None: not observable)
#   meta: (type, unsigned) of the first result set's column, read on a separate probe connection; None to skip
# modes: begin (START TRANSACTION), autocommit (no transaction), read_only (START TRANSACTION READ ONLY),
#        lock_wait, deadlock, kill_in_call, wrong_id, single_use (second Read on the drained statement),
#        reuse (the owner executes the statement again and calls Read on the same storage; no marker, nothing
#        committed), fetch_extra (control), app_after_refusal (control)
SCENARIOS = {
    "unsigned_42": (MARK + U42, "begin",
                    dict(value="42", applied=True, boundary=False, meta=(LONGLONG, True))),
    "unsigned_max": (MARK + f"SELECT CAST({MAX} AS UNSIGNED) AS v;", "begin",
                     dict(value=MAX, applied=True, boundary=False, meta=(LONGLONG, True))),
    "unsigned_zero": (MARK + "SELECT CAST(0 AS UNSIGNED) AS v;", "begin",
                      dict(value="0", applied=True, boundary=False, meta=(LONGLONG, True))),
    "single_use": (MARK + U42, "single_use",
                   dict(value="42", applied=True, boundary=False, meta=None)),
    "reuse_after_reexecute": (U42, "reuse",
                              dict(value="42", applied=False, boundary=False, meta=None)),
    "signed_bigint": (MARK + "SELECT CAST(42 AS SIGNED) AS v;", "begin",
                      dict(value=None, applied=False, boundary=False, meta=(LONGLONG, False))),
    "null_unsigned": (MARK + "SELECT CAST(NULL AS UNSIGNED) AS v;", "begin",
                      dict(value=None, applied=False, boundary=False, meta=None)),
    "null_type": (MARK + "SELECT NULL AS v;", "begin",
                  dict(value=None, applied=False, boundary=False, meta=(NULL_TYPE, False))),
    "string_type": (MARK + "SELECT '42' AS v;", "begin",
                    dict(value=None, applied=False, boundary=False, meta=(VAR_STRING, False))),
    "decimal_type": (MARK + "SELECT CAST(42 AS DECIMAL(20,0)) AS v;", "begin",
                     dict(value=None, applied=False, boundary=False, meta=(NEWDECIMAL, False))),
    "truncation_warning": (MARK + "SELECT CAST('42x' AS UNSIGNED) AS v;", "begin",
                           dict(value=None, applied=False, boundary=False, meta=(LONGLONG, True))),
    "warning_after_select": (MARK + U42 + "DO CAST('7x' AS UNSIGNED);", "begin",
                             dict(value=None, applied=False, boundary=False, meta=(LONGLONG, True))),
    "two_columns": (MARK + "SELECT CAST(42 AS UNSIGNED) AS v, CAST(43 AS UNSIGNED) AS w;", "begin",
                    dict(value=None, applied=False, boundary=False, meta=None)),
    "zero_rows": (MARK + "SELECT CAST(42 AS UNSIGNED) AS v FROM DUAL WHERE FALSE;", "begin",
                  dict(value=None, applied=False, boundary=False, meta=(LONGLONG, True))),
    "two_rows": (MARK + "SELECT CAST(42 AS UNSIGNED) AS v UNION ALL SELECT CAST(43 AS UNSIGNED);", "begin",
                 dict(value=None, applied=False, boundary=False, meta=(LONGLONG, True))),
    "three_rows_pending": (MARK + "SELECT CAST(42 AS UNSIGNED) AS v UNION ALL SELECT CAST(43 AS UNSIGNED) "
                           "UNION ALL SELECT CAST(44 AS UNSIGNED);", "begin",
                           dict(value=None, applied=False, boundary=False, meta=None)),
    "extra_result_set": (MARK + U42 + "SELECT CAST(43 AS UNSIGNED) AS w;", "begin",
                         dict(value=None, applied=False, boundary=False, meta=None)),
    "no_result_set": (MARK, "begin",
                      dict(value=None, applied=False, boundary=False, meta=None)),
    "signal_before_select": (MARK + SIGNAL + U42, "begin",
                             dict(value=None, applied=False, boundary=False, meta=None)),
    "signal_after_select": (MARK + U42 + SIGNAL, "begin",
                            dict(value=None, applied=False, boundary=False, meta=None)),
    "lock_wait_after_select": (MARK + U42 + LOCK, "lock_wait",
                               dict(value=None, applied=False, boundary=False, meta=None)),
    "deadlock_after_select": (MARK + U42 + LOCK, "deadlock",
                              dict(value=None, applied=False, boundary=True, meta=None)),
    "kill_before_result": (MARK + "DO SLEEP(60);" + U42, "kill_in_call",
                           dict(value=None, applied=False, boundary=None, meta=None)),
    "kill_during_drain": (MARK + U42 + "DO SLEEP(60);", "kill_in_call",
                          dict(value=None, applied=False, boundary=None, meta=None)),
    "autocommit_no_transaction": (MARK + U42, "autocommit",
                                  dict(value=None, applied=True, boundary=None, meta=None)),
    "read_only_transaction": (U42, "read_only",
                              dict(value=None, applied=False, boundary=False, meta=None)),
    "internal_commit": (MARK + "COMMIT;" + U42, "begin",
                        dict(value=None, applied=True, boundary=True, meta=None)),
    "internal_commit_restart": (MARK + "COMMIT; START TRANSACTION;" + U42, "begin",
                                dict(value="42", applied=True, boundary=True, meta=None)),
    "implicit_start_transaction": (MARK + "START TRANSACTION;" + U42, "begin",
                                   dict(value="42", applied=True, boundary=True, meta=None)),
    "wrong_connection_id": (MARK + U42, "wrong_id",
                            dict(value=None, applied=False, boundary=False, meta=None)),
    "control_fetch_extra": (MARK + "SELECT CAST(42 AS UNSIGNED) AS v UNION ALL SELECT CAST(43 AS UNSIGNED) "
                            "UNION ALL SELECT CAST(44 AS UNSIGNED);", "fetch_extra",
                            dict(value=None, applied=False, boundary=False, meta=None)),
    "control_app_after_refusal": (MARK + "SELECT CAST(42 AS SIGNED) AS v;", "app_after_refusal",
                                  dict(value=None, applied=False, boundary=False, meta=None)),
}
# Accepted although a transaction boundary fell inside the CALL: the wire shape is valid and IN_TRANS is set again.
# Read() documents that EVENT_ID continuity belongs to the owner; these cases show why.
ACCEPTED_ACROSS_BOUNDARY = {"internal_commit_restart", "implicit_start_transaction"}
# Refused, but work was committed by the server before Read() ran: refusal alone does not prove absence.
REFUSED_BUT_APPLIED = {"autocommit_no_transaction", "internal_commit"}
# Refused while the rest of the response is still unread and libmysqlclient will not flush it on mysql_stmt_close:
# COM_STMT_CLOSE is refused with CR_COMMANDS_OUT_OF_SYNC (2014) and the server keeps the statement until the
# connection is closed (no COM_QUIT either). Observed on 8.0.46; extra_result_set is flushed and closed normally.
CLOSE_OUT_OF_SYNC = {"zero_rows", "internal_commit"}
CLOSE_ALLOWED = ("statement/com/Close stmt", "statement/com/Quit")


class Worker(rc.Worker):
    """One pcs_client process. The password reaches it only through its environment."""

    def __init__(self, binary, sock, user, password, env):  # pylint: disable=super-init-not-called
        env = dict(env, PB59_PCS_PASSWORD=password)
        self.proc = subprocess.Popen([str(binary), str(sock), user], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, env=env)
        self.lines = rc.queue.Queue()
        rc.threading.Thread(target=self._pump, daemon=True).start()


def fetch_header(repo, out):
    """Extract the pinned files from the commit and check their blob hashes. Returns the include directory."""
    out.mkdir(parents=True, exist_ok=True)
    found = {}
    for path, blob in (HEADER, WORKAROUND):
        actual = subprocess.run(["git", "-C", str(repo), "rev-parse", f"{PIN}:{path}"], capture_output=True,
                                text=True).stdout.strip()
        if actual != blob:
            dm.die(f"{path} at {PIN} is blob {actual or 'missing'}, want {blob}")
        data = subprocess.run(["git", "-C", str(repo), "show", f"{PIN}:{path}"], capture_output=True,
                              check=True).stdout
        target = out / pathlib.Path(path).name
        target.write_bytes(data)
        check = subprocess.run(["git", "hash-object", str(target)], capture_output=True, text=True,
                               check=True).stdout.strip()
        if check != blob:
            dm.die(f"extracted {target} hashes to {check}, want {blob}")
        found[path] = blob
    return found


class Run(rc.Run):
    def __init__(self, args):
        super().__init__(args)
        self.builds = {}

    # ---- build -------------------------------------------------------------------------------------------------
    def build(self):
        include = self.root / "pinned"
        self.pinned = fetch_header(pathlib.Path(self.args.repo), include)
        if self.args.mutant_header:
            # Mutant runs only: the pinned header is still extracted and checked, then a scratch copy replaces it.
            mutant = pathlib.Path(self.args.mutant_header).read_bytes()
            (include / pathlib.Path(HEADER[0]).name).write_bytes(mutant)
            self.pinned["MUTANT"] = hashlib.sha256(mutant).hexdigest()
        source = pathlib.Path(self.args.client_source or HERE / "pcs_client.cpp")
        self.client_sha = hashlib.sha256(source.read_bytes()).hexdigest()
        flags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout
        libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout
        variants = {"plain": [], "asan_ubsan": ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                                                "-fno-omit-frame-pointer"]}
        for name in self.args.builds.split(","):
            binary = self.root / f"pcs_client_{name}"
            r = subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-g", *variants[name],
                                f"-I{include}", *flags.split(), str(source), "-o", str(binary), *libs.split()],
                               capture_output=True, text=True)
            if r.returncode:
                dm.die(f"pcs_client ({name}) did not compile: {r.stderr[:2000]}")
            self.builds[name] = binary

    # ---- setup -------------------------------------------------------------------------------------------------
    def setup(self):
        s = self.server
        s.must(f"CREATE DATABASE {DB}")
        s.must(f"CREATE TABLE {DB}.marker (tag VARCHAR(64) PRIMARY KEY)")
        s.must(f"CREATE TABLE {DB}.lockrow (id INT PRIMARY KEY, v INT NOT NULL)")
        s.must(f"INSERT INTO {DB}.lockrow VALUES (1, 0), (2, 0)")
        s.must(f"CREATE TABLE {DB}.heavy (id INT PRIMARY KEY, v INT NOT NULL)")
        s.must(f"INSERT INTO {DB}.heavy SELECT n, 0 FROM (WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL "
               "SELECT n + 1 FROM r WHERE n < 300) SELECT n FROM r) x")
        for name, (body, _, _) in SCENARIOS.items():
            s.must(f"DELIMITER //\nCREATE PROCEDURE {DB}.p_{name}(t VARCHAR(64)) BEGIN {body} END//")
        self.password = os.urandom(16).hex()
        s.must(f"CREATE USER pb59_pcs_owner@localhost IDENTIFIED BY '{self.password}'")
        s.must(f"GRANT EXECUTE ON {DB}.* TO pb59_pcs_owner@localhost")
        s.must(f"GRANT UPDATE, SELECT ON {DB}.lockrow TO pb59_pcs_owner@localhost")

    def server_statements(self, thread):
        """Server-side prepared statements still owned by the owner's thread (Performance Schema)."""
        out = self.sql("SELECT COUNT(*) FROM performance_schema.prepared_statements_instances "
                       f"WHERE OWNER_THREAD_ID = {int(thread)}") if thread else None
        return int(out) if out is not None else None

    def applied(self, tag):
        return self.sql(f"SELECT COUNT(*) FROM {DB}.marker WHERE tag = '{tag}'") == "1"

    # ---- one run -----------------------------------------------------------------------------------------------
    def run_case(self, build, name):
        body, mode, expect = SCENARIOS[name]
        self.n += 1
        tag = f"{name}-{build}"
        case = f"{build}/{name}"
        rec = {"case": case, "build": build, "scenario": name, "mode": mode, "tag": tag, "steps": []}
        env = dict(os.environ, ASAN_OPTIONS="handle_segv=0:handle_sigbus=0:detect_leaks=0",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        worker = Worker(self.builds[build], self.server.sock, "pb59_pcs_owner", self.password, env)
        locker = None
        thread = None

        def step(*parts, timeout=90):
            out = worker.cmd(*parts, timeout=timeout)
            rec["steps"].append(out)
            return out

        try:
            connect = step("connect")
            if not connect.get("ok"):
                self.check(case, "HARNESS_owner_connected", False, connect)
                return rec
            conn = connect["thread"]
            thread = self.thread_id(conn)
            if expect["meta"]:
                rec["meta"] = step("meta", f"CALL {DB}.p_{name}('{tag}-meta')")
            if mode == "lock_wait":
                step("query", "SET SESSION innodb_lock_wait_timeout = 1")
            if mode == "deadlock":
                step("query", "SET SESSION innodb_lock_wait_timeout = 30")
            if mode == "read_only":
                step("query", "START TRANSACTION READ ONLY")
            elif mode != "autocommit":
                step("query", "START TRANSACTION")
            if mode == "deadlock":
                step("query", f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 2")
            if mode in ("lock_wait", "deadlock"):
                locker = dm.Session(self.server.sock, "root")
                locker.q("START TRANSACTION")
                if mode == "deadlock":
                    locker.q(f"UPDATE {DB}.heavy SET v = v + 1")
                locker.q(LOCK.rstrip(";"))
            rec["before"] = self.transaction(conn)
            worker.send("read", f"CALL {DB}.p_{name}('{tag}')", "wrong" if mode == "wrong_id" else "exact")
            if mode == "kill_in_call":
                self.wait_state(conn, lambda r: r[0] == "User sleep", "User sleep")
                self.sql(f"KILL CONNECTION {int(conn)}")
            if mode == "deadlock":
                self.wait_state(conn, lambda r: r[2] not in (None, "0"), "a lock wait")
                ok, _, error = locker.q(f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 2")
                self.check(case, "HARNESS_owner_chosen_as_deadlock_victim", ok, error)
            read = worker.read()
            rec["steps"].append(read)
            rec["read"] = read
            rec["after"] = self.transaction(conn) if read.get("errno") not in (2013,) else None
            if mode == "single_use":
                rec["read_again"] = step("read_again")
            if mode == "reuse":
                rec["execute_again"] = step("execute_again")
                rec["read_again"] = step("read_again")
            step("protect")
            accepted = read.get("value") is not None and mode != "reuse"
            if mode == "fetch_extra":
                rec["control"] = step("fetch_extra", timeout=30)  # the client faults and exits here
            elif mode == "app_after_refusal":
                step("unprotect")
                step("close_stmt")
                rec["control"] = step("query", "SELECT 1")
            else:
                if accepted:
                    rec["commit"] = step("commit")
                rec["close_stmt"] = step("close_stmt")
                rec["server_statements_after_close"] = self.server_statements(thread)
            if mode != "fetch_extra":
                step("close_conn")
                step("unprotect")
        finally:
            worker.finish()
            if locker:
                locker.q("ROLLBACK")
                locker.close()
        rec["exit"] = worker.proc.returncode
        rec["stderr"] = worker.proc.stderr.read()[-4000:]
        time.sleep(0.1)
        rec["statements"] = self.statements(thread) if thread else []
        rec["server_statements_after_disconnect"] = self.server_statements(thread)
        rec["applied"] = self.applied(tag)
        rec["meta_applied"] = self.applied(f"{tag}-meta")
        self.evaluate_case(build, name, rec, expect)
        self.records.append(rec)
        return rec

    # ---- evaluation --------------------------------------------------------------------------------------------
    def evaluate_case(self, build, name, rec, expect):
        case, mode = rec["case"], rec["mode"]
        read = rec.get("read") or {}
        before, after = rec.get("before") or {}, rec.get("after")
        boundary = None
        if after is not None and before.get("event_id"):
            boundary = after.get("event_id") != before.get("event_id") or after.get("state") != "ACTIVE"
        rec["boundary"] = boundary
        names = [s[1] for s in rec["statements"]]
        sanitizer = [m for m in ("AddressSanitizer", "runtime error:", "LeakSanitizer") if m in rec["stderr"]]
        self.check(case, "HARNESS_no_sanitizer_report", not sanitizer, rec["stderr"][-600:])

        # controls first: their process is expected to end early
        if mode == "fetch_extra":
            ctl = rec.get("control") or {}
            self.check(case, "HELPER_refused_three_rows", read.get("value") is None, read)
            self.check(case, "CONTROL_fetch_into_protected_buffer_faults", ctl.get("step") == "segv" and
                       rec["exit"] == 3, f"control={ctl} exit={rec['exit']}")
            return
        if mode == "app_after_refusal":
            self.check(case, "HELPER_refused_signed", read.get("value") is None, read)
            tail = self.after_call(names)
            self.check(case, "CONTROL_statement_after_refusal_detected",
                       any(n not in CLOSE_ALLOWED for n in tail), f"after CALL: {tail}")
            return

        self.check(case, "LIFETIME_no_fault_with_storage_protected", rec["exit"] == 0 and
                   not any(s.get("step") == "segv" for s in rec["steps"]), f"exit={rec['exit']}")
        self.check(case, "LIFETIME_protect_before_close", self.ordered(rec["steps"], "protect", "close_stmt",
                                                                       "close_conn"),
                   [s.get("step") for s in rec["steps"]])
        if mode != "autocommit":
            self.check(case, "REAL_MYSQL_transaction_active_before_call", before.get("state") == "ACTIVE", before)

        want = expect["value"]
        got = read.get("value")
        self.check(case, f"HELPER_returns_{want}" if want else "HELPER_refuses", got == want, read)
        if mode in ("single_use", "reuse"):
            again = rec.get("read_again") or {}
            self.check(case, "HELPER_second_read_refused", again.get("value") is None, again)
        if mode == "reuse":
            ex = rec.get("execute_again") or {}
            self.check(case, "CLIENT_API_statement_executed_again", ex.get("rc") == 0, ex)

        meta = rec.get("meta")
        if expect["meta"] and meta is not None:
            cols = meta.get("columns") or []
            got_meta = (cols[0]["type"], cols[0]["unsigned"]) if len(cols) == 1 else cols
            self.check(case, f"CLIENT_API_metadata_type_{expect['meta'][0]}_unsigned_{expect['meta'][1]}",
                       got_meta == expect["meta"], meta)
            self.check(case, "REAL_MYSQL_probe_rolled_back", not rec["meta_applied"], rec["meta_applied"])

        if mode == "reuse":
            pass  # the second execution is the owner's own statement by design; nothing is committed
        elif want is not None:
            commit = rec.get("commit") or {}
            self.check(case, "CLIENT_API_commit_ok", commit.get("rc") == 0, commit)
            self.check(case, "REAL_MYSQL_commit_recorded_after_call",
                       "statement/sql/commit" in self.after_call(names), names)
        else:
            tail = self.after_call(names)
            self.check(case, "REAL_MYSQL_call_recorded_in_statement_history",
                       "statement/com/Execute" in names or "statement/com/Prepare" in names, names)
            self.check(case, "REAL_MYSQL_no_application_statement_after_refusal",
                       not [n for n in tail if n not in CLOSE_ALLOWED], f"after CALL: {tail}")

        close = rec.get("close_stmt") or {}
        held = rec.get("server_statements_after_close")
        if name in CLOSE_OUT_OF_SYNC:
            # The refused response is still pending. libmysqlclient refuses to send COM_STMT_CLOSE out of sync.
            self.check(case, "CLIENT_API_close_stmt_out_of_sync_2014", close.get("rc") == 1 and
                       close.get("errno") == 2014, close)
            self.check(case, "REAL_MYSQL_statement_held_until_disconnect", held == 1, held)
            self.check(case, "REAL_MYSQL_nothing_sent_after_call", not self.after_call(names),
                       self.after_call(names))
            rec["finding"] = "statement_close_not_sent_while_response_pending"
        elif mode != "kill_in_call":
            self.check(case, "CLIENT_API_close_stmt_ok", close.get("rc") == 0, close)
            self.check(case, "REAL_MYSQL_statement_released_by_close", held == 0, held)
        gone = rec.get("server_statements_after_disconnect")
        self.check(case, "REAL_MYSQL_no_statement_after_disconnect", gone in (0, None), gone)
        if expect["boundary"] is not None and after is not None:
            self.check(case, "REAL_MYSQL_boundary_inside_call" if expect["boundary"] else
                       "REAL_MYSQL_same_transaction_after_read", boundary == expect["boundary"],
                       f"before {before} after {after}")
        self.check(case, "REAL_MYSQL_readback_applied" if expect["applied"] else "REAL_MYSQL_readback_absent",
                   rec["applied"] == expect["applied"], f"applied={rec['applied']}")

        status = read.get("status")
        if name in ("unsigned_42", "unsigned_max", "unsigned_zero", "single_use"):
            self.check(case, "CLIENT_API_drained_in_transaction", status is not None and status & IN_TRANS and
                       not read.get("more_results") and not read.get("errno"), read)
        if name == "read_only_transaction":
            self.check(case, "CLIENT_API_status_in_trans_readonly", status is not None and
                       status & IN_TRANS_READONLY, read)
        if name == "autocommit_no_transaction":
            self.check(case, "CLIENT_API_status_not_in_trans", status is not None and not status & IN_TRANS, read)
        if name in ("truncation_warning", "warning_after_select"):
            self.check(case, "CLIENT_API_warning_count_nonzero", (read.get("warnings") or 0) > 0, read)
        if name in ("signal_before_select", "signal_after_select"):
            self.check(case, "CLIENT_API_errno_1644", 1644 in (read.get("errno"), read.get("stmt_errno"),
                                                                read.get("execute_errno")), read)
        if name == "lock_wait_after_select":
            self.check(case, "CLIENT_API_errno_1205", 1205 in (read.get("errno"), read.get("stmt_errno")), read)
            self.check(case, "REAL_MYSQL_partial_work_pending_after_refusal",
                       (after or {}).get("innodb_state") == "RUNNING" and
                       ((after or {}).get("rows_modified") or 0) >= 1, after)
        if name == "deadlock_after_select":
            self.check(case, "CLIENT_API_errno_1213", 1213 in (read.get("errno"), read.get("stmt_errno")), read)
            self.check(case, "REAL_MYSQL_deadlock_rolled_back", (after or {}).get("state") == "ROLLED BACK", after)
        if name.startswith("kill_"):
            self.check(case, "CLIENT_API_errno_2013_connection_failed",
                       2013 in (read.get("errno"), read.get("stmt_errno"), read.get("execute_errno")), read)
        if name in ACCEPTED_ACROSS_BOUNDARY:
            rec["finding"] = "accepted_across_transaction_boundary"
        if name in REFUSED_BUT_APPLIED:
            rec["finding"] = "refused_but_work_already_committed"

    @staticmethod
    def after_call(names):
        idx = [i for i, n in enumerate(names) if n in ("statement/com/Prepare", "statement/com/Execute")]
        return names[idx[-1] + 1:] if idx else names

    @staticmethod
    def ordered(steps, *order):
        seen = [s.get("step") for s in steps]
        try:
            positions = [seen.index(o) for o in order]
        except ValueError:
            return False
        return positions == sorted(positions)

    # ---- driver ------------------------------------------------------------------------------------------------
    def main(self):
        user, version = dm.preflight(self.args.approval, self.args.allow_root_daemon)
        self.root.mkdir(parents=True)
        self.build()
        self.server = dm.Server(self.root, user, [
            "--performance-schema-consumer-events-statements-history-long=ON",
            "--performance-schema-events-statements-history-long-size=100000",
            "--innodb-deadlock-detect=ON", "--innodb-rollback-on-timeout=OFF"])
        self.server.start()
        try:
            self.setup()
            only = self.args.only.split(",") if self.args.only else list(SCENARIOS)
            for build in self.builds:
                for name in only:
                    try:
                        self.run_case(build, name)
                    except Exception as exc:  # a crash is a failed check, never a pass
                        self.check(f"{build}/{name}", "HARNESS_run_completed", False, repr(exc))
            leftover = self.sql("SELECT COUNT(*) FROM information_schema.INNODB_TRX")
            self.check("suite", "REAL_MYSQL_no_transaction_left_open", leftover == "0", leftover)
        finally:
            self.server.stop()
        self.report(version)

    def report(self, version):
        failed = [c for c in self.checks if not c["ok"]]
        summary = {"checks": len(self.checks), "failed": len(failed), "runs": len(self.records), "by_class": {}}
        for c in self.checks:
            key = c["check"].split("_")[0]
            summary["by_class"][key] = summary["by_class"].get(key, 0) + 1
        sources = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                   for p in [HERE / "run_pcs_check.py", HERE / "pcs_client.cpp", HERE / "run_call_conformance.py",
                             HERE / "disposable_mysql.py"]}
        report = {"release_acceptance": False, "approval": self.args.approval, "mysqld": version, "pin": PIN,
                  "pinned_blobs": self.pinned, "client_source_sha256": self.client_sha, "source_sha256": sources,
                  "checks": self.checks, "runs": self.records, "summary": summary}
        path = self.root / "pcs_check_report.json"
        path.write_text(json.dumps(report, indent=1, default=str) + "\n")
        table = self.root / "pcs_check_table.md"
        table.write_text(results_table(self.records))
        print(json.dumps(summary, indent=1))
        print(f"report: {path} sha256 {hashlib.sha256(path.read_bytes()).hexdigest()}")
        print(f"table: {table} sha256 {hashlib.sha256(table.read_bytes()).hexdigest()}")
        sys.exit(1 if failed else 0)


def results_table(records):
    lines = ["# PreparedCallScalarStorage on MySQL 8.0.46: wire shape, continuity, effect", "",
             "Wire shape is Read()'s return. Continuity is the oracle's Performance Schema transaction of the "
             "owner's thread before and after Read() (same EVENT_ID and ACTIVE = same transaction). Effect is the "
             "marker readback after COMMIT (accepted) or close without COMMIT (refused). Lifetime: storage pages "
             "were PROT_NONE from after Read() until both handles were closed.", "",
             "| Build | Scenario | Read() | errno | status | continuity | effect | after CALL | stmt close | "
             "lifetime |",
             "|---|---|---|---|---|---|---|---|---|---|"]
    for r in records:
        read = r.get("read") or {}
        before, after = r.get("before") or {}, r.get("after")
        if after is None:
            cont = "connection gone"
        else:
            same = after.get("event_id") == before.get("event_id")
            cont = f"{'same' if same else 'NEW'} EVENT_ID, {after.get('state')}"
        tail = Run.after_call([s[1] for s in r.get("statements", [])])
        tail = ", ".join(n.split("/")[-1] for n in tail) or "-"
        errno = read.get("errno") or read.get("stmt_errno") or read.get("execute_errno") or 0
        if r["mode"] in ("fetch_extra", "app_after_refusal"):
            life = f"control: {(r.get('control') or {}).get('step')} exit {r.get('exit')}"
        else:
            life = "no fault" if r.get("exit") == 0 else f"exit {r.get('exit')}"
        lines.append(f"| {r['build']} | {r['scenario']} | {read.get('value') or 'refused'} | {errno} | "
                     f"{read.get('status')} | {cont} | {'applied' if r.get('applied') else 'absent'} | {tail} | "
                     f"{close_text(r)} | {life} |")
    return "\n".join(lines) + "\n"


def close_text(r):
    close = r.get("close_stmt")
    if not close:
        return "-"
    held = r.get("server_statements_after_close")
    return f"rc {close.get('rc')} errno {close.get('errno')}, server holds {held}"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True, help="new directory for the disposable server and evidence")
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True, help="a git checkout that contains the pinned commit")
    parser.add_argument("--builds", default="plain,asan_ubsan")
    parser.add_argument("--only", help="comma-separated scenarios (development)")
    parser.add_argument("--client-source", help="a different pcs_client.cpp (negative runs)")
    parser.add_argument("--mutant-header", help="mutant runs only: a weakened copy of the pinned header")
    args = parser.parse_args()
    if pathlib.Path(args.root).exists():
        dm.die(f"{args.root} already exists")
    Run(args).main()


if __name__ == "__main__":
    main()
