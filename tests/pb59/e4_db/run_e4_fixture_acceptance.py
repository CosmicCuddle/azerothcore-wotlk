#!/usr/bin/env python3
"""TEST-ONLY: independent disposable MySQL acceptance of Codex's E4 protected-operation fixture (Core #260).

The fixture under test is rendered unchanged by tests/pb59/fixtures/mysql_e4/render_fixture.py into a new disposable
mysqld: no production schema, grants or keys. This runner adds only what the fixture README leaves to it: one test
login per fixed role (default role, random password passed to the mysql client through its environment and never
written out), the fence row and the fixture proof row.

Cases (fixture README, CS01 #80 7548432783, Codex #80 7549043054):
- grants: effective grants of every role and locked definer, and direct attempts by each login outside its grant;
- positive: for each routine, an explicit read-write transaction, its Performance Schema identity, a permit committed
  by the issuer on its own session, then one effect and one consumed permit after the worker's COMMIT;
- refusals: missing, malformed, expired, consumed and wrong-purpose permits; fence, root, proof, epoch, timeline and
  server mismatches; another connection's, thread's or earlier transaction's permit; autocommit and read-only
  transactions. Each must write no effect and consume no permit;
- rollback and reconnect: a successful call rolled back leaves nothing, and the old permit is refused in the next
  transaction on the same connection and on a new connection;
- instrumentation: with transaction observation disabled the call fails closed.

The report sets release_acceptance false. MySQL 8.4 is not run here (planning only).
"""
import argparse
import hashlib
import json
import os
import secrets
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIXTURE = HERE.parent / "fixtures" / "mysql_e4"
sys.path.insert(0, str(FIXTURE))
from render_fixture import OPERATIONS, render  # noqa: E402

MYSQLD = "/usr/sbin/mysqld"
DB = "pb59_e4_fixture"
LOGINS = {  # test login -> fixture role
    "pb59_e4_marker_login": "pb59_e4_marker_worker",
    "pb59_e4_clear_login": "pb59_e4_clear_worker",
    "pb59_e4_issuer_login": "pb59_e4_issuer",
    "pb59_e4_fence_login": "pb59_e4_fence",
}
MARKER_PROC, CLEAR_PROC = OPERATIONS[0][0], OPERATIONS[1][0]
INSTALLATION, REALM, GENERATION, ORDINAL, FENCE = 1, 1, 5, 1, 7
EPOCH, TIMELINE, MATERIAL = "11" * 16, "22" * 32, "33" * 32
LEDGER, SPENT, PRIOR = "44" * 32, "55" * 32, "66" * 32
REFUSED = "PB59 fixture authorization refused"


def die(message):
    print(f"error: {message}", file=sys.stderr)
    sys.exit(2)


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
            if self.sock.exists() and self.sql("SELECT 1") == "1":
                return
            time.sleep(0.1)
        die("mysqld did not come up")

    def sql(self, statement, stdin=None, db="mysql"):
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.sock}", "--user=root", "--batch",
                            "--skip-column-names", db] + ([] if stdin is not None else ["-e", statement]),
                           input=stdin, capture_output=True, text=True)
        return None if r.returncode else r.stdout.strip()

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait()


class Session:
    """One persistent client connection. Errors and rows arrive in order on one stream."""

    def __init__(self, server, user, password=None, db=None):
        env = dict(os.environ)
        env.pop("MYSQL_PWD", None)
        if password is not None:
            env["MYSQL_PWD"] = password  # environment only, never a file or command line
        self.user, self.count = user, 0
        self.proc = subprocess.Popen(["mysql", "--no-defaults", f"--socket={server.sock}", f"--user={user}",
                                      "--batch", "--skip-column-names", "--skip-reconnect", "--unbuffered", "--force"] +
                                     ([db] if db else []),
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, env=env)

    def q(self, statement):
        """Returns (ok, rows, error)."""
        self.count += 1
        mark = f"__E4_{self.count}__"
        try:
            self.proc.stdin.write(f"{statement};\nSELECT '{mark}';\n")
            self.proc.stdin.flush()
        except OSError:
            return False, [], "session closed"
        rows, errors = [], []
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            if line == mark:
                break
            (errors if line.startswith("ERROR") else rows).append(line)
        else:
            return False, rows, "session closed " + " ".join(errors)
        return not errors, rows, " ".join(errors)

    def one(self, statement):
        ok, rows, error = self.q(statement)
        return rows[0] if ok and rows else f"error {error}"

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        self.proc.wait(timeout=30)


class Run:
    def __init__(self, server, passwords):
        self.server, self.passwords, self.checks = server, passwords, []
        self.uuid = server.sql("SELECT @@server_uuid")
        self.permits = 0
        # Core #262 adds the current-observation checks and restores the caller's zone.
        self.observation_checked = "INSTRUMENTED" in (render() or "")

    def check(self, case, name, ok, detail=""):
        self.checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:400]})
        return bool(ok)

    def root(self, statement):
        out = self.server.sql(statement, db=DB)
        if out is None:
            die(f"root statement failed: {statement[:120]}")
        return out

    def login(self, name):
        # Workers hold only EXECUTE on their routine and connect without a default schema.
        db = DB if name in ("pb59_e4_issuer_login", "pb59_e4_fence_login") else None
        return Session(self.server, name, self.passwords[name], db)

    # ---- the transaction under test --------------------------------------------------------------------------
    def begin(self, worker, mode="READ WRITE"):
        worker.q("ROLLBACK")
        ok, _, error = worker.q(f"START TRANSACTION {mode}")
        ident = worker.one("SELECT CONCAT(CONNECTION_ID(), ' ', PS_CURRENT_THREAD_ID())").split()
        if not ok or len(ident) != 2:
            return None
        return int(ident[0]), int(ident[1])

    def event(self, issuer, thread):
        ok, rows, error = issuer.q("SELECT EVENT_ID, ACCESS_MODE, AUTOCOMMIT FROM performance_schema."
                                   f"events_transactions_current WHERE THREAD_ID = {thread} AND STATE = 'ACTIVE' "
                                   "AND END_EVENT_ID IS NULL")
        if not ok or len(rows) != 1:
            return None, f"{ok} {rows} {error}"
        event, access, auto = rows[0].split("\t")
        return int(event), f"{access}|{auto}"

    def permit(self, issuer, purpose, connection, thread, event, **override):
        self.permits += 1
        pid = hashlib.sha256(b"pb59-e4-permit-%d" % self.permits).hexdigest().upper()
        approval = hashlib.sha256(b"pb59-e4-approval-%d" % self.permits).hexdigest().upper()
        fields = {
            "permit_id": f"X'{pid}'", "ledger_instance": f"X'{LEDGER}'", "approval_id": f"X'{approval}'",
            "spent_digest": f"X'{SPENT}'", "materialization": f"X'{MATERIAL}'",
            "prior_approval": f"X'{PRIOR}'" if purpose == 2 else "NULL", "purpose": str(purpose),
            "installation_id": str(INSTALLATION), "realm_id": str(REALM), "root_generation": str(GENERATION),
            "root_ordinal": str(ORDINAL), "restore_epoch": f"X'{EPOCH}'", "timeline": f"X'{TIMELINE}'",
            "fence_token": str(FENCE), "server_uuid": f"'{self.uuid}'", "connection_id": str(connection),
            "thread_id": str(thread), "transaction_event_id": str(event),
            "expires_at": "UTC_TIMESTAMP(6) + INTERVAL 120 SECOND",
        }
        fields.update(override)
        ok, _, error = issuer.q(f"INSERT INTO e4_permit ({', '.join(fields)}) VALUES ({', '.join(fields.values())})")
        return pid if ok else None, error

    def state(self, pid):
        return self.root(f"SELECT CONCAT((SELECT COUNT(*) FROM e4_effect), '|', COALESCE((SELECT consumed FROM "
                         f"e4_permit WHERE permit_id = X'{pid}'), '-'), '|', (SELECT COUNT(*) FROM e4_effect WHERE "
                         f"permit_id = X'{pid}'))")

    def call(self, worker, proc, pid_hex):
        return worker.q(f"CALL pb59_e4_fixture.{proc}(X'{pid_hex}')")


def run_cases(run):
    issuer, fence = run.login("pb59_e4_issuer_login"), run.login("pb59_e4_fence_login")
    marker, clear = run.login("pb59_e4_marker_login"), run.login("pb59_e4_clear_login")
    workers = {1: (marker, MARKER_PROC), 2: (clear, CLEAR_PROC)}
    c = "setup"
    run.check(c, "HARNESS_fence_row", fence.q(
        f"INSERT INTO e4_fence VALUES ({INSTALLATION}, {REALM}, X'{EPOCH}', X'{TIMELINE}', {FENCE}, '{run.uuid}')")[0])
    run.root(f"INSERT INTO e4_proof VALUES ({INSTALLATION}, {REALM}, {GENERATION}, {ORDINAL}, X'{EPOCH}', "
             f"X'{MATERIAL}')")
    run.check(c, "HARNESS_proof_row", run.root("SELECT COUNT(*) FROM e4_proof") == "1")
    for login, role in LOGINS.items():
        session = {"pb59_e4_issuer_login": issuer, "pb59_e4_fence_login": fence, "pb59_e4_marker_login": marker,
                   "pb59_e4_clear_login": clear}[login]
        got = session.one("SELECT CURRENT_ROLE()")
        run.check(c, f"HARNESS_{login}_default_role", got == f"`{role}`@`%`", got)
    consumers = run.root("SELECT GROUP_CONCAT(CONCAT(NAME, '=', ENABLED) ORDER BY NAME) FROM performance_schema."
                         "setup_consumers WHERE NAME LIKE 'events_transactions%'")
    instrument = run.root("SELECT CONCAT(ENABLED, '|', TIMED) FROM performance_schema.setup_instruments "
                          "WHERE NAME = 'transaction'")
    run.check(c, "LAYER_transaction_instrumentation", True, f"{consumers} transaction={instrument}")

    grants_case(run, issuer, fence, marker, clear)
    positive_case(run, issuer, workers)
    refusal_cases(run, issuer, fence, workers)
    rollback_case(run, issuer, workers)
    instrumentation_case(run, issuer, workers)
    for s in (issuer, fence, marker, clear):
        s.close()


def grants_case(run, issuer, fence, marker, clear):
    c = "grants"
    expected = {
        "pb59_e4_marker_worker": {f"GRANT USAGE ON *.* TO `pb59_e4_marker_worker`@`%`",
                                  f"GRANT EXECUTE ON PROCEDURE `{DB}`.`{MARKER_PROC}` TO `pb59_e4_marker_worker`@`%`"},
        "pb59_e4_clear_worker": {f"GRANT USAGE ON *.* TO `pb59_e4_clear_worker`@`%`",
                                 f"GRANT EXECUTE ON PROCEDURE `{DB}`.`{CLEAR_PROC}` TO `pb59_e4_clear_worker`@`%`"},
    }
    for role in ("pb59_e4_marker_worker", "pb59_e4_clear_worker", "pb59_e4_issuer", "pb59_e4_fence"):
        got = run.root(f"SHOW GRANTS FOR {role}").splitlines()
        run.check(c, f"LAYER_grants_{role}", True, " ; ".join(got))
        if role in expected:
            run.check(c, f"REFUSE_{role}_execute_only_own_routine", set(got) == expected[role], " ; ".join(got))
    issuer_grants = run.root("SHOW GRANTS FOR pb59_e4_issuer")
    run.check(c, "REFUSE_issuer_no_consume_effect_execute", "consumed" not in issuer_grants and
              "e4_effect" not in issuer_grants and "EXECUTE" not in issuer_grants and "UPDATE" not in issuer_grants,
              issuer_grants)
    for _, _, definer, _ in OPERATIONS:
        locked = run.root(f"SELECT CONCAT(account_locked, '|', plugin, '|', authentication_string = '') FROM "
                          f"mysql.user WHERE user = '{definer}' AND host = 'localhost'")
        run.check(c, f"REFUSE_{definer}_locked_no_login", locked.startswith("Y|"), locked)
        got = run.root(f"SHOW GRANTS FOR '{definer}'@'localhost'")
        run.check(c, f"LAYER_grants_{definer}", True, got.replace("\n", " ; "))
        roles = run.root(f"SELECT COUNT(*) FROM mysql.role_edges WHERE TO_USER = '{definer}'")
        run.check(c, f"REFUSE_{definer}_no_roles", roles == "0", roles)
    routines = run.root("SELECT GROUP_CONCAT(CONCAT(ROUTINE_NAME, ':', SECURITY_TYPE, ':', DEFINER) ORDER BY "
                        f"ROUTINE_NAME) FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = '{DB}'")
    want = (f"{CLEAR_PROC}:DEFINER:pb59_e4_clear_definer@localhost,"
            f"{MARKER_PROC}:DEFINER:pb59_e4_marker_definer@localhost")
    run.check(c, "POSITIVE_routines_definer_security", routines == want, routines)
    mandatory = run.root("SELECT @@global.mandatory_roles")
    run.check(c, "REFUSE_no_mandatory_roles", mandatory == "", mandatory)
    edges = run.root("SELECT GROUP_CONCAT(CONCAT(FROM_USER, '>', TO_USER) ORDER BY TO_USER) FROM mysql.role_edges")
    run.check(c, "POSITIVE_role_edges_exactly_test_logins", edges == ",".join(
        f"{role}>{login}" for login, role in sorted(LOGINS.items())), edges)
    tables = ("e4_fence", "e4_proof", "e4_permit", "e4_effect")
    probe = {
        "SELECT": "SELECT COUNT(*) FROM pb59_e4_fixture.{t}",
        "INSERT": "INSERT INTO pb59_e4_fixture.{t} () VALUES ()",
        "UPDATE": "UPDATE pb59_e4_fixture.{t} SET installation_id = installation_id",
        "DELETE": "DELETE FROM pb59_e4_fixture.{t}",
    }
    for name, session in (("marker_worker", marker), ("clear_worker", clear)):
        for t in tables:
            for verb, sql in probe.items():
                if t == "e4_effect" and verb == "UPDATE":
                    sql = "UPDATE pb59_e4_fixture.{t} SET purpose = purpose"
                ok, _, error = session.q(sql.format(t=t))
                run.check(c, f"REFUSE_{name}_{verb.lower()}_{t}", not ok and "denied" in error, error)
        ok, _, error = session.q("SELECT COUNT(*) FROM performance_schema.events_transactions_current")
        run.check(c, f"REFUSE_{name}_performance_schema", not ok and "denied" in error, error)
        ok, _, error = session.q("SET ROLE pb59_e4_issuer")
        run.check(c, f"REFUSE_{name}_assume_issuer", not ok, error)
    for name, session, proc in (("marker_worker", marker, CLEAR_PROC), ("clear_worker", clear, MARKER_PROC)):
        ok, _, error = session.q(f"CALL pb59_e4_fixture.{proc}(X'{'00' * 32}')")
        run.check(c, f"REFUSE_{name}_other_routine", not ok and "denied" in error, error)
    for verb, sql in (("update_consumed", "UPDATE e4_permit SET consumed = TRUE"),
                      ("select_permit", "SELECT COUNT(*) FROM e4_permit"),
                      ("insert_consumed", f"INSERT INTO e4_permit (permit_id, consumed) VALUES (X'{'01' * 32}', 1)"),
                      ("insert_effect", f"INSERT INTO e4_effect (permit_id) VALUES (X'{'01' * 32}')"),
                      ("update_fence", "UPDATE e4_fence SET fence_token = fence_token + 1"),
                      ("insert_proof", f"INSERT INTO e4_proof VALUES (1, 1, 9, 9, X'{EPOCH}', X'{MATERIAL}')"),
                      ("call_marker", f"CALL pb59_e4_fixture.{MARKER_PROC}(X'{'00' * 32}')"),
                      ("call_clear", f"CALL pb59_e4_fixture.{CLEAR_PROC}(X'{'00' * 32}')")):
        ok, _, error = issuer.q(sql)
        run.check(c, f"REFUSE_issuer_{verb}", not ok and "denied" in error, error)
    for verb, sql in (("insert_permit", f"INSERT INTO e4_permit (permit_id) VALUES (X'{'02' * 32}')"),
                      ("select_permit", "SELECT COUNT(*) FROM e4_permit"),
                      ("insert_effect", f"INSERT INTO e4_effect (permit_id) VALUES (X'{'02' * 32}')"),
                      ("insert_proof", f"INSERT INTO e4_proof VALUES (1, 1, 9, 9, X'{EPOCH}', X'{MATERIAL}')"),
                      ("update_fence_key", "UPDATE e4_fence SET installation_id = installation_id + 100"),
                      ("delete_fence", "DELETE FROM e4_fence"),
                      ("call_marker", f"CALL pb59_e4_fixture.{MARKER_PROC}(X'{'00' * 32}')")):
        ok, _, error = fence.q(sql)
        run.check(c, f"REFUSE_fence_{verb}", not ok and "denied" in error, error)
    run.check(c, "REFUSE_grant_probes_wrote_nothing", run.root(
        "SELECT CONCAT((SELECT COUNT(*) FROM e4_permit), '|', (SELECT COUNT(*) FROM e4_effect), '|', "
        "(SELECT COUNT(*) FROM e4_fence), '|', (SELECT COUNT(*) FROM e4_proof), '|', "
        "(SELECT fence_token FROM e4_fence))") == f"0|0|1|1|{FENCE}")


def positive_case(run, issuer, workers):
    for purpose, (worker, proc) in workers.items():
        c = f"positive_{proc}"
        worker.q("SET SESSION time_zone = '+10:00'")
        ident = run.begin(worker)
        if not run.check(c, "HARNESS_transaction_open", ident):
            continue
        connection, thread = ident
        event, detail = run.event(issuer, thread)
        run.check(c, "POSITIVE_performance_schema_identity", event and detail == "READ WRITE|NO", detail)
        if not event:
            continue
        pid, error = run.permit(issuer, purpose, connection, thread, event)
        if not run.check(c, "POSITIVE_issuer_committed_permit", pid, error):
            continue
        ok, _, error = run.call(worker, proc, pid)
        run.check(c, "POSITIVE_call_admitted", ok, error)
        run.check(c, "POSITIVE_uncommitted_invisible_to_others", run.state(pid) == "0|0|0", run.state(pid))
        tz = worker.one("SELECT @@session.time_zone")
        run.check(c, "LAYER_caller_session_time_zone_after_call", True, f"set +10:00 before, {tz} after")
        if run.observation_checked:
            run.check(c, "POSITIVE_success_keeps_caller_zone", tz == "+10:00", tz)
        ok, _, error = worker.q("COMMIT")
        run.check(c, "POSITIVE_worker_commit", ok, error)
        run.check(c, "POSITIVE_one_effect_one_consumed_permit", run.state(pid) == "1|1|1", run.state(pid))
        run.check(c, "LAYER_caller_still_holds_only_execute", True, worker.one("SELECT CURRENT_ROLE()"))
        effect = run.root("SELECT CONCAT_WS('|', installation_id, realm_id, HEX(restore_epoch), root_generation, "
                          "root_ordinal, purpose, HEX(approval_id) = (SELECT HEX(approval_id) FROM e4_permit WHERE "
                          f"permit_id = X'{pid}'), HEX(materialization)) FROM e4_effect WHERE permit_id = X'{pid}'")
        run.check(c, "POSITIVE_effect_scope_and_approval", effect == "|".join(
            [str(INSTALLATION), str(REALM), EPOCH.upper(), str(GENERATION), str(ORDINAL), str(purpose), "1",
             MATERIAL.upper()]), effect)
        ident = run.begin(worker)
        ok, _, error = run.call(worker, proc, pid)
        worker.q("ROLLBACK")
        run.check(c, "REFUSE_replay_in_next_transaction", not ok and REFUSED in error, error)
        run.root("DELETE FROM e4_effect")  # root cleanup so later cases count from zero


def refusal_cases(run, issuer, fence, workers):
    marker, marker_proc = workers[1]
    clear, clear_proc = workers[2]
    other = run.login("pb59_e4_marker_login")

    def attempt(label, purpose=1, worker=None, proc=None, mode="READ WRITE", bind=None, override=None,
                before=None, after=None, call_hex=None, expect=REFUSED, consumed_before="0"):
        c = f"refuse_{label}"
        worker, proc = worker or workers[purpose][0], proc or workers[purpose][1]
        ident = run.begin(worker, mode) if mode is not None else None
        if mode is None:
            worker.q("ROLLBACK")
            worker.q("SET autocommit = 1")
            ident = tuple(int(x) for x in worker.one(
                "SELECT CONCAT(CONNECTION_ID(), ' ', PS_CURRENT_THREAD_ID())").split())
        if not run.check(c, "HARNESS_session_identity", ident):
            return
        event = None
        if mode is not None:
            event, detail = run.event(issuer, ident[1])
            run.check(c, "LAYER_bound_event", True, f"{event} {detail}")
        connection, thread = bind(ident) if bind else ident
        pid, error = run.permit(issuer, purpose, connection, thread, event or 999999999, **(override or {}))
        if not run.check(c, "HARNESS_permit_issued", pid, error):
            return
        if consumed_before == "1":
            run.root(f"UPDATE e4_permit SET consumed = TRUE WHERE permit_id = X'{pid}'")
        if before:
            before(c)
        before_state = run.state(pid)
        worker.q("SET SESSION time_zone = '-03:00'")
        ok, _, error = run.call(worker, proc, call_hex or pid)
        zone = worker.one("SELECT @@session.time_zone")
        open_after = run.root("SELECT COALESCE(GROUP_CONCAT(STATE), 'none') FROM performance_schema."
                              f"events_transactions_current WHERE THREAD_ID = {ident[1]}")
        worker.q("COMMIT")
        if after:
            after(c)
        if mode is None:
            worker.q("SET autocommit = 1")
        run.check(c, f"REFUSE_{label}", not ok and expect in error, error)
        run.check(c, f"REFUSE_{label}_no_effect_no_consume", run.state(pid).split("|", 1)[1] ==
                  f"{consumed_before}|0" and before_state == run.state(pid), f"{before_state} -> {run.state(pid)}")
        run.check(c, f"LAYER_{label}_caller_transaction_after_refusal", True, f"caller transaction {open_after}")
        if run.observation_checked:
            run.check(c, f"POSITIVE_{label}_refusal_keeps_caller_zone", zone == "-03:00", zone)

    attempt("missing_permit", call_hex="AB" * 32)
    attempt("malformed_permit_length", call_hex="AB" * 31)
    attempt("expired_permit", override={"expires_at": "UTC_TIMESTAMP(6) - INTERVAL 1 SECOND"})
    attempt("consumed_permit", consumed_before="1")
    attempt("marker_permit_on_clear_routine", purpose=1, worker=clear, proc=clear_proc)
    attempt("clear_permit_on_marker_routine", purpose=2, worker=marker, proc=marker_proc)

    def bump(c):
        run.check(c, "HARNESS_fence_advanced", fence.q("UPDATE e4_fence SET fence_token = fence_token + 1")[0])

    def restore(c):
        run.check(c, "HARNESS_fence_restored", fence.q(f"UPDATE e4_fence SET fence_token = {FENCE}")[0])

    attempt("fence_advanced_after_issue", before=bump, after=restore)
    attempt("fence_token_mismatch", override={"fence_token": str(FENCE + 1)})
    attempt("root_without_proof", override={"root_generation": str(GENERATION + 1)})
    attempt("ordinal_without_proof", purpose=2, override={"root_ordinal": str(ORDINAL + 1)})
    attempt("proof_materialization_mismatch", override={"materialization": f"X'{'34' * 32}'"})
    attempt("restore_epoch_mismatch", override={"restore_epoch": f"X'{'12' * 16}'"})
    attempt("timeline_mismatch", purpose=2, override={"timeline": f"X'{'23' * 32}'"})
    attempt("server_uuid_mismatch", override={"server_uuid": "'00000000-0000-0000-0000-000000000000'"})
    attempt("other_realm_fence", override={"realm_id": str(REALM + 1)})

    # Another connection's open read-write transaction: the permit is bound to it, presented by this one.
    other_ident = run.begin(other)
    other_event, _ = run.event(issuer, other_ident[1]) if other_ident else (None, None)
    if run.check("refuse_other_connection", "HARNESS_other_transaction_open", other_ident and other_event):
        attempt("other_connection_transaction", bind=lambda ident: other_ident,
                override={"transaction_event_id": str(other_event)})
    other.q("ROLLBACK")

    def thread_off(ident):
        return ident[0], ident[1] + 1

    attempt("thread_mismatch", bind=thread_off)
    # This connection's earlier transaction: bind, roll back, start again, present the permit for the old event.
    c = "refuse_earlier_transaction"
    ident = run.begin(marker)
    event, _ = run.event(issuer, ident[1])
    marker.q("ROLLBACK")
    ident2 = run.begin(marker)
    event2, _ = run.event(issuer, ident2[1])
    run.check(c, "LAYER_event_changes_per_transaction", event != event2, f"{event} -> {event2}")
    pid, error = run.permit(issuer, 1, ident[0], ident[1], event)
    if run.check(c, "HARNESS_permit_issued", pid, error):
        ok, _, error = run.call(marker, marker_proc, pid)
        marker.q("COMMIT")
        run.check(c, "REFUSE_earlier_transaction_event", not ok and REFUSED in error, error)
        run.check(c, "REFUSE_earlier_transaction_event_no_effect_no_consume", run.state(pid) == "0|0|0",
                  run.state(pid))
    attempt("autocommit_no_transaction", mode=None)
    attempt("read_only_transaction", mode="READ ONLY", expect="READ ONLY")
    # Both permits of one approval: the issuer cannot mint a replacement for the same ledger approval.
    c = "refuse_replacement_permit"
    ident = run.begin(marker)
    event, _ = run.event(issuer, ident[1])
    pid, error = run.permit(issuer, 1, *ident, event, approval_id=f"X'{'77' * 32}'")
    pid2, error2 = run.permit(issuer, 1, *ident, event, approval_id=f"X'{'77' * 32}'",
                              transaction_event_id=str(event + 1000))
    run.check(c, "REFUSE_second_permit_same_approval", pid and not pid2 and "Duplicate" in error2, error2)
    pid3, error3 = run.permit(issuer, 1, *ident, event)
    run.check(c, "REFUSE_second_permit_same_transaction", not pid3 and "Duplicate" in error3, error3)
    pid4, error4 = run.permit(issuer, 2, *ident, event + 2000, prior_approval="NULL")
    run.check(c, "REFUSE_clearance_permit_without_prior", not pid4 and "check constraint" in error4.lower(), error4)
    marker.q("ROLLBACK")
    other.close()


def rollback_case(run, issuer, workers):
    for purpose, (worker, proc) in workers.items():
        c = f"rollback_{proc}"
        ident = run.begin(worker)
        event, _ = run.event(issuer, ident[1])
        pid, error = run.permit(issuer, purpose, *ident, event)
        if not run.check(c, "HARNESS_permit_issued", pid, error):
            continue
        ok, _, error = run.call(worker, proc, pid)
        run.check(c, "POSITIVE_call_admitted", ok, error)
        worker.q("ROLLBACK")
        run.check(c, "REFUSE_rollback_leaves_no_effect_no_consume", run.state(pid) == "0|0|0", run.state(pid))
        ident2 = run.begin(worker)
        event2, _ = run.event(issuer, ident2[1])
        run.check(c, "LAYER_same_connection_new_event", ident2[0] == ident[0] and event2 != event,
                  f"{ident}/{event} -> {ident2}/{event2}")
        ok, _, error = run.call(worker, proc, pid)
        worker.q("ROLLBACK")
        run.check(c, "REFUSE_old_permit_same_connection_new_transaction", not ok and REFUSED in error, error)
        login = {1: "pb59_e4_marker_login", 2: "pb59_e4_clear_login"}[purpose]
        fresh = run.login(login)
        ident3 = run.begin(fresh)
        ok, _, error = run.call(fresh, proc, pid)
        fresh.q("ROLLBACK")
        fresh.close()
        run.check(c, "REFUSE_old_permit_after_reconnect", not ok and REFUSED in error and ident3[0] != ident[0], error)
        run.check(c, "REFUSE_old_permit_never_consumed", run.state(pid) == "0|0|0", run.state(pid))


def instrumentation_case(run, issuer, workers):
    worker, proc = workers[1]
    def consumer(name):
        return lambda value, thread: (f"UPDATE performance_schema.setup_consumers SET ENABLED = '{value}' "
                                      f"WHERE NAME = '{name}'")

    def instrument(value, thread):
        return f"UPDATE performance_schema.setup_instruments SET ENABLED = '{value}' WHERE NAME = 'transaction'"

    def worker_thread(value, thread):
        return f"UPDATE performance_schema.threads SET INSTRUMENTED = '{value}' WHERE THREAD_ID = {thread}"

    switches = [("consumer_disabled", consumer("events_transactions_current")), ("instrument_disabled", instrument)]
    if run.observation_checked:
        # Core #262: the routine also requires the worker thread's and the two parent consumers' observation.
        switches += [("global_instrumentation_disabled", consumer("global_instrumentation")),
                     ("thread_instrumentation_disabled", consumer("thread_instrumentation")),
                     ("worker_thread_uninstrumented", worker_thread)]
    for label, switch in switches:
        c = f"instrumentation_{label}"
        ident = run.begin(worker)
        event, _ = run.event(issuer, ident[1])
        pid, error = run.permit(issuer, 1, *ident, event)
        if not run.check(c, "HARNESS_permit_issued", pid, error):
            continue
        off, on = switch("NO", ident[1]), switch("YES", ident[1])
        worker.q("SET SESSION time_zone = '+05:30'")
        run.root(off)
        try:
            still = run.root("SELECT COUNT(*) FROM performance_schema.events_transactions_current WHERE "
                             f"THREAD_ID = {ident[1]} AND EVENT_ID = {event} AND STATE = 'ACTIVE'")
            ok, _, error = run.call(worker, proc, pid)
            zone = worker.one("SELECT @@session.time_zone")
            worker.q("COMMIT")
        finally:
            run.root(on)
        run.check(c, f"LAYER_{label}_bound_event_row_still_active", True, still)
        run.check(c, f"REFUSE_{label}_fails_closed", not ok and REFUSED in error, error or "admitted and committed")
        if run.observation_checked:
            run.check(c, f"POSITIVE_{label}_refusal_keeps_caller_zone", zone == "+05:30", zone)
        run.check(c, f"REFUSE_{label}_no_effect_no_consume", run.state(pid).endswith("|0|0"), run.state(pid))
        run.root("DELETE FROM e4_effect")
        # The bound transaction rolls back while observation is off; the same connection starts a new one and
        # presents the old permit. The physical transaction changed, so this must refuse.
        ident = run.begin(worker)
        event, _ = run.event(issuer, ident[1])
        pid, error = run.permit(issuer, 1, *ident, event)
        if not run.check(c, "HARNESS_replay_permit_issued", pid, error):
            continue
        run.root(off)
        try:
            worker.q("ROLLBACK")
            worker.q("START TRANSACTION READ WRITE")
            seen = run.root("SELECT GROUP_CONCAT(CONCAT_WS(':', EVENT_ID, STATE, COALESCE(END_EVENT_ID, '-'))) FROM "
                            f"performance_schema.events_transactions_current WHERE THREAD_ID = {ident[1]}")
            ok, _, error = run.call(worker, proc, pid)
            worker.q("COMMIT")
        finally:
            run.root(on)
        run.check(c, f"LAYER_{label}_rows_seen_after_rollback", True, f"bound event {event}; current rows {seen}")
        run.check(c, f"REFUSE_{label}_replay_in_new_transaction", not ok and REFUSED in error,
                  error or "admitted and committed in a different transaction")
        run.check(c, f"REFUSE_{label}_replay_no_effect_no_consume", run.state(pid).endswith("|0|0"), run.state(pid))
        run.root("DELETE FROM e4_effect")
        run.root(f"UPDATE e4_permit SET consumed = FALSE WHERE permit_id = X'{pid}'")
        # Observation disabled before the transaction starts: the issuer cannot bind it at all.
        run.root(off)
        try:
            ident = run.begin(worker)
            event, detail = run.event(issuer, ident[1])
            worker.q("ROLLBACK")
        finally:
            run.root(on)
        run.check(c, f"REFUSE_{label}_issuer_cannot_observe_new_transaction", event is None, detail)
    c = "instrumentation_restored"
    ident = run.begin(worker)
    event, _ = run.event(issuer, ident[1])
    pid, error = run.permit(issuer, 1, *ident, event)
    ok, _, error = run.call(worker, proc, pid) if pid else (False, [], error)
    worker.q("COMMIT")
    run.check(c, "POSITIVE_restored_observation_admits", ok and run.state(pid).endswith("|1|1"),
              f"{error} {run.state(pid) if pid else ''}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    version = subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True, text=True).stdout
    if " 8.0." not in version:
        die("this runner covers MySQL 8.0 only")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists")
    root.mkdir(mode=0o700)
    server = Server(root, user)
    passwords = {login: secrets.token_urlsafe(24) for login in LOGINS}
    fixture = render()
    try:
        server.start()
        if server.sql("", stdin=fixture) is None:
            die("fixture did not load")
        setup = "".join(f"CREATE USER '{login}'@'localhost' IDENTIFIED BY '{passwords[login]}';\n"
                        f"GRANT {role} TO '{login}'@'localhost';\n"
                        f"SET DEFAULT ROLE {role} TO '{login}'@'localhost';\n" for login, role in LOGINS.items())
        if server.sql("", stdin=setup) is None:  # passwords over stdin, never a command line
            die("test logins failed")
        run = Run(server, passwords)
        run_cases(run)
        checks = run.checks
        left = server.sql("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER LIKE 'pb59_e4_%'")
        checks.append({"case": "after", "check": "no_sessions_left", "ok": left == "0", "detail": left})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    source = FIXTURE.parent.parent.parent
    head = subprocess.run(["git", "-C", str(source), "rev-parse", "HEAD"], capture_output=True,
                          text=True).stdout.strip()
    report = {"approval": args.approval, "release_acceptance": False, "head": head, "mysqld": version.strip(),
              "fixture_sha256": hashlib.sha256(fixture.encode()).hexdigest(),
              "scope": "test-only: Codex's E4 fixture rendered unchanged into a disposable MySQL 8.0; HARNESS test "
                       "logins, fence and proof rows; inert effects and synthetic proof samples only; not Core "
                       "integration, not release acceptance",
              "checks": checks, "failed": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    for c in failed:
        print(f"FAIL {c['case']} {c['check']}: {c['detail']}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
