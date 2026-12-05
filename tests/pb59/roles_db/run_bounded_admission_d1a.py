#!/usr/bin/env python3
"""TEST-ONLY: CS01's D1-A bounded-admission controls on a disposable MySQL (#68 7438496262).

CS01 approved design and isolated testing only of a fail-closed bounded session wait: every dedicated custody
connection sets and attests session-scoped lock_wait_timeout before use, prototyped here at 2 s (fixture only; no
production value is chosen). bounded_admission_case.cpp wraps the exact custody Writer and the exact boot scan in a
harness session that sets SESSION lock_wait_timeout and innodb_lock_wait_timeout and re-attests both before every
transaction. Raw probes cover statements the drivers don't run.

Controls, as CS01 listed them: metadata lock and row lock; several sequential waits; queued writers; a fresh and a
reused (pooled) connection; failed session attestation; a lost acknowledgement; and that a 1205 doesn't roll back the
whole transaction, so the caller must refuse further work and close the lease.

Provisioning, isolation, approval and teardown are run_lock_tables_d1a.py's. Passwords are random, live only in this
process and the children's environment, and are never written out. The report sets release_acceptance false.
"""
import argparse
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "writer_db"))
from run_lock_tables_d1a import D1A_GRANTS, NOWAIT_READ, STORE, Holder, build, client, error_code, preflight, \
    provision  # noqa: E402
from run_collector_db_acceptance import SOURCE  # noqa: E402
from run_roles_db_acceptance import ACCOUNTS, CUSTODY_DB, TEMPLATES, plan_grants  # noqa: E402
from run_writer_db_acceptance import EXPECTED_VERSION, Server, die  # noqa: E402

BOUND = 2           # fixture-only prototype value (seconds)
HOLD = 4.0          # an unbounded wait must still be waiting after this long
SLACK = 1.5         # a bounded wait must end within BOUND + SLACK
SESSION = f"SET SESSION lock_wait_timeout = {BOUND}; SET SESSION innodb_lock_wait_timeout = {BOUND}; "


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root, user = preflight(args)
    binary = build(root / "build", "bounded_admission_case.cpp")
    server = Server(root, user)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    passwords["root"] = ""
    checks, grants = [], [g for g in plan_grants() if "pb59_custody_all" not in g] + D1A_GRANTS

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)})

    def root_sql(statement, db="mysql"):
        out = server.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:80]}")
        return out

    def actor(case_name, account, bound=BOUND, fault="", owner=500):
        env = dict(os.environ, PB59_PASSWORD=passwords[account], PB59_BOUND=str(bound), PB59_FAULT=fault)
        proc = subprocess.Popen([str(binary), str(server.sock), EXPECTED_VERSION, case_name, account, str(owner)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        proc.started = time.monotonic()     # durations count from the actor's start
        return proc

    def finish(proc, timeout=30):
        started = getattr(proc, "started", time.monotonic())
        try:
            out, err = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
            return None, err, time.monotonic() - started
        results = {c["check"]: c for c in (json.loads(line) for line in out.splitlines() if line.startswith("{"))}
        return results, err, time.monotonic() - started

    def probe(account, sql, timeout=30):
        # Over stdin: with -e the client stops at the first error even with --force, so later statements never run.
        argv, env = client(server, account, passwords[account], ["--force"])
        started = time.monotonic()
        r = subprocess.run(argv, input=sql + ";\n", capture_output=True, text=True, env=env, timeout=timeout)
        return error_code(r.stderr), r.stdout.strip(), time.monotonic() - started, r.stderr.strip()

    def custody():
        return root_sql(f"SELECT CONCAT_WS('|', (SELECT last_generation FROM {STORE}), (SELECT COUNT(*) FROM "
                        "pb59_custody_attempt), (SELECT COUNT(*) FROM pb59_custody_active_owner), (SELECT COUNT(*) "
                        "FROM pb59_custody_active_item))", CUSTODY_DB)

    def reset():
        for sql in ("DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                    "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt",
                    f"UPDATE {STORE} SET last_generation = 0"):
            root_sql(sql, CUSTODY_DB)

    def detail(results, key):
        return (results or {}).get(key, {}).get("detail", "<missing>")

    def ok(results, key):
        return bool((results or {}).get(key, {}).get("ok"))

    written = ("allocate_generation", "insert_forward")

    try:
        server.start()
        provision(server, passwords, grants)
        root_sql("CREATE DATABASE pb59_scratch")
        root_sql("CREATE TABLE pb59_scratch.t (id INT PRIMARY KEY) ENGINE=InnoDB")
        root_sql("INSERT INTO pb59_scratch.t VALUES (1), (3)")

        # Positive control: the bounded writer and boot scan work normally and attest before each transaction.
        case = "bounded_session_positive"
        reset()
        results, err, _ = finish(actor("writer_flow", "pb59_writer"))
        check(case, "writer_completes", all(ok(results, k) for k in written),
              {k: detail(results, k) for k in written})
        # One attestation per transaction: AllocateGeneration and InsertForward.
        check(case, "writer_attested_each_transaction", detail(results, "attestations") == "2 refused 0",
              detail(results, "attestations"))
        results, err, _ = finish(actor("boot", "pb59_operator"))
        check(case, "boot_completes_unresolved", detail(results, "boot_scan").startswith("Unresolved"),
              detail(results, "boot_scan"))

        # Metadata lock: the exact Writer and boot scan fail closed within the bound instead of waiting indefinitely.
        for blocked, account, keys in (("writer_flow", "pb59_writer", ["allocate_generation"]),
                                       ("boot", "pb59_operator", ["boot_scan"])):
            case = f"mdl_{blocked}_bounded"
            reset()
            before = custody()
            holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
            results, err, took = finish(actor(blocked, account), timeout=HOLD + 6)
            key = keys[0]
            check(case, "refused_not_ready", results is not None and not ok(results, key), detail(results, key))
            check(case, "within_bound", BOUND - 0.2 <= took <= BOUND + SLACK, f"{took:.2f}s")
            check(case, "error_1205", "1205" in detail(results, key), detail(results, key))
            holder.release("unlock", server)          # (reading custody state as root would wait on the lock too)
            check(case, "nothing_durable", custody() == before, f"{before} -> {custody()}")
            results, err, _ = finish(actor(blocked, account))
            check(case, "fresh_connection_retry_after_release", ok(results, key), detail(results, key))

        # The unbounded control: without the session setting the same writer is still waiting after HOLD seconds.
        case = "mdl_unbounded_control"
        reset()
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        proc = actor("writer_flow", "pb59_writer", bound=0)
        time.sleep(HOLD)
        check(case, "still_waiting_without_bound", proc.poll() is None, f"{HOLD}s")
        holder.release("unlock", server)
        results, err, _ = finish(proc)
        check(case, "completes_after_release", all(ok(results, k) for k in written),
              {k: detail(results, k) for k in written})

        # Row lock: an open transaction holds the store row FOR UPDATE. innodb_lock_wait_timeout bounds this wait.
        case = "row_lock_writer_bounded"
        reset()
        before = custody()
        holder = Holder(server, "root", "", f"START TRANSACTION; SELECT last_generation FROM {CUSTODY_DB}.{STORE} "
                                             "FOR UPDATE")
        results, err, took = finish(actor("writer_flow", "pb59_writer"), timeout=HOLD + 6)
        check(case, "refused", results is not None and not ok(results, "allocate_generation"),
              detail(results, "allocate_generation"))
        check(case, "within_bound", BOUND - 0.2 <= took <= BOUND + SLACK, f"{took:.2f}s")
        check(case, "error_1205", "1205" in detail(results, "allocate_generation"),
              detail(results, "allocate_generation"))
        check(case, "nothing_durable", custody() == before, f"{before} -> {custody()}")
        holder.release("disconnect", server)

        # Row lock in the middle of InsertForward: the generation commits first; then, after the root's attempt row is
        # inserted, its first member collides with an uncommitted insert. The Writer must not commit the partial root
        # after 1205. (AllocateGeneration doesn't read members, so only InsertForward waits.)
        case = "row_lock_mid_insert_forward"
        reset()
        # (foreign_key_checks is off in the holder's own session only, so the uncommitted row needs no root.)
        holder = Holder(server, "root", "", "SET SESSION foreign_key_checks = 0; START TRANSACTION; INSERT INTO "
                                             f"{CUSTODY_DB}.pb59_custody_member (installation_id, realm_id, "
                                             "generation, ordinal, `position`, item_guid) VALUES (7, 1, 1, 1, 0, 9)")
        results, err, took = finish(actor("writer_flow", "pb59_writer"), timeout=HOLD + 8)
        check(case, "generation_allocated", ok(results, "allocate_generation"), detail(results, "allocate_generation"))
        check(case, "insert_forward_not_durable", results is not None and not ok(results, "insert_forward"),
              detail(results, "insert_forward"))
        check(case, "error_1205", "1205" in detail(results, "insert_forward"), detail(results, "insert_forward"))
        holder.release("disconnect", server)
        state = custody()
        check(case, "no_partial_root_after_1205", state == "1|0|0|0", state)
        results, err, _ = finish(actor("writer_flow", "pb59_writer"))
        check(case, "fresh_writer_allocates_next_generation", detail(results, "allocate_generation").startswith("2 "),
              detail(results, "allocate_generation"))
        check(case, "fresh_writer_completes", ok(results, "insert_forward"), detail(results, "insert_forward"))

        # 1205 is a statement rollback, not a transaction rollback (innodb_rollback_on_timeout is OFF). A caller that
        # kept going and committed would make its earlier statements durable.
        case = "row_lock_timeout_is_statement_rollback"
        check(case, "innodb_rollback_on_timeout_off", root_sql("SELECT @@GLOBAL.innodb_rollback_on_timeout") == "0",
              root_sql("SELECT @@GLOBAL.innodb_rollback_on_timeout"))
        holder = Holder(server, "root", "", "START TRANSACTION; SELECT id FROM pb59_scratch.t WHERE id = 1 FOR UPDATE")
        code, out, took, err = probe("root", SESSION + "START TRANSACTION; INSERT INTO pb59_scratch.t VALUES (2); "
                                     "SELECT id FROM pb59_scratch.t WHERE id = 1 FOR UPDATE; COMMIT")
        check(case, "timed_out_1205", code == 1205, err[-120:])
        holder.release("disconnect", server)
        kept = root_sql("SELECT COUNT(*) FROM pb59_scratch.t WHERE id = 2")
        check(case, "earlier_statement_committed_by_caller", kept == "1", kept)

        # Several sequential waits, each under the bound, add up past it: the bound is per wait, not a deadline. Two
        # independent row locks (custody tables are linked by foreign keys, so their table locks conflict).
        case = "sequential_waits_not_a_deadline"
        holders = [Holder(server, "root", "", f"START TRANSACTION; SELECT id FROM pb59_scratch.t WHERE id = {row} "
                                              "FOR UPDATE") for row in (1, 3)]
        timers = [threading.Timer(delay, h.release, ("disconnect", server)) for delay, h in zip((1.5, 3.0), holders)]
        for t in timers:
            t.start()
        code, out, took, err = probe("root", SESSION + "START TRANSACTION; SELECT id FROM pb59_scratch.t WHERE id = 1 "
                                     "FOR UPDATE; SELECT id FROM pb59_scratch.t WHERE id = 3 FOR UPDATE; COMMIT")
        for t in timers:
            t.join()
        check(case, "both_waits_succeed", code == 0, err[-120:])
        check(case, "total_exceeds_bound", took > BOUND + 0.5, f"{took:.2f}s")

        # Queued writers: two bounded writers behind one lock both fail within the bound; nothing durable; one retry
        # after release succeeds.
        case = "queued_writers_bounded"
        reset()
        before = custody()
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        procs = [actor("writer_flow", "pb59_writer", owner=500), actor("writer_flow", "pb59_writer", owner=501)]
        outcomes = [finish(proc, timeout=HOLD + 6) for proc in procs]
        for index, (results, err, took) in enumerate(outcomes):
            check(case, f"writer_{index}_refused_1205", "1205" in detail(results, "allocate_generation"),
                  detail(results, "allocate_generation"))
            check(case, f"writer_{index}_within_bound", took <= BOUND + SLACK, f"{took:.2f}s")
        holder.release("unlock", server)
        check(case, "nothing_durable", custody() == before, f"{before} -> {custody()}")
        results, err, _ = finish(actor("writer_flow", "pb59_writer"))
        check(case, "retry_after_release", all(ok(results, k) for k in written),
              {k: detail(results, k) for k in written})

        # A WRITE lock still waiting behind an open reader queues the bounded boot scan; it now fails closed in time.
        case = "pending_write_lock_bounded_boot"
        reset()
        reader = Holder(server, "pb59_operator", passwords["pb59_operator"],
                        f"START TRANSACTION; SELECT COUNT(*) FROM {STORE} FOR SHARE")
        argv, env = client(server, "pb59_writer", passwords["pb59_writer"], ["-e", f"LOCK TABLES {STORE} WRITE"])
        locker = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        time.sleep(1)
        results, err, took = finish(actor("boot", "pb59_operator"), timeout=HOLD + 6)
        check(case, "boot_refused_within_bound", results is not None and not ok(results, "boot_scan") and
              took <= BOUND + SLACK, f"{detail(results, 'boot_scan')} {took:.2f}s")
        reader.release("disconnect", server)
        locker.communicate(timeout=30)

        # The ordinary writer's exact store read (FOR SHARE NOWAIT) under the bounded session: 1205 within the bound.
        case = "ordinary_admission_read_bounded"
        holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
        code, out, took, err = probe("pb59_writer", SESSION + NOWAIT_READ)
        check(case, "refused_1205_within_bound", code == 1205 and took <= BOUND + SLACK, f"{code} {took:.2f}s")
        holder.release("unlock", server)

        # Failed session attestation: the session refuses before any custody statement, so it doesn't even wait on a
        # held lock.
        for fault in ("mismatch", "reset"):
            case = f"attestation_fails_{fault}"
            reset()
            before = custody()
            holder = Holder(server, "pb59_operator", passwords["pb59_operator"], f"LOCK TABLES {STORE} WRITE")
            results, err, took = finish(actor("writer_flow", "pb59_writer", fault=fault), timeout=HOLD + 6)
            check(case, "refused", results is not None and not ok(results, "allocate_generation"),
                  detail(results, "allocate_generation"))
            check(case, "refused_before_waiting", took < 1.0, f"{took:.2f}s")
            check(case, "attestation_refused_reported", "attestation_refused" in (results or {}),
                  detail(results, "attestation_refused"))
            check(case, "no_server_error", detail(results, "allocate_generation").endswith("errors none"),
                  detail(results, "allocate_generation"))
            holder.release("unlock", server)
            check(case, "nothing_durable", custody() == before, f"{before} -> {custody()}")

        # Fresh versus reused connection: the bound survives a COMMIT on the same connection; a pool reset
        # (COM_RESET_CONNECTION) drops it, and the next use refuses.
        for fault, second in (("", True), ("reuse_reset", False)):
            case = f"reused_connection{'_after_pool_reset' if fault else ''}"
            reset()
            results, err, _ = finish(actor("reused_connection", "pb59_operator", fault=fault))
            check(case, "first_use", ok(results, "first_use"), detail(results, "first_use"))
            check(case, "second_use" if second else "second_use_refused", ok(results, "second_use") == second,
                  detail(results, "second_use"))
            check(case, "attestations", detail(results, "attestations") == ("2 refused 0" if second else
                                                                            "2 refused 1"),
                  detail(results, "attestations"))
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    blobs = {}
    for rel in (["tests/pb59/roles_db/bounded_admission_case.cpp", "tests/pb59/roles_db/run_bounded_admission_d1a.py",
                 "tests/pb59/roles_db/run_lock_tables_d1a.py", "tests/pb59/roles_db/run_roles_db_acceptance.py",
                 "tests/pb59/custody_db/mysql_marker_session.h"] + TEMPLATES +
                [f"src/server/database/Database/Implementation/{h}" for h in ("PB59CustodyWriter.h",
                                                                              "PB59CustodyBoot.h")]):
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head,
              "scope": "test-only D1-A bounded-admission prototype (session lock_wait_timeout and "
                       f"innodb_lock_wait_timeout = {BOUND}s, fixture value only) on a disposable MySQL; passwords "
                       "not recorded",
              "sources": blobs, "grants": grants, "bound_seconds": BOUND, "checks": checks,
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
