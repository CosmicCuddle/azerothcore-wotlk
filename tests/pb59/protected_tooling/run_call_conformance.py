#!/usr/bin/env python3
"""TEST-ONLY: prepared CALL conformance fixture for the PB59 protected-operation integration (tooling task C).

Each scenario is a stored procedure on a disposable MySQL 8.0.46. Every procedure first inserts a marker row tagged
with the run, so an independent root readback shows whether the work was applied. Each scenario is run three times,
each on a fresh connection driven by call_client (real libmysqlclient):

  trace   records every API return (prepare, execute, metadata, store, fetch, next_result, errno, SQLSTATE, server
          status) and then closes without COMMIT. This is the native client API evidence and the sequence table.
  strict  the test's reference consumer (harness interpretation). It sends COMMIT only after accepting the result.
  naive   negative control. It sends COMMIT whenever it saw a first value.

Independent evidence comes from the root oracle on separate connections: the marker readback, the worker thread's
Performance Schema transaction (EVENT_ID, STATE) and InnoDB transaction (state, rows modified) before and after the
CALL, and the Performance Schema statement history for the worker thread, which proves that nothing was sent after a
poisoned result. Concurrency (lock wait, deadlock, KILL) is driven by a second root session. Lost COMMIT
acknowledgements use the unchanged COMMIT relay from commit_proxy.py.

Check prefixes: CLIENT_API (a libmysqlclient return seen by the client), REAL_MYSQL (server state read back by the
oracle), HARNESS (this harness's interpretation), NEGATIVE (the naive control). Nothing here is a production adapter.
"""
import argparse
import hashlib
import json
import os
import pathlib
import queue
import secrets
import subprocess
import sys
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import commit_proxy as cp  # noqa: E402
import disposable_mysql as dm  # noqa: E402

DB = "pb59_call"
LONGLONG, NEWDECIMAL, VAR_STRING, NULL_TYPE = 8, 246, 253, 6
IN_TRANS = 1
MARK = f"INSERT INTO {DB}.marker (tag) VALUES (t);"
SCALAR = "SELECT CAST(7 AS SIGNED) AS v;"
SIGNAL = "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'pb59 refusal';"

# name: (procedure body, trace bind, concurrency, expectations)
#   strict: the strict consumer's verdict and stage ("accepted" or the stage it poisons at)
#   applied: whether the strict run's marker is committed in the end
#   boundary: whether the oracle sees the worker's transaction end or restart inside the CALL
#   api: (API whose return carries the error, errno) for the trace run; None when every return is clean
#   naive_false: whether the naive control reports success although strict refuses, the work is not applied, or a
#                transaction boundary fell inside the CALL
#   kept: whether work survives although the client never sent COMMIT (trace run: closes without COMMIT)
SCENARIOS = {
    "scalar_status": (MARK + SCALAR, "longlong", None,
                      dict(strict="accepted", applied=True, boundary=False, api=None, naive_false=False)),
    "null_scalar": (MARK + "SELECT CAST(NULL AS SIGNED) AS v;", "longlong", None,
                    dict(strict="fetch", applied=False, boundary=False, api=None, naive_false=True)),
    "null_type": (MARK + "SELECT NULL AS v;", "longlong", None,
                  dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=True)),
    "string_type": (MARK + "SELECT '7' AS v;", "longlong", None,
                    dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=True)),
    "decimal_overflow": (MARK + "SELECT CAST(99999999999999999999999 AS DECIMAL(30,0)) AS v;", "longlong", None,
                         dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=True)),
    "string_truncation": (MARK + "SELECT 'abcdefgh' AS v;", "string4", None,
                          dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=True)),
    "two_columns": (MARK + "SELECT CAST(7 AS SIGNED) AS v, CAST(8 AS SIGNED) AS w;", "longlong", None,
                    dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=True)),
    "zero_rows": (MARK + "SELECT CAST(7 AS SIGNED) AS v FROM DUAL WHERE FALSE;", "longlong", None,
                  dict(strict="rows", applied=False, boundary=False, api=None, naive_false=False)),
    "two_rows": (MARK + "SELECT CAST(7 AS SIGNED) AS v UNION ALL SELECT CAST(8 AS SIGNED);", "longlong", None,
                 dict(strict="rows", applied=False, boundary=False, api=None, naive_false=True)),
    "extra_result_set": (MARK + SCALAR + "SELECT CAST(8 AS SIGNED) AS w;", "longlong", None,
                         dict(strict="status", applied=False, boundary=False, api=None, naive_false=True)),
    "no_result_set": (MARK, "longlong", None,
                      dict(strict="metadata", applied=False, boundary=False, api=None, naive_false=False)),
    "signal_before_select": (MARK + SIGNAL + SCALAR, "longlong", None,
                             dict(strict="execute", applied=False, boundary=False,
                                  api=("mysql_stmt_execute", 1644), naive_false=False)),
    "signal_after_select": (MARK + SCALAR + SIGNAL, "longlong", None,
                            dict(strict="status", applied=False, boundary=False,
                                 api=("mysql_stmt_next_result", 1644), naive_false=True)),
    "missing_routine": (None, "longlong", None,
                        dict(strict="prepare", applied=False, boundary=False,
                             api=("mysql_stmt_prepare", 1305), naive_false=False)),
    "no_execute_privilege": (None, "longlong", None,
                             dict(strict="prepare", applied=False, boundary=False,
                                  api=("mysql_stmt_prepare", 1370), naive_false=False)),
    "lock_wait_after_select": (MARK + SCALAR + f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 1;", "longlong",
                               "lock_wait",
                               dict(strict="status", applied=False, boundary=False,
                                    api=("mysql_stmt_next_result", 1205), naive_false=True)),
    "deadlock_after_select": (MARK + SCALAR + f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 1;", "longlong",
                              "deadlock",
                              dict(strict="status", applied=False, boundary=True,
                                   api=("mysql_stmt_next_result", 1213), naive_false=True)),
    "kill_before_result": (MARK + "DO SLEEP(60);" + SCALAR, "longlong", "kill_in_call",
                           dict(strict="execute", applied=False, boundary=None,
                                api=("mysql_stmt_execute", 2013), naive_false=False)),
    "kill_during_drain": (MARK + SCALAR + "DO SLEEP(60);", "longlong", "kill_in_call",
                          dict(strict="status", applied=False, boundary=None,
                               api=("mysql_stmt_next_result", 2013), naive_false=False)),
    "kill_after_drain": (MARK + SCALAR, "longlong", "kill_before_commit",
                         dict(strict="accepted", applied=False, boundary=False, api=None, naive_false=False)),
    "lost_ack_applied": (MARK + SCALAR, "longlong", "relay_applied",
                         dict(strict="accepted", applied=True, boundary=False, api=None, naive_false=False)),
    "lost_ack_not_applied": (MARK + SCALAR, "longlong", "relay_not_applied",
                             dict(strict="accepted", applied=False, boundary=False, api=None, naive_false=False)),
    "internal_commit": (MARK + "COMMIT;" + SCALAR, "longlong", None,
                        dict(strict="transaction", applied=True, boundary=True, api=None, naive_false=True)),
    "internal_commit_restart": (MARK + "COMMIT; START TRANSACTION;" + SCALAR, "longlong", None,
                                dict(strict="accepted", applied=True, boundary=True, api=None, naive_false=True)),
    "implicit_ddl": (MARK + f"ALTER TABLE {DB}.ddl_target COMMENT = 'pb59';" + SCALAR, "longlong", None,
                     dict(strict="transaction", applied=True, boundary=True, api=None, naive_false=True)),
    "implicit_start_transaction": (MARK + "START TRANSACTION;" + SCALAR, "longlong", None,
                                   dict(strict="accepted", applied=True, boundary=True, api=None, naive_false=True)),
}
# The reason the strict consumer must give, so a refusal at the right stage for the wrong reason still fails.
STRICT_REASON = {
    "null_scalar": "NULL scalar", "null_type": "got type 6", "string_type": "got type 253",
    "decimal_overflow": "got type 246", "string_truncation": "got type 253",
    "two_columns": "expected one column, got 2",
    "zero_rows": "expected one row, got 0", "two_rows": "expected one row, got 2",
    "extra_result_set": "an extra result set", "no_result_set": "expected one column, got 0",
    "signal_before_select": "execute failed", "signal_after_select": "error after the scalar",
    "missing_routine": "prepare failed", "no_execute_privilege": "prepare failed",
    "lock_wait_after_select": "error after the scalar", "deadlock_after_select": "error after the scalar",
    "kill_before_result": "execute failed", "kill_during_drain": "error after the scalar",
    "internal_commit": "SERVER_STATUS_IN_TRANS cleared", "implicit_ddl": "SERVER_STATUS_IN_TRANS cleared",
}
KEPT_WITHOUT_COMMIT = {"internal_commit", "internal_commit_restart", "implicit_ddl", "implicit_start_transaction"}


class Worker:
    """One call_client process: one libmysqlclient connection, one JSON line per command."""

    def __init__(self, binary, sock, user, password):
        env = dict(os.environ, PB59_CALL_PASSWORD=password)
        self.proc = subprocess.Popen([str(binary), str(sock), user], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, env=env)
        self.lines = queue.Queue()
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for line in self.proc.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send(self, *parts):
        self.proc.stdin.write("\t".join(parts) + "\n")
        self.proc.stdin.flush()

    def read(self, timeout=90):
        try:
            line = self.lines.get(timeout=timeout)
        except queue.Empty:
            return {"step": "timeout"}
        return json.loads(line) if line else {"step": "eof"}

    def cmd(self, *parts, timeout=90):
        self.send(*parts)
        return self.read(timeout)

    def finish(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()


class Run:
    def __init__(self, args):
        self.args, self.root = args, pathlib.Path(args.root)
        self.checks, self.records, self.n = [], [], 0

    def check(self, case, name, ok, detail=""):
        self.checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:400]})
        if not ok:
            print(f"    FAIL {case} {name}: {str(detail)[:300]}")

    # ---- oracle -------------------------------------------------------------------------------------------------
    def sql(self, statement):
        return self.server.sql(statement)

    def thread_id(self, connection):
        out = self.sql(f"SELECT THREAD_ID FROM performance_schema.threads WHERE PROCESSLIST_ID = {int(connection)}")
        return int(out) if out else None

    def transaction(self, connection):
        """Oracle view of the worker's transaction: P_S current transaction event and InnoDB transaction."""
        time.sleep(0.25)  # information_schema.INNODB_TRX is served from a cache refreshed at most every 100 ms
        ps = self.sql("SELECT e.EVENT_ID, e.STATE FROM performance_schema.threads t JOIN "
                      "performance_schema.events_transactions_current e USING (THREAD_ID) "
                      f"WHERE t.PROCESSLIST_ID = {int(connection)}")
        innodb = self.sql("SELECT trx_state, trx_rows_modified FROM information_schema.INNODB_TRX "
                          f"WHERE trx_mysql_thread_id = {int(connection)}")
        event = ps.split("\t") if ps else [None, None]
        trx = innodb.split("\t") if innodb else [None, None]
        return {"event_id": event[0], "state": event[1], "innodb_state": trx[0],
                "rows_modified": int(trx[1]) if trx[1] is not None else None}

    def statements(self, thread):
        """Top-level statement events of the worker thread, in order (P_S statement history, long)."""
        out = self.sql("SELECT EVENT_ID, EVENT_NAME, IFNULL(LEFT(REPLACE(SQL_TEXT, '\\n', ' '), 80), '') FROM "
                       "performance_schema.events_statements_history_long "
                       f"WHERE THREAD_ID = {int(thread)} AND (NESTING_EVENT_TYPE IS NULL OR "
                       "NESTING_EVENT_TYPE = 'TRANSACTION') ORDER BY EVENT_ID")
        return [line.split("\t") for line in out.splitlines()] if out else []

    def applied(self, tag):
        return self.sql(f"SELECT COUNT(*) FROM {DB}.marker WHERE tag = '{tag}'") == "1"

    def wait_state(self, connection, predicate, what, timeout=20):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            row = self.sql("SELECT IFNULL(p.STATE, ''), IFNULL(t.trx_state, '') FROM information_schema.PROCESSLIST p "
                           "LEFT JOIN information_schema.INNODB_TRX t ON t.trx_mysql_thread_id = p.ID "
                           f"WHERE p.ID = {int(connection)}")
            waits = self.sql("SELECT COUNT(*) FROM performance_schema.data_lock_waits w JOIN "
                             "performance_schema.threads t ON t.THREAD_ID = w.REQUESTING_THREAD_ID "
                             f"WHERE t.PROCESSLIST_ID = {int(connection)}")
            if row is not None and predicate(row.split("\t") + [waits]):
                return True
            time.sleep(0.05)
        print(f"    harness: worker {connection} never reached {what}")
        return False

    # ---- setup --------------------------------------------------------------------------------------------------
    def setup(self):
        s = self.server
        s.must(f"CREATE DATABASE {DB}")
        s.must(f"CREATE DATABASE {DB}_denied")
        s.must(f"CREATE TABLE {DB}.marker (tag VARCHAR(64) PRIMARY KEY)")
        s.must(f"CREATE TABLE {DB}.lockrow (id INT PRIMARY KEY, v INT NOT NULL)")
        s.must(f"INSERT INTO {DB}.lockrow VALUES (1, 0), (2, 0)")
        s.must(f"CREATE TABLE {DB}.heavy (id INT PRIMARY KEY, v INT NOT NULL)")
        s.must(f"INSERT INTO {DB}.heavy SELECT n, 0 FROM (WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL "
               "SELECT n + 1 FROM r WHERE n < 300) SELECT n FROM r) x")
        s.must(f"CREATE TABLE {DB}.ddl_target (id INT PRIMARY KEY)")
        for name, (body, _, _, _) in SCENARIOS.items():
            if body:
                s.must(f"DELIMITER //\nCREATE PROCEDURE {DB}.p_{name}(t VARCHAR(64)) BEGIN {body} END//")
        s.must(f"DELIMITER //\nCREATE PROCEDURE {DB}_denied.p_denied(t VARCHAR(64)) BEGIN {MARK + SCALAR} END//")
        self.password = secrets.token_hex(16)
        s.must(f"CREATE USER pb59_call_worker@localhost IDENTIFIED BY '{self.password}'")
        s.must(f"GRANT EXECUTE ON {DB}.* TO pb59_call_worker@localhost")
        s.must(f"GRANT UPDATE, SELECT ON {DB}.lockrow TO pb59_call_worker@localhost")

    def call_sql(self, name, tag):
        if name == "missing_routine":
            return f"CALL {DB}.p_absent('{tag}')"
        if name == "no_execute_privilege":
            return f"CALL {DB}_denied.p_denied('{tag}')"
        return f"CALL {DB}.p_{name}('{tag}')"

    # ---- one run --------------------------------------------------------------------------------------------------
    def run_one(self, name, consumer):
        body, trace_bind, concurrency, expect = SCENARIOS[name]
        self.n += 1
        tag = f"{name}-{consumer}"
        case = f"{name}/{consumer}"
        bind = trace_bind if consumer == "trace" else "longlong"
        relay = None
        sock = self.server.sock
        if concurrency in ("relay_applied", "relay_not_applied") and consumer != "trace":
            relay = cp.Proxy(self.root / f"relay-{self.n}.sock", self.server.sock,
                             "applied" if concurrency == "relay_applied" else "not_applied", ["commit"])
            sock = relay.path
        locker = None
        record = {"case": case, "scenario": name, "consumer": consumer, "tag": tag}
        worker = Worker(self.binary, sock, "pb59_call_worker", self.password)
        try:
            connect = worker.cmd("connect")
            record["connect"] = connect
            if not connect.get("ok"):
                self.check(case, "HARNESS_worker_connected", False, connect)
                return record
            conn = connect["thread"]
            thread = self.thread_id(conn)
            if concurrency == "lock_wait":
                worker.cmd("query", "SET SESSION innodb_lock_wait_timeout = 1")
            if concurrency == "deadlock":
                worker.cmd("query", "SET SESSION innodb_lock_wait_timeout = 30")
            worker.cmd("query", "START TRANSACTION")
            if concurrency == "deadlock":
                worker.cmd("query", f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 2")
            if concurrency in ("lock_wait", "deadlock"):
                locker = dm.Session(self.server.sock, "root")
                locker.q("START TRANSACTION")
                if concurrency == "deadlock":
                    locker.q(f"UPDATE {DB}.heavy SET v = v + 1")
                locker.q(f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 1")
            record["before"] = self.transaction(conn)
            worker.send("call", consumer, bind, self.call_sql(name, tag))
            if concurrency == "kill_in_call":
                self.wait_state(conn, lambda r: r[0] == "User sleep", "User sleep")
                self.sql(f"KILL CONNECTION {int(conn)}")
            if concurrency == "deadlock":
                self.wait_state(conn, lambda r: r[2] not in (None, "0"), "a lock wait")
                ok, _, error = locker.q(f"UPDATE {DB}.lockrow SET v = v + 1 WHERE id = 2")
                record["locker_deadlock_update"] = {"ok": ok, "error": error}
                self.check(case, "HARNESS_worker_chosen_as_deadlock_victim", ok, error)
            call = worker.read()
            record["call"] = call
            record["after"] = self.transaction(conn) if call.get("open") else None
            commit = None
            wants_commit = (consumer == "strict" and call.get("verdict") == "accepted") or \
                           (consumer == "naive" and call.get("verdict") == "success")
            if wants_commit:
                if concurrency == "kill_before_commit":
                    self.sql(f"KILL CONNECTION {int(conn)}")
                    time.sleep(0.2)
                commit = worker.cmd("commit")
            elif consumer == "strict":
                # The strict consumer is poisoned: asking it to commit must send nothing.
                commit = worker.cmd("commit")
            record["commit"] = commit
            record["close"] = worker.cmd("close")
        finally:
            worker.finish()
            if locker:
                locker.q("ROLLBACK")
                locker.close()
        time.sleep(0.1)
        record["statements"] = self.statements(thread) if thread else []
        record["applied"] = self.applied(tag)
        if relay:
            record["relay_outcome"] = relay.outcome("commit")
            record["relay_events"] = [(e["kind"], e["detail"]) for e in relay.events]
            relay.close()
        self.evaluate(name, consumer, record, expect)
        self.records.append(record)
        return record

    # ---- evaluation -------------------------------------------------------------------------------------------------
    def evaluate(self, name, consumer, rec, expect):
        case = rec["case"]
        call = rec.get("call", {})
        events = call.get("events", [])
        errors = [(e["api"], e.get("errno")) for e in events if e.get("errno")]
        before, after = rec.get("before") or {}, rec.get("after")
        statements = rec.get("statements", [])
        boundary = None
        if after is not None and before.get("event_id"):
            boundary = after.get("event_id") != before.get("event_id") or after.get("state") != "ACTIVE"
        rec["boundary"] = boundary
        self.check(case, "REAL_MYSQL_transaction_active_before_call",
                   before.get("state") == "ACTIVE" or name in ("missing_routine", "no_execute_privilege"), before)

        if consumer == "trace":
            api = expect["api"]
            if api is None:
                self.check(case, "CLIENT_API_no_error_return", not errors, errors)
            else:
                self.check(case, f"CLIENT_API_{api[0]}_errno_{api[1]}", errors[:1] == [api], errors)
            kept = name in KEPT_WITHOUT_COMMIT
            self.check(case, "REAL_MYSQL_work_kept_without_commit" if kept else "REAL_MYSQL_work_absent_without_commit",
                       rec["applied"] == kept, f"applied={rec['applied']} (no COMMIT was sent)")
            if expect["boundary"] is not None and after is not None:
                self.check(case, "REAL_MYSQL_transaction_boundary_inside_call", boundary == expect["boundary"],
                           f"before {before} after {after}")
            self.trace_facts(name, rec)
            return

        if consumer == "strict":
            verdict, stage = call.get("verdict"), call.get("stage")
            want = expect["strict"]
            got = "accepted" if verdict == "accepted" else stage
            self.check(case, f"HARNESS_strict_{want}", got == want, f"{verdict} at {stage}: {call.get('reason')}")
            if name in STRICT_REASON:
                self.check(case, "HARNESS_strict_reason", STRICT_REASON[name] in (call.get("reason") or ""),
                           f"want {STRICT_REASON[name]!r}, got {call.get('reason')!r}")
            commit = rec.get("commit") or {}
            if verdict != "accepted":
                self.check(case, "HARNESS_strict_poisoned_sends_no_commit", commit.get("sent") is False, commit)
                self.check(case, "CLIENT_API_strict_closed_on_poison",
                           any(e["api"] == "mysql_close" for e in events) or not call.get("open", True), events[-2:])
                self.no_statement_after_call(case, statements)
            if after is not None and expect["boundary"] is not None:
                self.check(case, "REAL_MYSQL_transaction_boundary_inside_call", boundary == expect["boundary"],
                           f"before {before} after {after}")
            self.check(case, "REAL_MYSQL_readback_applied" if expect["applied"] else "REAL_MYSQL_readback_absent",
                       rec["applied"] == expect["applied"], f"applied={rec['applied']}")
            client = self.client_outcome(call, commit)
            rec["client_outcome"] = client
            truth = "applied" if rec["applied"] else "not_applied"
            rec["interpretation"] = self.interpret(client, truth, boundary)
            if client == "success":
                self.check(case, "HARNESS_success_only_when_applied", rec["applied"], rec["interpretation"])
                self.check(case, "REAL_MYSQL_commit_statement_recorded",
                           "statement/sql/commit" in [s[1] for s in statements], [s[1] for s in statements])
            if client == "refused" and not rec["applied"]:
                self.check(case, "HARNESS_refusal_proven_no_commit_sent_and_absent", commit.get("sent") is False,
                           commit)
            if name.startswith(("kill_after", "lost_ack")):
                self.check(case, "CLIENT_API_commit_unacknowledged", client == "unconfirmed", commit)
            if rec.get("relay_outcome") is not None:
                ok, reason = rec["relay_outcome"]
                self.check(case, "RELAY_outcome_exactly_one_commit_fault", ok, reason)
            return

        # naive negative control
        verdict = call.get("verdict")
        commit = rec.get("commit") or {}
        claimed = verdict == "success" and commit.get("rc") == 0
        false_success = claimed and (expect["strict"] != "accepted" or not rec["applied"] or expect["boundary"])
        rec["naive_false_success"] = false_success
        self.check(case, "NEGATIVE_naive_false_success" if expect["naive_false"] else "NEGATIVE_naive_no_false_success",
                   false_success == expect["naive_false"],
                   f"verdict={verdict} commit={commit} applied={rec['applied']}")

    def trace_facts(self, name, rec):
        """Scenario-specific facts from the native API trace and the server."""
        case, events = rec["case"], rec["call"].get("events", [])
        meta = [e for e in events if e["api"] == "mysql_stmt_result_metadata"]
        fetch = [e for e in events if e["api"] == "mysql_stmt_fetch"]
        types = [c["type"] for c in meta[0]["columns"]] if meta and meta[0].get("columns") else []
        want_type = {"scalar_status": [LONGLONG], "null_scalar": [LONGLONG], "null_type": [NULL_TYPE],
                     "string_type": [VAR_STRING], "decimal_overflow": [NEWDECIMAL],
                     "string_truncation": [VAR_STRING], "two_columns": [LONGLONG, LONGLONG]}.get(name)
        if want_type:
            self.check(case, f"CLIENT_API_metadata_types_{want_type}", types == want_type, types)
        if name == "null_scalar":
            self.check(case, "CLIENT_API_fetch_ok_with_is_null",
                       fetch and fetch[0]["rc"] == 0 and fetch[0]["columns"][0]["is_null"], fetch[:1])
        if name in ("decimal_overflow", "string_truncation"):
            self.check(case, "CLIENT_API_fetch_MYSQL_DATA_TRUNCATED_with_error_flag",
                       fetch and fetch[0]["rc"] == 101 and fetch[0]["columns"][0]["error"], fetch[:1])
        if name == "string_type":
            self.check(case, "CLIENT_API_string_converted_to_longlong_without_error",
                       fetch and fetch[0]["rc"] == 0 and fetch[0]["columns"][0]["value"] == 7, fetch[:1])
        rows = [e["value"] for e in events if e["api"] == "mysql_stmt_num_rows"]
        if name in ("zero_rows", "two_rows"):
            self.check(case, "CLIENT_API_num_rows", rows[:1] == [0 if name == "zero_rows" else 2], rows)
        sets = [e["value"] for e in events if e["api"] == "mysql_stmt_field_count"]
        if name == "extra_result_set":
            self.check(case, "CLIENT_API_field_counts_1_1_0", sets == [1, 1, 0], sets)
        if name == "scalar_status":
            self.check(case, "CLIENT_API_field_counts_1_0", sets == [1, 0], sets)
            nexts = [e["rc"] for e in events if e["api"] == "mysql_stmt_next_result"]
            self.check(case, "CLIENT_API_next_result_0_then_minus_1", nexts == [0, -1], nexts)
        if name == "no_result_set":
            self.check(case, "CLIENT_API_field_counts_0", sets == [0], sets)
        after = rec.get("after") or {}
        if name in ("signal_before_select", "signal_after_select", "lock_wait_after_select"):
            self.check(case, "REAL_MYSQL_partial_work_pending_in_open_transaction",
                       after.get("innodb_state") == "RUNNING" and (after.get("rows_modified") or 0) >= 1, after)
        if name == "deadlock_after_select":
            self.check(case, "REAL_MYSQL_deadlock_rolled_back_transaction",
                       after.get("state") == "ROLLED BACK" and not after.get("innodb_state") and not rec["applied"],
                       after)

    def no_statement_after_call(self, case, statements):
        """After the CALL, the poisoned worker thread must show no further statement (only the session's Quit)."""
        names = [s[1] for s in statements]
        idx = [i for i, n in enumerate(names) if n in ("statement/com/Prepare", "statement/com/Execute")]
        self.check(case, "REAL_MYSQL_call_recorded_in_statement_history", bool(idx), names)
        tail = names[idx[-1] + 1:] if idx else names
        extra = [n for n in tail if n != "statement/com/Quit"]
        self.check(case, "REAL_MYSQL_no_statement_after_poisoned_call", bool(idx) and not extra,
                   f"after CALL: {tail}; all: {names}")

    @staticmethod
    def client_outcome(call, commit):
        if call.get("verdict") != "accepted":
            return "refused"
        if commit and commit.get("sent") and commit.get("rc") == 0:
            return "success"
        return "unconfirmed"

    @staticmethod
    def interpret(client, truth, boundary):
        if client == "success":
            return "applied" if truth == "applied" and not boundary else f"success_but_{truth}_boundary={boundary}"
        if client == "refused":
            return "proven_refusal" if truth == "not_applied" else "refusal_not_proven_work_applied"
        return f"uncertain_resolved_by_readback_{truth}"

    # ---- driver ---------------------------------------------------------------------------------------------------
    def build(self):
        source = pathlib.Path(self.args.client_source or HERE / "call_client.cpp")
        self.binary = self.root / "call_client"
        flags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout
        libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout
        r = subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", *flags.split(), str(source),
                            "-o", str(self.binary), *libs.split()], capture_output=True, text=True)
        if r.returncode:
            dm.die(f"call_client did not compile: {r.stderr[:2000]}")
        self.client_sha = hashlib.sha256(source.read_bytes()).hexdigest()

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
            for name in SCENARIOS:
                for consumer in ("trace", "strict", "naive"):
                    try:
                        self.run_one(name, consumer)
                    except Exception as exc:  # a crash is a failed check, never a pass
                        self.check(f"{name}/{consumer}", "HARNESS_run_completed", False, repr(exc))
            leftover = self.sql("SELECT COUNT(*) FROM information_schema.INNODB_TRX")
            self.check("suite", "REAL_MYSQL_no_transaction_left_open", leftover == "0", leftover)
        finally:
            self.server.stop()
        self.report(version)

    def report(self, version):
        failed = [c for c in self.checks if not c["ok"]]
        summary = {"checks": len(self.checks), "failed": len(failed), "runs": len(self.records),
                   "by_class": {}}
        for c in self.checks:
            key = c["check"].split("_")[0]
            summary["by_class"][key] = summary["by_class"].get(key, 0) + 1
        sources = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                   for p in sorted(HERE.glob("*.py")) + sorted(HERE.glob("*.cpp"))}
        report = {"release_acceptance": False, "approval": self.args.approval, "mysqld": version,
                  "client_source_sha256": self.client_sha, "source_sha256": sources, "checks": self.checks,
                  "runs": self.records, "summary": summary}
        path = self.root / "call_conformance_report.json"
        path.write_text(json.dumps(report, indent=1, default=str) + "\n")
        table = self.root / "call_conformance_table.md"
        table.write_text(sequence_table(self.records))
        print(json.dumps(summary, indent=1))
        print(f"report: {path} sha256 {hashlib.sha256(path.read_bytes()).hexdigest()}")
        print(f"table: {table} sha256 {hashlib.sha256(table.read_bytes()).hexdigest()}")
        sys.exit(1 if failed else 0)


def compact(events):
    """One token per API call: name(rc|value)[errno]. Status flags show T when SERVER_STATUS_IN_TRANS is set."""
    short = {"mysql_stmt_prepare": "prepare", "mysql_stmt_param_count": "params", "mysql_stmt_execute": "execute",
             "mysql_stmt_field_count": "fields", "mysql_stmt_result_metadata": "meta",
             "mysql_stmt_bind_result": "bind", "mysql_stmt_store_result": "store", "mysql_stmt_num_rows": "rows",
             "mysql_stmt_fetch": "fetch", "mysql_stmt_next_result": "next", "mysql_stmt_affected_rows": "affected",
             "mysql_stmt_close": "close", "mysql_close": "mysql_close"}
    out = []
    for e in events:
        name = short.get(e["api"], e["api"])
        if name == "meta":
            arg = ",".join(str(c["type"]) for c in e.get("columns") or [])
        elif name == "fetch":
            cols = e.get("columns") or []
            arg = f"{e['rc']}:" + ",".join(
                "NULL" if c["is_null"] else f"{c['value']}{'!' if c['error'] else ''}" for c in cols)
        elif "rc" in e:
            arg = str(e["rc"])
        elif "value" in e:
            arg = str(e["value"])
        else:
            arg = ""
        if name in ("bind", "close", "params"):
            continue
        token = f"{name}({arg})"
        if e.get("errno"):
            token += f"[{e['errno']}/{e.get('sqlstate')}]"
        if name in ("execute", "next") and "status" in e:
            token += "T" if e["status"] & IN_TRANS else "-"
        out.append(token)
    return " ".join(out)


def sequence_table(records):
    by = {}
    for r in records:
        by.setdefault(r["scenario"], {})[r["consumer"]] = r
    lines = ["# Prepared CALL conformance: observed sequences", "",
             "Native client API evidence (trace column) is libmysqlclient's own return values. `T`/`-` after "
             "execute/next is SERVER_STATUS_IN_TRANS. `!` marks a column whose bind error flag was set. The other "
             "columns are oracle readback and harness interpretation.", "",
             "| Scenario | trace: libmysqlclient sequence | oracle after CALL (P_S state, InnoDB rows) | "
             "unacked work kept | strict | strict outcome | naive |",
             "|---|---|---|---|---|---|---|"]
    for name, runs in by.items():
        t, s, n = runs.get("trace", {}), runs.get("strict", {}), runs.get("naive", {})
        after = t.get("after") or {}
        oracle = f"{after.get('state')}, {after.get('innodb_state')}/{after.get('rows_modified')}" if after \
            else "connection gone"
        sc = s.get("call", {})
        strict = "accepted" if sc.get("verdict") == "accepted" else f"poisoned at {sc.get('stage')}"
        naive = "false success" if n.get("naive_false_success") else (n.get("call", {}).get("verdict") or "-")
        lines.append(f"| {name} | `{compact(t.get('call', {}).get('events', []))}` | {oracle} | "
                     f"{'yes' if t.get('applied') else 'no'} | {strict} | {s.get('interpretation')} | {naive} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True, help="new directory for the disposable server and evidence")
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--client-source", help="mutant runs: a different call_client.cpp")
    args = parser.parse_args()
    if pathlib.Path(args.root).exists():
        dm.die(f"{args.root} already exists")
    Run(args).main()


if __name__ == "__main__":
    main()
