#!/usr/bin/env python3
"""TEST-ONLY: two-session check of CS01's #279 inert two-stage marker handoff sketch on a disposable MySQL 8.0.46.

The pinned sketch (`schema.design.sql.in`) is read from the commit, blob-checked and loaded verbatim. Nothing here is
a production routine, grant, custody table or marker. Worker and issuer are synthetic test accounts with table grants
chosen for this test only. Every case reports what each session got back separately from the root oracle's rows,
InnoDB locks and lock waits (`performance_schema.data_locks`, `data_lock_waits`, `information_schema.innodb_trx`).
"""
import argparse
import hashlib
import json
import queue
import re
import secrets
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from disposable_mysql import Server, Session, die, error_code, preflight  # noqa: E402

PIN = "16dfd713819f3ffa069212427df035c42f727761"
FIXTURE = "tests/pb59/fixtures/mysql_marker_native"
PINNED = {
    "HANDOFF_CONTRACT.md": "5fc8dc95e8876055fa0ccd2bf62af3d18030a79d",
    "schema.design.sql.in": "8281280bace0835b81b51bb3eea13565a853fadf",
}
DB = "pb59_marker_handoff_fixture"
RES, STORE, ACK, FA, EFF = ("fixture_reservation", "fixture_store", "fixture_lock_ack",
                            "fixture_final_authorization", "fixture_marker_effect")
WAIT = 20  # innodb_lock_wait_timeout; every block in this suite is released explicitly well before it
FORBIDDEN = {"grant": r"\bGRANT\b", "create_user_or_role": r"\bCREATE\s+(USER|ROLE)\b",
             "routine": r"\b(PROCEDURE|FUNCTION|TRIGGER)\b", "event": r"\bCREATE\s+EVENT\b",
             "foreign_key": r"\b(FOREIGN\s+KEY|REFERENCES)\b",
             "real_tables": r"\b(character_\w+|item_instance|pb59_custody\w*|acore_\w+)\b"}


def h(name, n=32):
    return hashlib.sha256(name.encode()).hexdigest()[:2 * n]


def lit(value):
    if isinstance(value, int):
        return str(value)
    if isinstance(value, tuple):  # ("hex", digits)
        return f"X'{value[1]}'"
    return "'" + value.replace("'", "''") + "'"


def hx(name, n=32):
    return ("hex", h(name, n))


def insert(table, row):
    return f"INSERT INTO {table} ({', '.join(row)}) VALUES ({', '.join(lit(v) for v in row.values())})"


EVENTS = iter(range(100, 100000))


def reservation(name, **over):
    event = next(EVENTS)
    row = {"reservation_id": hx(name + "/r"), "ledger_instance": hx("ledger"), "approval_id": hx(name + "/a"),
           "spent_digest": hx(name + "/s"), "installation_id": 1, "realm_id": 1, "root_generation": 7,
           "root_ordinal": 3, "restore_epoch": hx("epoch", 16), "timeline": hx("timeline"), "fence_token": 5,
           "server_uuid": "00000000-0000-0000-0000-000000000001", "connection_id": event, "thread_id": event,
           "transaction_event_id": event, "expires_at": "2030-01-01 00:00:00"}
    row.update(over)
    return row


SHARED = ["reservation_id", "ledger_instance", "approval_id", "spent_digest", "installation_id", "realm_id",
          "root_generation", "root_ordinal", "restore_epoch", "timeline", "fence_token", "server_uuid",
          "connection_id", "thread_id", "transaction_event_id", "expires_at"]


def authorization(res, permit, **over):
    row = {"permit_id": hx(permit + "/p")}
    row.update({k: res[k] for k in SHARED})
    row.update({"reservation_digest": hx(permit + "/rd"), "final_proof_digest": hx(permit + "/fp"),
                "seal_allocator": hx("seal", 16), "selection_digest": hx(permit + "/sel"),
                "review_digest": hx(permit + "/rev"), "operator_id": hx("operator", 8)})
    row.update(over)
    return {k: row[k] for k in ["permit_id"] + SHARED[:1] + ["reservation_digest", "final_proof_digest"]
            + SHARED[1:10] + ["seal_allocator", "selection_digest", "review_digest", "operator_id"]
            + SHARED[10:] + [k for k in row if k == "consumed"]}


def effect(fa, **over):
    row = {"installation_id": fa["installation_id"], "realm_id": fa["realm_id"], "generation": fa["root_generation"],
           "ordinal": fa["root_ordinal"], "restore_epoch": fa["restore_epoch"], "seal_allocator": fa["seal_allocator"],
           "selection_digest": fa["selection_digest"], "review_digest": fa["review_digest"],
           "operator_id": fa["operator_id"], "permit_id": fa["permit_id"]}
    row.update(over)
    return row


def ack(res, **over):
    row = {"reservation_id": res["reservation_id"], "store_generation": res["root_generation"],
           "transaction_event_id": res["transaction_event_id"]}
    row.update(over)
    return row


def key(row, column):
    return lit(row[column])


# The test's own reference linkage predicate (not part of the sketch): every shared identity column must match.
def linkage(fa):
    same = " AND ".join(f"f.{c} = r.{c}" for c in SHARED[1:])
    return (f"SELECT COUNT(*) FROM {FA} f JOIN {RES} r ON r.reservation_id = f.reservation_id "
            f"WHERE f.permit_id = {key(fa, 'permit_id')} AND f.consumed = 0 AND {same} "
            f"AND f.expires_at > NOW(6) AND r.expires_at > NOW(6) FOR UPDATE")


class Conn(Session):
    """A Session whose statements can be left pending while another session releases them."""

    def __init__(self, sock, user, password):
        super().__init__(sock, user, password, DB)
        self.lines = queue.Queue()
        threading.Thread(target=self._pump, daemon=True).start()
        self.connection_id = int(self.q("SELECT CONNECTION_ID()")[1][0])

    def _pump(self):
        for line in self.proc.stdout:
            self.lines.put(line.rstrip("\n"))
        self.lines.put(None)

    def submit(self, statement):
        self.count += 1
        mark = f"__PB59_{self.count}__"
        try:
            self.proc.stdin.write(f"{statement};\nSELECT '{mark}';\n")
            self.proc.stdin.flush()
        except OSError:
            return Pending(None, mark)
        return Pending(self, mark)

    def q(self, statement, timeout=WAIT + 10):
        result = self.submit(statement).result(timeout)
        return result if result is not None else (False, [], "timeout")


class Pending:
    def __init__(self, conn, mark):
        self.conn, self.mark, self.rows, self.errors, self.final = conn, mark, [], [], None

    def result(self, timeout):
        if self.final is not None:
            return self.final
        if self.conn is None:
            self.final = (False, [], "session closed")
            return self.final
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            try:
                line = self.conn.lines.get(timeout=left)
            except queue.Empty:
                return None
            if line is None:
                self.final = (False, self.rows, "session closed " + " ".join(self.errors))
                return self.final
            if line == self.mark:
                self.final = (not self.errors, self.rows, " ".join(self.errors))
                return self.final
            (self.errors if line.startswith("ERROR") else self.rows).append(line)


class Run:
    def __init__(self, args):
        self.args, self.root = args, Path(args.root)
        self.checks, self.cases, self.server = [], {}, None
        self.password = secrets.token_hex(24)
        self.sketch = None

    # -- bookkeeping ------------------------------------------------------------------------------------------
    def check(self, case, cls, name, ok, detail=""):
        self.checks.append({"case": case, "class": cls, "name": name, "ok": bool(ok), "detail": str(detail)[:400]})
        if not ok:
            print(f"FAIL {case} {cls}_{name}: {str(detail)[:300]}")

    def note(self, case, key_, value):
        self.cases.setdefault(case, {})[key_] = value

    # -- oracle -----------------------------------------------------------------------------------------------
    def sql(self, statement):
        return self.server.sql(statement, DB)

    def count(self, table, where="1"):
        return int(self.sql(f"SELECT COUNT(*) FROM {table} WHERE {where}"))

    def thread(self, conn):
        return int(self.server.must(
            f"SELECT THREAD_ID FROM performance_schema.threads WHERE PROCESSLIST_ID = {conn.connection_id}"))

    def locks(self, conn):
        """Locks owned by the session's InnoDB transaction. Ownership is by transaction id: data_locks can report a
        lock converted from an implicit insert lock, or inherited on rollback, under another thread's id."""
        trx = self.trx_id(conn)
        if trx == "none":
            return []
        out = self.sql("SELECT OBJECT_NAME, IFNULL(INDEX_NAME, '-'), LOCK_TYPE, LOCK_MODE, LOCK_STATUS, "
                       "IFNULL(LOCK_DATA, '-'), THREAD_ID FROM performance_schema.data_locks "
                       f"WHERE ENGINE_TRANSACTION_ID = {trx} AND OBJECT_SCHEMA = '{DB}' "
                       "ORDER BY OBJECT_NAME, LOCK_TYPE, INDEX_NAME, LOCK_MODE, LOCK_DATA")
        return [tuple(line.split("\t")) for line in out.splitlines()] if out else []

    def record_locks(self, conn, table):
        return [lk for lk in self.locks(conn) if lk[0] == table and lk[2] == "RECORD"]

    def waits(self, conn):
        out = self.sql("SELECT w.BLOCKING_ENGINE_TRANSACTION_ID, r.OBJECT_NAME, IFNULL(r.INDEX_NAME, '-'), "
                       "r.LOCK_MODE, b.LOCK_MODE, IFNULL(b.LOCK_DATA, '-'), w.BLOCKING_THREAD_ID "
                       "FROM performance_schema.data_lock_waits w "
                       "JOIN performance_schema.data_locks r ON r.ENGINE_LOCK_ID = w.REQUESTING_ENGINE_LOCK_ID "
                       "JOIN performance_schema.data_locks b ON b.ENGINE_LOCK_ID = w.BLOCKING_ENGINE_LOCK_ID "
                       f"WHERE w.REQUESTING_THREAD_ID = {self.thread(conn)}")
        return [tuple(line.split("\t")) for line in out.splitlines()] if out else []

    def wait_blocked(self, conn, timeout=8):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            found = self.waits(conn)
            if found:
                return found
            time.sleep(0.1)
        return []

    def trx_id(self, conn):
        # information_schema.innodb_trx is served from a cache refreshed at most every 0.1 s; a transaction that just
        # became read-write can still show its earlier read-only id.
        time.sleep(0.2)
        return self.sql("SELECT IFNULL(MAX(trx_id), 'none') FROM information_schema.innodb_trx "
                        f"WHERE trx_mysql_thread_id = {conn.connection_id}")

    def blocked_by(self, case, name, wait, blocker, table=None):
        """The blocker is identified by its InnoDB transaction id; data_locks may attribute a lock converted from an
        implicit insert lock to another thread, so the thread id is only recorded."""
        trx, thread = self.trx_id(blocker), str(self.thread(blocker))
        ok = bool(wait) and wait[0][0] == trx and (table is None or wait[0][1] == table)
        self.check(case, "ORACLE", name, ok, f"blocker trx {trx} thread {thread}: {wait}")
        if wait:
            self.note(case, name + "_thread_attribution", "blocker thread" if wait[0][6] == thread else
                      f"reported thread {wait[0][6]}, blocker thread {thread}")

    def wait_gone(self, connection_id, timeout=20):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.server.sql("SELECT COUNT(*) FROM information_schema.innodb_trx "
                               f"WHERE trx_mysql_thread_id = {connection_id}") == "0":
                return True
            time.sleep(0.1)
        return False

    # -- sessions ---------------------------------------------------------------------------------------------
    def worker(self):
        return Conn(self.server.sock, "pb59_mh_worker", self.password)

    def issuer(self):
        return Conn(self.server.sock, "pb59_mh_issuer", self.password)

    def expect(self, case, conn, statement, name, ok=True, code=None, rows=None):
        got_ok, got_rows, error = conn.q(statement)
        if code is not None:
            passed = not got_ok and error_code(error) == code
        else:
            passed = got_ok == ok and (rows is None or got_rows == rows)
        self.check(case, "SESSION", name, passed, f"ok={got_ok} rows={got_rows} error={error}")
        return got_ok, got_rows, error

    def begin(self, case, conn, who):
        self.expect(case, conn, "SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ", f"{who}_rr")
        self.expect(case, conn, "START TRANSACTION", f"{who}_begin")

    def hold(self, case, w, res, ack_row=True):
        """Worker takes the reservation and store locks and writes its acknowledgement."""
        self.expect(case, w, f"SELECT COUNT(*) FROM {RES} WHERE reservation_id = {key(res, 'reservation_id')} "
                    "FOR UPDATE", "worker_lock_reservation", rows=["1"])
        self.expect(case, w, f"SELECT last_generation FROM {STORE} WHERE installation_id = 1 AND realm_id = 1 "
                    "FOR UPDATE", "worker_lock_store", rows=["7"])
        if ack_row:
            self.expect(case, w, insert(ACK, ack(res)), "worker_insert_ack")

    def held_locks(self, case, w, res):
        rl = {(lk[0], lk[3]) for lk in self.locks(w) if lk[2] == "RECORD"}
        tl = {(lk[0], lk[3]) for lk in self.locks(w) if lk[2] == "TABLE"}
        self.check(case, "ORACLE", "worker_x_reservation_row", (RES, "X,REC_NOT_GAP") in rl, self.locks(w))
        self.check(case, "ORACLE", "worker_x_store_row", (STORE, "X,REC_NOT_GAP") in rl, self.locks(w))
        self.check(case, "ORACLE", "worker_ix_ack_table", (ACK, "IX") in tl, self.locks(w))
        self.note(case, "worker_locks_while_holding", self.locks(w))

    def consume(self, case, w, fa, expected="1", name="worker_consume"):
        return self.expect(case, w, f"UPDATE {FA} SET consumed = TRUE WHERE permit_id = {key(fa, 'permit_id')} "
                           "AND consumed = FALSE; SELECT ROW_COUNT()", name, rows=[expected])

    def reset(self):
        # TRUNCATE rebuilds each table, so no delete-marked index record from an earlier case bounds a gap lock.
        for table in (EFF, ACK, FA, RES, STORE):
            self.server.must(f"TRUNCATE TABLE {table}", DB)
        self.server.must(f"INSERT INTO {STORE} VALUES (1, 1, 2, {lit(hx('epoch', 16))}, 7)", DB)

    def closed(self, case, *conns):
        for conn in conns:
            conn.close()
        for conn in conns:
            self.check(case, "ORACLE", f"no_trx_left_{conn.user}", self.wait_gone(conn.connection_id))

    # -- cases ------------------------------------------------------------------------------------------------
    def case_handoff_commit(self, case="handoff_commit"):
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "issuer_insert_reservation")
        self.begin(case, w, "worker")
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')}",
                    "worker_snapshot_read_before", rows=["0"])
        self.hold(case, w, res)
        self.held_locks(case, w, res)
        self.begin(case, i, "issuer")
        self.expect(case, i, f"SELECT COUNT(*) FROM {RES} WHERE reservation_id = {key(res, 'reservation_id')}",
                    "issuer_plain_read_reservation", rows=["1"])
        self.expect(case, i, f"SELECT last_generation FROM {STORE}", "issuer_plain_read_store", rows=["7"])
        self.expect(case, i, f"SELECT COUNT(*) FROM {ACK}", "issuer_cannot_see_uncommitted_ack", rows=["0"])
        start = time.monotonic()
        pending = i.submit(insert(FA, fa))
        result = pending.result(5)
        waits = self.waits(i)
        self.check(case, "SESSION", "issuer_final_insert_completes", result is not None and result[0],
                   f"{result} after {time.monotonic() - start:.2f}s")
        self.check(case, "ORACLE", "issuer_never_waited", waits == [], waits)
        issuer_tables = {lk[0] for lk in self.locks(i)}
        self.check(case, "ORACLE", "issuer_locks_only_authorization", issuer_tables == {FA}, self.locks(i))
        self.note(case, "issuer_locks_before_commit", self.locks(i))
        self.expect(case, i, "COMMIT", "issuer_commit")
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')}",
                    "worker_stale_snapshot_misses_authorization", rows=["0"])
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')} "
                    "FOR UPDATE", "worker_locking_read_sees_authorization", rows=["1"])
        self.expect(case, w, linkage(fa), "worker_linkage_matches", rows=["1"])
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')}",
                    "worker_snapshot_still_stale_after_locking_read", rows=["0"])
        self.consume(case, w, fa)
        self.expect(case, w, f"SELECT consumed FROM {FA} WHERE permit_id = {key(fa, 'permit_id')}",
                    "worker_sees_own_consumption", rows=["1"])
        self.expect(case, w, insert(EFF, effect(fa)), "worker_insert_effect")
        self.check(case, "ORACLE", "effect_invisible_before_commit", self.count(EFF) == 0, self.count(EFF))
        self.expect(case, w, "COMMIT", "worker_commit")
        self.check(case, "ORACLE", "effect_committed", self.count(EFF, f"permit_id = {key(fa, 'permit_id')}") == 1)
        self.check(case, "ORACLE", "authorization_consumed",
                   self.count(FA, f"permit_id = {key(fa, 'permit_id')} AND consumed") == 1)
        self.check(case, "ORACLE", "ack_committed", self.count(ACK) == 1)
        self.check(case, "ORACLE", "no_locks_after_commit", self.locks(w) == [], self.locks(w))
        self.closed(case, w, i)

    def case_handoff_rollback(self, case="handoff_rollback"):
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "issuer_insert_reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res)
        self.expect(case, i, insert(FA, fa), "issuer_insert_authorization")
        self.expect(case, w, linkage(fa), "worker_linkage_matches", rows=["1"])
        self.consume(case, w, fa)
        self.expect(case, w, insert(EFF, effect(fa)), "worker_insert_effect")
        self.expect(case, w, "ROLLBACK", "worker_rollback")
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.check(case, "ORACLE", "no_ack", self.count(ACK) == 0)
        self.check(case, "ORACLE", "authorization_unconsumed",
                   self.count(FA, f"permit_id = {key(fa, 'permit_id')} AND NOT consumed") == 1)
        self.check(case, "ORACLE", "no_locks_after_rollback", self.locks(w) == [], self.locks(w))
        # A later worker transaction can still consume the same authorization: the rollback spent nothing.
        self.begin(case, w, "retry")
        self.hold(case, w, res)
        self.consume(case, w, fa, name="retry_consume")
        self.expect(case, w, insert(EFF, effect(fa)), "retry_insert_effect")
        self.expect(case, w, "COMMIT", "retry_commit")
        self.check(case, "ORACLE", "retry_effect_committed", self.count(EFF) == 1)
        self.closed(case, w, i)

    def case_worker_disconnect(self, case="worker_disconnect"):
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "issuer_insert_reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res)
        self.expect(case, i, insert(FA, fa), "issuer_insert_authorization")
        self.consume(case, w, fa)
        self.expect(case, w, insert(EFF, effect(fa)), "worker_insert_effect")
        self.server.must(f"KILL CONNECTION {w.connection_id}")
        self.check(case, "ORACLE", "worker_trx_rolled_back", self.wait_gone(w.connection_id))
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.check(case, "ORACLE", "no_ack", self.count(ACK) == 0)
        self.check(case, "ORACLE", "authorization_unconsumed", self.count(FA, "NOT consumed") == 1)
        self.check(case, "ORACLE", "no_locks_left", self.sql(
            "SELECT COUNT(*) FROM performance_schema.data_locks WHERE OBJECT_SCHEMA = DATABASE()") == "0")
        w.close()
        self.closed(case, i)

    def case_premature_locking_read(self, case="premature_locking_read_blocks_issuer"):
        """The worker checks for its authorization with a locking read before the issuer has inserted it."""
        res = reservation(case)
        other = reservation(case + "/other")
        fa, fa_other = authorization(res, case), authorization(other, case + "/other")
        w, i, i2, i3 = self.worker(), self.issuer(), self.issuer(), self.issuer()
        self.expect(case, i, insert(RES, res), "issuer_insert_reservation")
        self.expect(case, i, insert(RES, other), "issuer_insert_other_reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res)
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')} "
                    "FOR UPDATE", "worker_premature_locking_read_empty", rows=["0"])
        fa_locks = self.record_locks(w, FA)
        self.note(case, "worker_authorization_locks", fa_locks)
        self.check(case, "ORACLE", "worker_holds_gap_or_next_key_on_authorization",
                   any(lk[3] in ("X", "X,GAP") for lk in fa_locks), fa_locks)
        own = i.submit(insert(FA, fa))
        foreign = i2.submit(insert(FA, fa_other))
        own_wait, foreign_wait = self.wait_blocked(i), self.wait_blocked(i2)
        self.note(case, "issuer_wait", own_wait)
        self.note(case, "other_issuer_wait", foreign_wait)
        self.blocked_by(case, "issuer_insert_blocked_by_worker", own_wait, w, FA)
        self.check(case, "ORACLE", "issuer_wait_is_insert_intention",
                   bool(own_wait) and "INSERT_INTENTION" in own_wait[0][3], own_wait)
        self.blocked_by(case, "unrelated_issuer_insert_also_blocked", foreign_wait, w, FA)
        self.expect(case, i3, insert(RES, reservation(case + "/third")), "reservation_insert_not_blocked")
        self.check(case, "SESSION", "issuer_still_pending", own.result(0.5) is None)
        self.expect(case, w, "ROLLBACK", "worker_rollback_releases")
        own_result, foreign_result = own.result(10), foreign.result(10)
        self.check(case, "SESSION", "issuer_insert_completes_after_release", own_result and own_result[0],
                   own_result)
        self.check(case, "SESSION", "other_insert_completes_after_release", foreign_result and foreign_result[0],
                   foreign_result)
        self.check(case, "ORACLE", "both_authorizations_committed", self.count(FA) == 2)
        self.closed(case, w, i, i2, i3)

    def case_premature_locking_read_neighbours(self, case="premature_locking_read_gap_range"):
        """With committed neighbours, the worker's gap lock covers only the gap around its own reservation."""
        low, mid, high, far = (reservation(f"{case}/{n}", reservation_id=("hex", p * 32))
                               for n, p in (("low", "10"), ("mid", "20"), ("high", "30"), ("far", "40")))
        w, i, i_far, i_mid = self.worker(), self.issuer(), self.issuer(), self.issuer()
        for name, res in (("low", low), ("mid", mid), ("high", high), ("far", far)):
            self.expect(case, i, insert(RES, res), f"issuer_insert_reservation_{name}")
        self.expect(case, i, insert(FA, authorization(low, case + "/low")), "authorization_low")
        self.expect(case, i, insert(FA, authorization(high, case + "/high")), "authorization_high")
        self.begin(case, w, "worker")
        self.hold(case, w, mid)
        self.expect(case, w, f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(mid, 'reservation_id')} "
                    "FOR UPDATE", "worker_premature_locking_read_empty", rows=["0"])
        self.note(case, "worker_authorization_locks", self.record_locks(w, FA))
        far_result = i_far.submit(insert(FA, authorization(far, case + "/far"))).result(5)
        self.check(case, "SESSION", "insert_outside_gap_completes", far_result and far_result[0], far_result)
        mid_pending = i_mid.submit(insert(FA, authorization(mid, case + "/mid")))
        mid_wait = self.wait_blocked(i_mid)
        self.note(case, "issuer_wait", mid_wait)
        self.blocked_by(case, "insert_inside_gap_blocked", mid_wait, w, FA)
        self.expect(case, w, "ROLLBACK", "worker_rollback_releases")
        mid_result = mid_pending.result(10)
        self.check(case, "SESSION", "inside_gap_completes_after_release", mid_result and mid_result[0], mid_result)
        self.closed(case, w, i, i_far, i_mid)

    def case_uncommitted_authorization(self, case, commit):
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "issuer_insert_reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res)
        self.begin(case, i, "issuer")
        self.expect(case, i, insert(FA, fa), "issuer_insert_uncommitted")
        pending = w.submit(f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')} "
                           "FOR UPDATE")
        wait = self.wait_blocked(w)
        self.note(case, "worker_wait", wait)
        self.blocked_by(case, "worker_locking_read_waits_on_issuer", wait, i, FA)
        self.expect(case, i, "COMMIT" if commit else "ROLLBACK", "issuer_end")
        result = pending.result(10)
        self.check(case, "SESSION", "worker_read_result", result and result[1] == (["1"] if commit else ["0"]),
                   result)
        if not commit:
            # The worker's waiting record lock survives the issuer's rollback as a gap lock, so the empty answer now
            # blocks a fresh authorization insert for the same reservation, exactly like a premature locking read.
            fa_locks = self.record_locks(w, FA)
            self.note(case, "worker_authorization_locks_after", fa_locks)
            self.check(case, "ORACLE", "worker_holds_gap_on_authorization",
                       any(lk[3] in ("X", "X,GAP") for lk in fa_locks), fa_locks)
            i2 = self.issuer()
            late = i2.submit(insert(FA, authorization(res, case + "/late")))
            self.blocked_by(case, "new_authorization_insert_blocked_by_worker", self.wait_blocked(i2), w, FA)
            self.expect(case, w, "ROLLBACK", "worker_rollback")
            result = late.result(10)
            self.check(case, "SESSION", "new_insert_completes_after_worker_ends", result and result[0], result)
            self.closed(case, w, i, i2)
            return
        self.expect(case, w, "ROLLBACK", "worker_rollback")
        self.closed(case, w, i)

    def case_uniqueness(self, case="uniqueness_and_checks"):
        res, res2 = reservation(case), reservation(case + "/2")
        fa = authorization(res, case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "reservation")
        self.expect(case, i, insert(RES, res2), "reservation_2")
        self.expect(case, i, insert(FA, fa), "authorization")
        dup = [
            (RES, reservation(case + "/dspend", ledger_instance=res["ledger_instance"],
                              approval_id=res["approval_id"]), "reservation_duplicate_spend"),
            (RES, reservation(case + "/devent", server_uuid=res["server_uuid"], connection_id=res["connection_id"],
                              thread_id=res["thread_id"], transaction_event_id=res["transaction_event_id"]),
             "reservation_duplicate_event"),
            (FA, authorization(res, case + "/again"), "authorization_duplicate_reservation"),
            # Differs in spend and event too, so only the reservation key can refuse it.
            (FA, authorization(res, case + "/again2", approval_id=hx(case + "/a2"), transaction_event_id=99998),
             "authorization_duplicate_reservation_only"),
            (FA, authorization(res2, case + "/spend", ledger_instance=res["ledger_instance"],
                               approval_id=res["approval_id"]), "authorization_duplicate_spend"),
            (FA, authorization(res2, case + "/event", transaction_event_id=res["transaction_event_id"],
                               connection_id=res["connection_id"], thread_id=res["thread_id"]),
             "authorization_duplicate_event"),
        ]
        for table, row, name in dup:
            self.expect(case, i, insert(table, row), name, code=1062)
        checks = [
            (FA, authorization(res2, case + "/self", permit_id=res2["reservation_id"]), "permit_equals_reservation"),
            (FA, authorization(res2, case + "/gen0", root_generation=0), "authorization_zero_generation"),
            (FA, authorization(res2, case + "/realm", realm_id=256), "authorization_realm_256"),
            (FA, authorization(res2, case + "/op", operator_id=("hex", "")), "authorization_empty_operator"),
            (FA, authorization(res2, case + "/c2", consumed=2), "authorization_consumed_2"),
            (RES, reservation(case + "/t0", thread_id=0), "reservation_zero_thread"),
            (RES, reservation(case + "/f0", fence_token=0), "reservation_zero_fence"),
        ]
        for table, row, name in checks:
            self.expect(case, i, insert(table, row), name, code=3819)
        self.expect(case, i, insert(FA, authorization(res2, case + "/cross", permit_id=res["reservation_id"])),
                    "permit_equals_other_reservation_accepted")
        self.expect(case, w, insert(ACK, ack(res)), "ack")
        self.expect(case, w, insert(ACK, ack(res)), "ack_duplicate", code=1062)
        self.expect(case, w, insert(ACK, ack(res2, store_generation=0)), "ack_zero_generation", code=3819)
        self.expect(case, w, insert(EFF, effect(fa)), "effect")
        self.expect(case, w, insert(EFF, effect(fa, ordinal=99, review_digest=hx("x"))), "effect_duplicate_permit",
                    code=1062)
        self.expect(case, w, insert(EFF, effect(fa, ordinal=99, permit_id=hx("y"))), "effect_duplicate_review",
                    code=1062)
        self.expect(case, w, insert(EFF, effect(fa, permit_id=hx("z"), review_digest=hx("z"))),
                    "effect_duplicate_marker_key", code=1062)
        self.expect(case, w, f"UPDATE {STORE} SET last_generation = 0", "store_zero_generation", code=3819)
        self.check(case, "ORACLE", "rows_after", (self.count(RES), self.count(FA), self.count(ACK),
                                                   self.count(EFF)) == (2, 2, 1, 1),
                   (self.count(RES), self.count(FA), self.count(ACK), self.count(EFF)))
        self.closed(case, w, i)

    def case_concurrent_duplicate(self, case, commit):
        res = reservation(case)
        w, a, b = self.worker(), self.issuer(), self.issuer()
        self.expect(case, a, insert(RES, res), "reservation")
        self.begin(case, a, "issuer_a")
        self.expect(case, a, insert(FA, authorization(res, case + "/a")), "issuer_a_insert")
        pending = b.submit(insert(FA, authorization(res, case + "/b")))
        wait = self.wait_blocked(b)
        self.note(case, "issuer_b_wait", wait)
        self.blocked_by(case, "issuer_b_waits_on_a", wait, a, FA)
        self.expect(case, a, "COMMIT" if commit else "ROLLBACK", "issuer_a_end")
        result = pending.result(10)
        if commit:
            self.check(case, "SESSION", "issuer_b_duplicate", result and not result[0] and
                       error_code(result[2]) == 1062, result)
        else:
            self.check(case, "SESSION", "issuer_b_succeeds", result and result[0], result)
        self.check(case, "ORACLE", "one_authorization", self.count(FA) == 1)
        self.closed(case, w, a, b)

    def case_cross_stage(self, case="cross_stage_identity_not_enforced"):
        """The sketch has no cross-stage constraint: every mismatch is stored, and only a routine check rejects it."""
        w, i = self.worker(), self.issuer()
        mismatches = {"root_generation": 8, "root_ordinal": 4, "fence_token": 6, "realm_id": 2, "installation_id": 2,
                      "restore_epoch": hx("other-epoch", 16), "timeline": hx("other-timeline"),
                      "spent_digest": hx("other-spend"), "transaction_event_id": 99999,
                      "server_uuid": "00000000-0000-0000-0000-000000000002",
                      "expires_at": "2000-01-01 00:00:00"}
        rows = []
        for column, value in mismatches.items():
            res = reservation(f"{case}/{column}")
            fa = authorization(res, f"{case}/{column}", **{column: value})
            self.expect(case, i, insert(RES, res), f"reservation_{column}")
            self.expect(case, i, insert(FA, fa), f"mismatched_{column}_stored")
            rows.append((column, fa))
        ghost = authorization(reservation(case + "/ghost"), case + "/ghost")
        self.expect(case, i, insert(FA, ghost), "authorization_without_reservation_stored")
        good_res = reservation(case + "/good")
        good = authorization(good_res, case + "/good")
        self.expect(case, i, insert(RES, good_res), "reservation_good")
        self.expect(case, i, insert(FA, good), "authorization_good")
        self.begin(case, w, "worker")
        for column, fa in rows:
            self.expect(case, w, linkage(fa), f"linkage_rejects_{column}", rows=["0"])
        self.expect(case, w, linkage(ghost), "linkage_rejects_missing_reservation", rows=["0"])
        self.expect(case, w, linkage(good), "linkage_accepts_match", rows=["1"])
        self.expect(case, w, insert(ACK, ack(reservation(case + "/noack"))), "ack_without_reservation_stored")
        self.expect(case, w, insert(ACK, ack(good_res, store_generation=8, transaction_event_id=1)),
                    "ack_mismatched_generation_and_event_stored")
        self.expect(case, w, insert(EFF, effect(good, generation=8, permit_id=hx("unauthorized"))),
                    "effect_without_authorization_stored")
        self.expect(case, w, "COMMIT", "worker_commit")
        self.check(case, "ORACLE", "all_mismatches_stored", self.count(FA) == len(mismatches) + 2)
        self.closed(case, w, i)

    def case_double_consume(self, case, commit):
        res = reservation(case)
        fa = authorization(res, case)
        w1, w2, i = self.worker(), self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "reservation")
        self.expect(case, i, insert(FA, fa), "authorization")
        self.begin(case, w1, "worker_1")
        self.consume(case, w1, fa, name="worker_1_consume")
        self.begin(case, w2, "worker_2")
        pending = w2.submit(f"UPDATE {FA} SET consumed = TRUE WHERE permit_id = {key(fa, 'permit_id')} "
                            "AND consumed = FALSE; SELECT ROW_COUNT()")
        wait = self.wait_blocked(w2)
        self.note(case, "worker_2_wait", wait)
        self.blocked_by(case, "worker_2_waits_on_worker_1", wait, w1, FA)
        self.expect(case, w1, "COMMIT" if commit else "ROLLBACK", "worker_1_end")
        result = pending.result(10)
        self.check(case, "SESSION", "worker_2_row_count", result and result[1] == (["0"] if commit else ["1"]),
                   result)
        self.expect(case, w2, "COMMIT", "worker_2_commit")
        self.check(case, "ORACLE", "consumed_once", self.count(FA, "consumed") == 1)
        if commit:
            # Consumption is a plain flag: the worker account can clear it again.
            self.expect(case, w1, f"UPDATE {FA} SET consumed = FALSE WHERE permit_id = {key(fa, 'permit_id')}; "
                        "SELECT ROW_COUNT()", "consumption_can_be_cleared", rows=["1"])
            self.check(case, "ORACLE", "consumption_cleared", self.count(FA, "consumed") == 0)
        self.closed(case, w1, w2, i)

    def case_issuer_locking_read(self, case="issuer_locking_read_waits"):
        res = reservation(case)
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(RES, res), "reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res)
        self.begin(case, i, "issuer")
        pending = i.submit(f"SELECT COUNT(*) FROM {RES} WHERE reservation_id = {key(res, 'reservation_id')} "
                           "FOR SHARE")
        wait = self.wait_blocked(i)
        self.note(case, "issuer_wait", wait)
        self.blocked_by(case, "issuer_share_read_waits_on_worker", wait, w, RES)
        self.expect(case, w, "ROLLBACK", "worker_rollback")
        result = pending.result(10)
        self.check(case, "SESSION", "issuer_read_completes_after_release", result and result[1] == ["1"], result)
        self.expect(case, i, "ROLLBACK", "issuer_rollback")
        self.closed(case, w, i)

    # -- setup ------------------------------------------------------------------------------------------------
    def fetch(self):
        dest = self.root / "pinned"
        dest.mkdir(parents=True)
        for name, blob in PINNED.items():
            path = f"{PIN}:{FIXTURE}/{name}"
            got = subprocess.run(["git", "-C", self.args.repo, "rev-parse", path], capture_output=True,
                                 text=True).stdout.strip()
            data = subprocess.run(["git", "-C", self.args.repo, "show", path], capture_output=True).stdout
            (dest / name).write_bytes(data)
            local = subprocess.run(["git", "hash-object", str(dest / name)], capture_output=True,
                                   text=True).stdout.strip()
            self.check("setup", "HARNESS", f"blob_{name}", got == blob == local, f"{got} {local}")
        self.sketch = dest / "schema.design.sql.in"
        if self.args.sketch_mutant:
            self.sketch = Path(self.args.sketch_mutant)
            self.note("setup", "sketch_mutant", str(self.sketch))
        text = self.sketch.read_text()
        body = "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("--"))
        for name, pattern in FORBIDDEN.items():
            self.check("setup", "HARNESS", f"sketch_has_no_{name}", not re.search(pattern, body, re.IGNORECASE))
        self.check("setup", "HARNESS", "sketch_only_creates_fixture_database",
                   body.count("CREATE DATABASE") == 1 and f"CREATE DATABASE {DB};" in body)

    def setup(self):
        with open(self.sketch, "rb") as sketch:
            r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.server.sock}", "--user=root"],
                               stdin=sketch, capture_output=True)
        self.check("setup", "HARNESS", "sketch_loads_verbatim", r.returncode == 0, r.stderr.decode()[-300:])
        tables = self.server.must("SELECT GROUP_CONCAT(TABLE_NAME ORDER BY TABLE_NAME) FROM information_schema.TABLES "
                                  f"WHERE TABLE_SCHEMA = '{DB}'")
        self.check("setup", "HARNESS", "five_tables",
                   tables == ",".join(sorted([ACK, FA, EFF, RES, STORE])), tables)
        self.note("setup", "foreign_keys", self.server.must(
            f"SELECT COUNT(*) FROM information_schema.REFERENTIAL_CONSTRAINTS WHERE CONSTRAINT_SCHEMA = '{DB}'"))
        self.note("setup", "routines_and_triggers", self.server.must(
            f"SELECT (SELECT COUNT(*) FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = '{DB}') + "
            f"(SELECT COUNT(*) FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA = '{DB}')"))
        self.check("setup", "HARNESS", "no_foreign_keys_routines_triggers",
                   self.cases["setup"]["foreign_keys"] == "0" and self.cases["setup"]["routines_and_triggers"] == "0")
        s = self.server
        for account in ("pb59_mh_worker", "pb59_mh_issuer"):
            s.must(f"CREATE USER '{account}'@'localhost' IDENTIFIED BY '{self.password}'")
        grants = {"pb59_mh_issuer": [(RES, "SELECT, INSERT"), (FA, "SELECT, INSERT"), (STORE, "SELECT"),
                                     (ACK, "SELECT")],
                  "pb59_mh_worker": [(RES, "SELECT, UPDATE"), (STORE, "SELECT, UPDATE"), (ACK, "SELECT, INSERT"),
                                     (FA, "SELECT, UPDATE"), (EFF, "SELECT, INSERT")]}
        for account, items in grants.items():
            for table, privileges in items:
                s.must(f"GRANT {privileges} ON {DB}.{table} TO '{account}'@'localhost'")
        self.reset()

    def main(self):
        user, version = preflight(self.args.approval, self.args.allow_root_daemon)
        self.root.mkdir(parents=True)
        self.fetch()
        self.server = Server(self.root, user, [f"--innodb-lock-wait-timeout={WAIT}",
                                               "--transaction-isolation=REPEATABLE-READ"])
        try:
            self.server.start()
            self.setup()
            plan = [self.case_handoff_commit, self.case_handoff_rollback, self.case_worker_disconnect,
                    self.case_premature_locking_read, self.case_premature_locking_read_neighbours,
                    lambda: self.case_uncommitted_authorization("uncommitted_authorization_commit", True),
                    lambda: self.case_uncommitted_authorization("uncommitted_authorization_rollback", False),
                    self.case_uniqueness,
                    lambda: self.case_concurrent_duplicate("concurrent_duplicate_commit", True),
                    lambda: self.case_concurrent_duplicate("concurrent_duplicate_rollback", False),
                    self.case_cross_stage,
                    lambda: self.case_double_consume("double_consume_commit", True),
                    lambda: self.case_double_consume("double_consume_rollback", False),
                    self.case_issuer_locking_read]
            for step in plan:
                step()
                self.reset()
        finally:
            self.server.stop()
        self.report(version)

    def report(self, version):
        failed = [c for c in self.checks if not c["ok"]]
        by_class = {}
        for c in self.checks:
            by_class[c["class"]] = by_class.get(c["class"], 0) + 1
        out = {"pin": PIN, "pinned": PINNED, "mysqld": version, "checks": len(self.checks), "failed": len(failed),
               "by_class": by_class, "notes": self.cases, "results": self.checks}
        report = self.root / "mh_check_report.json"
        report.write_text(json.dumps(out, indent=1, sort_keys=True) + "\n")
        sha = subprocess.run(["sha256sum", str(report)], capture_output=True, text=True).stdout.split()[0]
        print(json.dumps({"checks": len(self.checks), "failed": len(failed), "by_class": by_class}, indent=1))
        print(f"report: {report} sha256 {sha}")
        sys.exit(1 if failed else 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--sketch-mutant", help="load this scratch copy instead of the pinned sketch")
    args = parser.parse_args()
    if Path(args.root).exists():
        die(f"{args.root} already exists")
    Run(args).main()


if __name__ == "__main__":
    main()
