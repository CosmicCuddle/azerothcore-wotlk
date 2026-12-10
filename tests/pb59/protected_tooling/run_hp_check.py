#!/usr/bin/env python3
"""TEST-ONLY: a reference handoff protocol for CS01's #279 inert two-stage sketch, on a disposable MySQL 8.0.46.

The rule under test (CS01 #80 7598737161): the worker, holding the store lock, makes exactly one current locking
read of its final authorization, and only after the issuer's final insert has been acknowledged as committed. A
missing, mismatched or uncertain outcome on either side ends the worker's transaction at once; there is no polling or
retry while the store lock is held.

`Protocol` below is the test's own reference driver, not a routine or a native implementation. The pinned sketch is
loaded verbatim by the #284 harness (`run_mh_check.py`), which this runner reuses unchanged. The premature-read and
rolled-back-issuer cases from #284 are kept as controls that show the hazard the rule avoids.
"""
import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_mh_check as mh  # noqa: E402
from disposable_mysql import Server, die, preflight  # noqa: E402
from run_mh_check import (ACK, EFF, FA, PIN, PINNED, STORE, authorization, effect, insert, key,  # noqa: E402
                          linkage, reservation)

LOCK_WAIT = 6  # server innodb_lock_wait_timeout for this runner; a refused read times out within it
FAULTS = {
    "premature_read": "reads its authorization before the issuer's acknowledgement",
    "read_without_ack": "reads its authorization even when no acknowledgement arrived",
    "retry_missing": "re-reads up to three times while the answer is missing",
    "no_terminate_missing": "keeps its transaction open after a missing or mismatched answer",
    "no_terminate_uncertain": "keeps its transaction open after an uncertain read",
    "no_linkage": "reads by reservation id only, without the full linkage predicate",
}


class Ack:
    """The issuer's acknowledgement: produced only when both the insert and the COMMIT returned success."""

    def __init__(self, permit):
        self.permit = permit


class Protocol:
    def __init__(self, faults=()):
        self.faults = set(faults)

    def issue(self, issuer, fa, before_commit=None):
        ok_begin = issuer.q("START TRANSACTION")[0]
        ok_insert = ok_begin and issuer.q(insert(FA, fa))[0]
        if before_commit:
            before_commit()
        ok_commit = ok_insert and issuer.q("COMMIT")[0]
        return Ack(fa["permit_id"]) if ok_commit else None

    def read(self, worker, fa):
        if "no_linkage" in self.faults:
            return worker.q(f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(fa, 'reservation_id')} "
                            "AND consumed = FALSE FOR UPDATE")
        return worker.q(linkage(fa))

    def finalize(self, worker, fa, ack, after_read=None):
        """The worker already holds its reservation and store locks. Returns the outcome name."""
        if ack is None or ack.permit != fa["permit_id"]:
            if "read_without_ack" not in self.faults:
                worker.q("ROLLBACK")
                return "terminated_no_ack"
        attempts = 3 if "retry_missing" in self.faults else 1
        for attempt in range(attempts):
            ok, rows, _error = self.read(worker, fa)
            if not ok or rows == ["1"] or attempt == attempts - 1:
                break
            time.sleep(0.5)
        if after_read:
            after_read()
        if not ok:
            if "no_terminate_uncertain" in self.faults:
                return "left_open_uncertain"
            worker.q("ROLLBACK")
            return "terminated_uncertain"
        if rows != ["1"]:
            if "no_terminate_missing" in self.faults:
                return "left_open_missing"
            worker.q("ROLLBACK")
            return "terminated_missing"
        ok, rows, _error = worker.q(f"UPDATE {FA} SET consumed = TRUE WHERE permit_id = {key(fa, 'permit_id')} "
                                    "AND consumed = FALSE; SELECT ROW_COUNT()")
        if not ok or rows != ["1"]:
            worker.q("ROLLBACK")
            return "terminated_consume"
        if not worker.q(insert(EFF, effect(fa)))[0]:
            worker.q("ROLLBACK")
            return "terminated_effect"
        return "committed" if worker.q("COMMIT")[0] else "unconfirmed"


class HandoffRun(mh.Run):
    def __init__(self, args):
        super().__init__(args)
        self.protocol = Protocol(args.fault or ())

    def authorization_reads(self, conn):
        """Worker locking reads of the authorization table, from the server's own statement history."""
        return int(self.sql("SELECT COUNT(*) FROM performance_schema.events_statements_history_long "
                            f"WHERE THREAD_ID = {self.thread(conn)} AND SQL_TEXT LIKE '%{FA}%FOR UPDATE%' "
                            "AND SQL_TEXT NOT LIKE 'UPDATE%'"))

    def store_free(self, case):
        """Another worker can take the store row lock without waiting once the first worker has terminated."""
        probe = self.worker()
        ok, rows, error = probe.q(f"START TRANSACTION; SELECT last_generation FROM {STORE} WHERE installation_id = 1 "
                                  "AND realm_id = 1 FOR UPDATE NOWAIT")
        self.check(case, "ORACLE", "store_lock_free_nowait", ok and rows == ["7"], f"{ok} {rows} {error}")
        probe.q("ROLLBACK")
        probe.close()

    def start(self, case, res, ack_row=True):
        w, i = self.worker(), self.issuer()
        self.expect(case, i, insert(mh.RES, res), "issuer_insert_reservation")
        self.begin(case, w, "worker")
        self.hold(case, w, res, ack_row)
        return w, i

    def outcome(self, case, w, got, expected, reads):
        self.note(case, "outcome", got)
        self.check(case, "PROTOCOL", f"outcome_{expected}", got == expected, got)
        n = self.authorization_reads(w)
        self.note(case, "worker_authorization_reads", n)
        self.check(case, "ORACLE", f"worker_authorization_reads_{reads}", n == reads, n)
        locks = self.locks(w)
        self.check(case, "ORACLE", "worker_holds_no_locks", locks == [], locks)
        self.check(case, "ORACLE", "worker_transaction_ended", self.trx_id(w) == "none", self.trx_id(w))

    # -- protocol cases ---------------------------------------------------------------------------------------
    def case_protocol_commit(self, case="protocol_commit"):
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        if "premature_read" in self.protocol.faults:
            w.q(f"SELECT COUNT(*) FROM {FA} WHERE reservation_id = {key(res, 'reservation_id')} FOR UPDATE")
        started = time.monotonic()
        ack = self.protocol.issue(i, fa)
        self.check(case, "PROTOCOL", "issuer_acknowledged", ack is not None)
        self.check(case, "ORACLE", "issuer_never_waited", time.monotonic() - started < 2,
                   f"{time.monotonic() - started:.2f}s")
        self.outcome(case, w, self.protocol.finalize(w, fa, ack), "committed", 1)
        self.check(case, "ORACLE", "effect_committed", self.count(EFF) == 1)
        self.check(case, "ORACLE", "authorization_consumed", self.count(FA, "consumed") == 1)
        self.check(case, "ORACLE", "ack_committed", self.count(ACK) == 1)
        self.store_free(case)
        self.closed(case, w, i)

    def case_issuer_uncommitted(self, case="protocol_issuer_uncommitted_no_ack"):
        """The issuer's insert is open when the worker's bound expires: no acknowledgement, no read."""
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        self.expect(case, i, "START TRANSACTION", "issuer_begin")
        self.expect(case, i, insert(FA, fa), "issuer_insert_open")
        self.outcome(case, w, self.protocol.finalize(w, fa, None), "terminated_no_ack", 0)
        started = time.monotonic()
        self.expect(case, i, "COMMIT", "issuer_commit_later")
        self.check(case, "ORACLE", "issuer_commit_not_blocked", time.monotonic() - started < 2)
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.check(case, "ORACLE", "no_ack_row", self.count(ACK) == 0)
        self.check(case, "ORACLE", "authorization_unconsumed", self.count(FA, "NOT consumed") == 1)
        self.store_free(case)
        self.closed(case, w, i)

    def case_issuer_rolled_back(self, case="protocol_issuer_rolled_back_no_ack"):
        """Counterpart of the rolled-back-issuer control: without an acknowledgement the worker never reads."""
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        self.expect(case, i, "START TRANSACTION", "issuer_begin")
        self.expect(case, i, insert(FA, fa), "issuer_insert_open")
        self.expect(case, i, "ROLLBACK", "issuer_rollback")
        self.outcome(case, w, self.protocol.finalize(w, fa, None), "terminated_no_ack", 0)
        late = self.issuer()
        result = late.submit(insert(FA, authorization(res, case + "/late"))).result(3)
        self.check(case, "SESSION", "new_authorization_insert_not_blocked", result and result[0], result)
        self.store_free(case)
        self.closed(case, w, i, late)

    def case_issuer_killed(self, case="protocol_issuer_killed_uncertain"):
        """The issuer's connection is killed between insert and COMMIT: the outcome is uncertain, so no ack."""
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        ack = self.protocol.issue(i, fa, before_commit=lambda: self.server.must(f"KILL CONNECTION {i.connection_id}"))
        self.check(case, "PROTOCOL", "no_acknowledgement", ack is None)
        self.check(case, "ORACLE", "issuer_rolled_back", self.wait_gone(i.connection_id))
        self.outcome(case, w, self.protocol.finalize(w, fa, ack), "terminated_no_ack", 0)
        self.check(case, "ORACLE", "authorization_absent", self.count(FA) == 0)
        self.store_free(case)
        i.close()
        self.closed(case, w)

    def case_ack_row_missing(self, case="protocol_ack_row_missing"):
        """An acknowledgement whose row is not there. The one read finds nothing; an issuer insert that arrives
        while that empty read's gap lock is held waits only until the worker terminates."""
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        late, pending = self.issuer(), {}

        def between():
            pending["insert"] = late.submit(insert(FA, fa))
            pending["wait"] = self.wait_blocked(late, timeout=3)

        self.outcome(case, w, self.protocol.finalize(w, fa, Ack(fa["permit_id"]), after_read=between),
                     "terminated_missing", 1)
        self.blocked_by_note(case, pending.get("wait"))
        result = pending["insert"].result(LOCK_WAIT + 4)
        self.check(case, "SESSION", "blocked_insert_completes_after_termination", result and result[0], result)
        self.store_free(case)
        self.closed(case, w, i, late)

    def blocked_by_note(self, case, wait):
        self.note(case, "insert_wait_before_termination", wait)
        self.check(case, "ORACLE", "insert_was_blocked_before_termination", bool(wait) and wait[0][1] == FA, wait)

    def case_mismatch(self, case="protocol_mismatched_authorization"):
        res = reservation(case)
        fa = authorization(res, case, root_generation=8)
        w, i = self.start(case, res)
        ack = self.protocol.issue(i, fa)
        self.check(case, "PROTOCOL", "issuer_acknowledged", ack is not None)
        self.outcome(case, w, self.protocol.finalize(w, fa, ack), "terminated_missing", 1)
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.check(case, "ORACLE", "authorization_unconsumed", self.count(FA, "NOT consumed") == 1)
        # The mismatched row keeps the reservation's unique slot: a corrected authorization cannot follow.
        self.expect(case, i, insert(FA, authorization(res, case + "/fixed")), "corrected_authorization_refused",
                    code=1062)
        self.store_free(case)
        self.closed(case, w, i)

    def case_already_consumed(self, case="protocol_already_consumed"):
        res = reservation(case)
        fa = authorization(res, case, consumed=1)
        w, i = self.start(case, res)
        ack = self.protocol.issue(i, fa)
        self.outcome(case, w, self.protocol.finalize(w, fa, ack), "terminated_missing", 1)
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.store_free(case)
        self.closed(case, w, i)

    def case_read_uncertain(self, case="protocol_read_uncertain"):
        """A third session holds the committed authorization row; the worker's one read times out (1205)."""
        res = reservation(case)
        fa = authorization(res, case)
        w, i = self.start(case, res)
        ack = self.protocol.issue(i, fa)
        holder = self.issuer()
        self.expect(case, holder, f"START TRANSACTION; SELECT COUNT(*) FROM {FA} WHERE permit_id = "
                    f"{key(fa, 'permit_id')} FOR SHARE", "holder_share_lock", rows=["1"])
        started = time.monotonic()
        self.outcome(case, w, self.protocol.finalize(w, fa, ack), "terminated_uncertain", 1)
        self.check(case, "ORACLE", "read_waited_at_most_lock_timeout", time.monotonic() - started < LOCK_WAIT + 5,
                   f"{time.monotonic() - started:.2f}s")
        self.expect(case, holder, "ROLLBACK", "holder_rollback")
        self.check(case, "ORACLE", "no_effect", self.count(EFF) == 0)
        self.check(case, "ORACLE", "authorization_unconsumed", self.count(FA, "NOT consumed") == 1)
        self.store_free(case)
        self.closed(case, w, i, holder)

    # -- run --------------------------------------------------------------------------------------------------
    def main(self):
        user, version = preflight(self.args.approval, self.args.allow_root_daemon)
        self.root.mkdir(parents=True)
        self.fetch()
        self.server = Server(self.root, user, [f"--innodb-lock-wait-timeout={LOCK_WAIT}",
                                               "--transaction-isolation=REPEATABLE-READ",
                                               "--performance-schema-consumer-events-statements-history-long=ON"])
        try:
            self.server.start()
            self.setup()
            plan = [self.case_protocol_commit, self.case_issuer_uncommitted, self.case_issuer_rolled_back,
                    self.case_issuer_killed, self.case_ack_row_missing, self.case_mismatch,
                    self.case_already_consumed, self.case_read_uncertain,
                    # Controls from #284: the same two hazards when the rule is broken on purpose.
                    lambda: self.case_premature_locking_read("control_premature_locking_read"),
                    lambda: self.case_uncommitted_authorization("control_rolled_back_issuer", False)]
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
        out = {"pin": PIN, "pinned": PINNED, "mysqld": version, "faults": sorted(self.protocol.faults),
               "checks": len(self.checks), "failed": len(failed), "by_class": by_class, "notes": self.cases,
               "results": self.checks}
        report = self.root / "hp_check_report.json"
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
    parser.add_argument("--fault", action="append", choices=sorted(FAULTS), help="break the driver on purpose")
    args = parser.parse_args()
    args.sketch_mutant = None
    if Path(args.root).exists():
        die(f"{args.root} already exists")
    HandoffRun(args).main()


if __name__ == "__main__":
    main()
