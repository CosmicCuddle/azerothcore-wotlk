#!/usr/bin/env python3
"""TEST-ONLY: CS01's unchanged native MySqlCustodyConnection (Core #274) against a real, disposable MySQL 8.0.46.

The four headers under test (the native owner, the completion primitive, the transaction identity pin and the
scalar storage) and MySQLWorkaround.h are taken from the pinned commit, and their blob hashes are checked before every
build. They are never copied into this branch or edited. nco_client.cpp reaches the private capture and completion
methods through a test-only explicit specialization of the existing friend template MySqlCustodyObserver. It is
built against the real libmysqlclient, plain and with ASan/UBSan, and the suite runs once per build.

The protected executor does not exist yet, so the test owner prepares and executes the fixed CALL itself on
Borrow() and hands the statement to CompleteProtectedCall. Each case reports four separate answers:

  wire shape + reattestation   CompleteProtectedCall's return, and how often the authority callback ran (it only
                               runs after the scalar was accepted, the statement closed and the first event check).
  continuity                   the root oracle's Performance Schema transaction events for the owner's thread:
                               events_transactions_current before the CALL, and events_transactions_history_long
                               for the whole session, which survives the owner closing its connection.
  commit attempt               top-level statement/sql/commit events of the owner's thread.
  row effect                   the marker readback on a root connection after the owner's session ended.

The real event-observation SQL is exercised as is, with and without Performance Schema SELECT grants, with the
consumer or instrument it requires disabled, and with the owner's thread not instrumented.

Check prefixes: OWNER (the native owner's return values and state), CLIENT_API, REAL_MYSQL (root oracle),
HARNESS. Nothing here is a protected executor, a protected commit or acceptance of one.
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
import run_call_conformance as rc  # noqa: E402  (oracle helpers: Worker, transaction, wait_state)

PIN = "821679475695bbeb5180eb83cf1447f98bd1b4a0"
IMPL = "src/server/database/Database/Implementation/"
PINNED = (
    (IMPL + "PB59MySqlCustodyConnection.h", "63cd16c887d8bbbf50b436ea26bce3af926cc249"),
    (IMPL + "PB59PreparedCallCompletion.h", "6c99ce020600978e1c6d8f8240df9f78187eae40"),
    (IMPL + "PB59PreparedCallTransactionIdentity.h", "2931cc06003b7b772f5198659ca71d4fc606cfa5"),
    (IMPL + "PB59PreparedCallScalar.h", "b78c41fc6779f34656ba0ac50067f65ff3e21067"),
    ("src/server/database/Database/MySQLWorkaround.h", "04bfad2072f0468f235ddc0023475d827e90f602"),
)
DB = "pb59_nco"
U42 = "SELECT CAST(42 AS UNSIGNED) AS v;"
MARK = f"INSERT INTO {DB}.marker (tag) VALUES (t);"
PROCEDURES = {
    "ok": MARK + U42,
    "commit_restart": MARK + "COMMIT; START TRANSACTION;" + U42,
    "implicit_start": MARK + "START TRANSACTION;" + U42,
    "zero_rows": MARK + "SELECT CAST(42 AS UNSIGNED) AS v FROM DUAL WHERE FALSE;",
    "internal_commit": MARK + "COMMIT;" + U42,
    "signed": MARK + "SELECT CAST(42 AS SIGNED) AS v;",
    "sleep_in_drain": MARK + U42 + "DO SLEEP(60);",
}

# name: (user, steps, hook, expectations)
#   steps: begin | begin_rr | insert | capture | call:<procedure>:<authority> | commit
#   hook:  root action before the step named in it: (step index, action)
#   expectations:
#     ok: {step: expected ok or value} for the steps that matter (call: the value string or None)
#     authority: authority callback count for the call step
#     owner_commits: top-level COMMIT statements expected on the owner's thread
#     applied: marker committed in the end
#     boundary: whether a transaction boundary falls between capture and the end of the call (None: n/a)
#     closed_after: the step after which Current() and Borrow() must be false
OK = "call:ok:allow"
SCENARIOS = {
    # ordinary path controls: no protected capture
    "ordinary_commit_restart_lease": ("ops", ["begin_rr", "insert", "commit"], None,
                                      dict(ok={"commit": True}, owner_commits=1, applied=True, closed_after="commit")),
    "ordinary_commit_plain_lease": ("ops", ["begin", "insert", "commit"], None,
                                    dict(ok={"commit": True}, owner_commits=1, applied=True, closed_after="commit")),
    # protected path
    "protected_accept_then_commit": ("ops", ["begin_rr", "capture", OK, "commit"], None,
                                     dict(ok={"capture": True, "call": "42", "commit": False}, authority=1,
                                          owner_commits=0, applied=False, boundary=False, closed_after="commit")),
    "capture_then_ordinary_commit": ("ops", ["begin_rr", "insert", "capture", "commit"], None,
                                     dict(ok={"insert": True, "capture": True, "commit": False}, owner_commits=0,
                                          applied=False, closed_after="commit")),
    "call_without_capture": ("ops", ["begin_rr", OK, "commit"], None,
                             dict(ok={"call": None, "commit": False}, authority=0, owner_commits=0, applied=False,
                                  closed_after="call")),
    "capture_without_physical_thread": ("ops", ["begin", "insert", "capture", "commit"], None,
                                        dict(ok={"capture": False, "commit": False}, owner_commits=0, applied=False,
                                             closed_after="capture")),
    "changed_event_commit_restart": ("ops", ["begin_rr", "capture", "call:commit_restart:allow", "commit"], None,
                                     dict(ok={"capture": True, "call": None, "commit": False}, authority=0,
                                          owner_commits=0, applied=True, boundary=True, closed_after="call")),
    "changed_event_implicit_start": ("ops", ["begin_rr", "capture", "call:implicit_start:allow", "commit"], None,
                                     dict(ok={"capture": True, "call": None, "commit": False}, authority=0,
                                          owner_commits=0, applied=True, boundary=True, closed_after="call")),
    "authority_refuses": ("ops", ["begin_rr", "capture", "call:ok:refuse", "commit"], None,
                          dict(ok={"call": None, "commit": False}, authority=1, owner_commits=0, applied=False,
                               boundary=False, closed_after="call")),
    "authority_drift_commit": ("ops", ["begin_rr", "capture", "call:ok:drift_commit", "commit"], None,
                               dict(ok={"call": None, "commit": False}, authority=1, owner_commits=1, applied=True,
                                    boundary=True, closed_after="call")),
    "authority_drift_rollback": ("ops", ["begin_rr", "capture", "call:ok:drift_rollback", "commit"], None,
                                 dict(ok={"call": None, "commit": False}, authority=1, owner_commits=0,
                                      applied=False, boundary=True, closed_after="call")),
    "refused_zero_rows_close_fails": ("ops", ["begin_rr", "capture", "call:zero_rows:allow", "commit"], None,
                                      dict(ok={"call": None, "commit": False}, authority=0, owner_commits=0,
                                           applied=False, boundary=False, closed_after="call")),
    "refused_internal_commit_close_fails": ("ops", ["begin_rr", "capture", "call:internal_commit:allow", "commit"],
                                            None,
                                            dict(ok={"call": None, "commit": False}, authority=0, owner_commits=0,
                                                 applied=True, boundary=True, closed_after="call")),
    "refused_signed_scalar": ("ops", ["begin_rr", "capture", "call:signed:allow", "commit"], None,
                              dict(ok={"call": None, "commit": False}, authority=0, owner_commits=0, applied=False,
                                   boundary=False, closed_after="call")),
    "killed_during_drain": ("ops", ["begin_rr", "capture", "call:sleep_in_drain:allow", "commit"], (2, "kill"),
                            dict(ok={"call": None, "commit": False}, authority=0, owner_commits=0, applied=False,
                                 boundary=None, closed_after="call")),
    # real event observation SQL: visibility
    "visibility_no_ps_grant": ("nops", ["begin_rr", "insert", "capture", "commit"], None,
                               dict(ok={"begin_rr": True, "capture": False, "commit": False}, owner_commits=0,
                                    applied=False, closed_after="capture", capture_errno=1142)),
    "visibility_consumer_off": ("ops", ["begin_rr", "insert", "capture", "commit"], (2, "consumer_off"),
                                dict(ok={"capture": False, "commit": False}, owner_commits=0, applied=False,
                                     closed_after="capture")),
    "visibility_instrument_off": ("ops", ["begin_rr", "insert", "capture", "commit"], (2, "instrument_off"),
                                  dict(ok={"capture": False, "commit": False}, owner_commits=0, applied=False,
                                       closed_after="capture")),
    "visibility_thread_not_instrumented": ("ops", ["begin_rr", "insert", "capture", "commit"], (2, "thread_off"),
                                           dict(ok={"capture": False, "commit": False}, owner_commits=0,
                                                applied=False, closed_after="capture")),
    "visibility_consumer_off_after_capture": ("ops", ["begin_rr", "capture", OK, "commit"], (2, "consumer_off"),
                                              dict(ok={"capture": True, "call": None, "commit": False}, authority=0,
                                                   owner_commits=0, applied=False, closed_after="call")),
}
COM_ALLOWED = ("statement/com/Prepare", "statement/com/Execute", "statement/com/Close stmt", "statement/com/Quit")


class Worker(rc.Worker):
    """One nco_client process. The password reaches it only through its environment."""

    def __init__(self, binary, sock, user, password, env):  # pylint: disable=super-init-not-called
        self.proc = subprocess.Popen([str(binary), str(sock), user], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, env=dict(env, PB59_NCO_PASSWORD=password))
        self.lines = rc.queue.Queue()
        rc.threading.Thread(target=self._pump, daemon=True).start()


def fetch_pinned(repo, out):
    out.mkdir(parents=True, exist_ok=True)
    found = {}
    for path, blob in PINNED:
        actual = subprocess.run(["git", "-C", str(repo), "rev-parse", f"{PIN}:{path}"], capture_output=True,
                                text=True).stdout.strip()
        if actual != blob:
            dm.die(f"{path} at {PIN} is blob {actual or 'missing'}, want {blob}")
        target = out / pathlib.Path(path).name
        target.write_bytes(subprocess.run(["git", "-C", str(repo), "show", f"{PIN}:{path}"], capture_output=True,
                                          check=True).stdout)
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

    def build(self):
        include = self.root / "pinned"
        self.pinned = fetch_pinned(pathlib.Path(self.args.repo), include)
        for spec in self.args.mutant or []:
            # Mutant runs only: the pinned files are still extracted and checked, then a scratch copy replaces one.
            target, path = spec.split("=", 1)
            data = pathlib.Path(path).read_bytes()
            (include / target).write_bytes(data)
            self.pinned[f"MUTANT {target}"] = hashlib.sha256(data).hexdigest()
        source = pathlib.Path(self.args.client_source or HERE / "nco_client.cpp")
        self.client_sha = hashlib.sha256(source.read_bytes()).hexdigest()
        flags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout
        libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout
        variants = {"plain": [], "asan_ubsan": ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                                                "-fno-omit-frame-pointer"]}
        for name in self.args.builds.split(","):
            binary = self.root / f"nco_client_{name}"
            r = subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-g", *variants[name],
                                f"-I{include}", *flags.split(), str(source), "-o", str(binary), *libs.split()],
                               capture_output=True, text=True)
            if r.returncode:
                dm.die(f"nco_client ({name}) did not compile: {r.stderr[:2000]}")
            self.builds[name] = binary

    def setup(self):
        s = self.server
        s.must(f"CREATE DATABASE {DB}")
        s.must(f"CREATE TABLE {DB}.marker (tag VARCHAR(80) PRIMARY KEY)")
        for name, body in PROCEDURES.items():
            s.must(f"DELIMITER //\nCREATE PROCEDURE {DB}.p_{name}(t VARCHAR(80)) BEGIN {body} END//")
        self.password = os.urandom(16).hex()
        for user in ("ops", "nops"):
            account = f"pb59_nco_{user}@localhost"
            s.must(f"CREATE USER {account} IDENTIFIED BY '{self.password}'")
            s.must(f"GRANT EXECUTE ON {DB}.* TO {account}")
            s.must(f"GRANT INSERT ON {DB}.marker TO {account}")
        s.must("GRANT SELECT ON performance_schema.* TO pb59_nco_ops@localhost")
        self.defaults = {
            "consumers": s.must("SELECT NAME, ENABLED FROM performance_schema.setup_consumers WHERE NAME IN "
                                "('global_instrumentation', 'thread_instrumentation', 'events_transactions_current',"
                                " 'events_transactions_history_long') ORDER BY NAME"),
            "transaction_instrument": s.must("SELECT ENABLED FROM performance_schema.setup_instruments "
                                             "WHERE NAME = 'transaction'"),
        }

    def hook(self, action, conn):
        if action == "consumer_off":
            self.server.must("UPDATE performance_schema.setup_consumers SET ENABLED = 'NO' "
                             "WHERE NAME = 'events_transactions_current'")
        elif action == "instrument_off":
            self.server.must("UPDATE performance_schema.setup_instruments SET ENABLED = 'NO' "
                             "WHERE NAME = 'transaction'")
        elif action == "thread_off":
            self.server.must("UPDATE performance_schema.threads SET INSTRUMENTED = 'NO' "
                             f"WHERE PROCESSLIST_ID = {int(conn)}")

    def restore(self):
        self.server.must("UPDATE performance_schema.setup_consumers SET ENABLED = 'YES' "
                         "WHERE NAME = 'events_transactions_current'")
        self.server.must("UPDATE performance_schema.setup_instruments SET ENABLED = 'YES' WHERE NAME = 'transaction'")

    # ---- oracle -----------------------------------------------------------------------------------------------
    def history(self, thread):
        """Every statement event of the thread, nested ones included."""
        out = self.sql("SELECT EVENT_ID, IFNULL(NESTING_EVENT_TYPE, ''), IFNULL(NESTING_EVENT_ID, 0), EVENT_NAME, "
                       "MYSQL_ERRNO, ROWS_AFFECTED, IFNULL(LEFT(REPLACE(SQL_TEXT, '\\n', ' '), 60), '') FROM "
                       "performance_schema.events_statements_history_long "
                       f"WHERE THREAD_ID = {int(thread)} ORDER BY EVENT_ID")
        rows = []
        for line in (out.splitlines() if out else []):
            e = line.split("\t")
            rows.append({"id": int(e[0]), "nesting": e[1], "parent": int(e[2]), "name": e[3], "errno": int(e[4]),
                         "affected": int(e[5]), "sql": e[6]})
        return rows

    def transactions(self, thread):
        out = self.sql("SELECT EVENT_ID, STATE, ACCESS_MODE, AUTOCOMMIT FROM "
                       "performance_schema.events_transactions_history_long "
                       f"WHERE THREAD_ID = {int(thread)} ORDER BY EVENT_ID")
        return [dict(zip(("event_id", "state", "access", "autocommit"), line.split("\t")))
                for line in (out.splitlines() if out else [])]

    def server_statements(self, thread):
        out = self.sql("SELECT COUNT(*) FROM performance_schema.prepared_statements_instances "
                       f"WHERE OWNER_THREAD_ID = {int(thread)}")
        return int(out) if out is not None else None

    def applied(self, tag):
        return self.sql(f"SELECT COUNT(*) FROM {DB}.marker WHERE tag = '{tag}'") == "1"

    # ---- one run -----------------------------------------------------------------------------------------------
    def run_case(self, build, name):
        user, steps, hook, expect = SCENARIOS[name]
        tag = f"{name}-{build}"
        case = f"{build}/{name}"
        rec = {"case": case, "build": build, "scenario": name, "tag": tag, "results": {}, "steps": []}
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        worker = Worker(self.builds[build], self.server.sock, f"pb59_nco_{user}", self.password, env)
        thread = None
        try:
            connect = worker.cmd("connect")
            rec["steps"].append(connect)
            if not connect.get("ok"):
                self.check(case, "HARNESS_owner_connected", False, connect)
                return rec
            conn = connect["thread"]
            thread = self.thread_id(conn)
            for index, step in enumerate(steps):
                if hook and hook[0] == index and hook[1] != "kill":
                    self.hook(hook[1], conn)
                if step.startswith("call:"):
                    _, proc, authority = step.split(":")
                    rec["before_call"] = self.transaction(conn)
                    worker.send("call", f"CALL {DB}.p_{proc}('{tag}')", authority)
                    if hook and hook[0] == index and hook[1] == "kill":
                        self.wait_state(conn, lambda r: r[0] == "User sleep", "User sleep")
                        self.sql(f"KILL CONNECTION {int(conn)}")
                    out = worker.read()
                    key = "call"
                elif step == "insert":
                    out = worker.cmd("insert", f"INSERT INTO {DB}.marker (tag) VALUES ('{tag}')")
                    key = "insert"
                else:
                    if step == "capture":
                        rec["before_capture"] = self.transaction(conn)
                    out = worker.cmd(step)
                    key = step
                rec["steps"].append(out)
                rec["results"][key] = out
                if step.startswith("call:"):
                    rec["server_statements_after_call"] = self.server_statements(thread)
            rec["end"] = worker.cmd("state")
        finally:
            worker.finish()
            if hook and hook[1] in ("consumer_off", "instrument_off"):
                self.restore()
        rec["exit"] = worker.proc.returncode
        rec["stderr"] = worker.proc.stderr.read()[-3000:]
        time.sleep(0.2)
        rec["history"] = self.history(thread) if thread else []
        rec["transactions"] = self.transactions(thread) if thread else []
        rec["server_statements_after_disconnect"] = self.server_statements(thread) if thread else None
        rec["applied"] = self.applied(tag)
        self.evaluate(build, name, rec, expect)
        self.records.append(rec)

    # ---- evaluation --------------------------------------------------------------------------------------------
    def evaluate(self, build, name, rec, expect):
        case = rec["case"]
        results, history = rec["results"], rec["history"]
        sanitizer = [m for m in ("AddressSanitizer", "runtime error:") if m in rec["stderr"]]
        self.check(case, "HARNESS_no_sanitizer_report_and_clean_exit", not sanitizer and rec["exit"] == 0,
                   f"exit={rec['exit']} {rec['stderr'][-400:]}")
        for step, want in expect["ok"].items():
            got = results.get(step, {})
            value = got.get("value") if step == "call" else got.get("ok")
            label = f"OWNER_{step}_{'returns_' + want if isinstance(want, str) else want}"
            self.check(case, label, value == want, got)
        if "authority" in expect:
            calls = results.get("call", {}).get("authority_calls")
            self.check(case, f"OWNER_authority_callback_ran_{expect['authority']}", calls == expect["authority"],
                       results.get("call"))

        # The owner is closed from the expected step on, and stays closed.
        closed_at = expect["closed_after"]
        names = [out.get("step") for out in rec["steps"]]
        if closed_at in names:
            for out in rec["steps"][names.index(closed_at):]:
                self.check(case, f"OWNER_closed_from_{closed_at}_on", out.get("current") is False and
                           out.get("borrow") is False, out)
        else:
            self.check(case, f"OWNER_step_{closed_at}_ran", False, names)
        end = rec.get("end") or {}
        self.check(case, "OWNER_closed_at_end", end.get("current") is False and end.get("borrow") is False, end)

        top = [e for e in history if e["nesting"] in ("", "TRANSACTION")]
        commits = [e for e in top if e["name"] == "statement/sql/commit"]
        self.check(case, f"REAL_MYSQL_owner_commit_statements_{expect['owner_commits']}",
                   len(commits) == expect["owner_commits"], [e["name"] for e in top])
        self.check(case, "REAL_MYSQL_readback_applied" if expect["applied"] else "REAL_MYSQL_readback_absent",
                   rec["applied"] == expect["applied"], f"applied={rec['applied']}")
        left = rec["server_statements_after_disconnect"]
        self.check(case, "REAL_MYSQL_no_prepared_statement_left", left in (0, None), left)

        if "call" in results:
            call_events = [e for e in top if e["name"] == "statement/com/Execute" and
                           any(c["parent"] == e["id"] and c["name"] == "statement/sp/stmt" for c in history)]
            self.check(case, "REAL_MYSQL_call_executed_once", len(call_events) == 1, len(call_events))
            if call_events:
                # statement/sp/* events are the CALL's own body: after an internal COMMIT they are recorded at top
                # level, nested in the new transaction.
                after = [e for e in top if e["id"] > call_events[0]["id"] and not e["name"].startswith("statement/sp/")]
                drift = name.startswith("authority_drift")
                foreign = [e["name"] for e in after if e["name"] not in COM_ALLOWED and not (
                    drift and e["name"] in ("statement/sql/commit", "statement/sql/rollback", "statement/sql/begin"))]
                writes = [e["id"] for e in after if e["affected"] > 0 or
                          any(c["parent"] == e["id"] for c in history)]
                self.check(case, "REAL_MYSQL_only_owner_reads_after_call", not foreign and not writes,
                           f"foreign={foreign} writes={writes} after={[e['name'] for e in after]}")
        if expect.get("capture_errno"):
            errs = [e["errno"] for e in top if e["errno"]]
            self.check(case, f"REAL_MYSQL_capture_read_refused_{expect['capture_errno']}",
                       expect["capture_errno"] in errs, errs)

        # continuity: the session's transaction events after the fact
        txs = rec["transactions"]
        rec["transaction_chain"] = [f"{t['event_id']}:{t['state']}" for t in txs]
        before = rec.get("before_call") or rec.get("before_capture") or {}
        pinned = before.get("event_id")
        later = [t for t in txs if pinned and int(t["event_id"]) > int(pinned)]
        if expect.get("boundary") is not None:
            if expect["boundary"]:
                # The pinned transaction was ended by the CALL or the callback, not by the owner's disconnect: it
                # committed, or a later transaction followed it on the same thread.
                self.check(case, "REAL_MYSQL_pinned_transaction_ended_inside_call",
                           bool(later) or any(t["event_id"] == pinned and t["state"] == "COMMITTED" for t in txs),
                           f"pinned={pinned} chain={rec['transaction_chain']}")
            else:
                self.check(case, "REAL_MYSQL_pinned_transaction_was_the_last", not later and
                           not any(t["event_id"] == pinned and t["state"] == "COMMITTED" for t in txs),
                           f"pinned={pinned} chain={rec['transaction_chain']}")
        if not expect["applied"] and before.get("event_id"):
            pinned = before["event_id"]
            self.check(case, "REAL_MYSQL_pinned_transaction_rolled_back",
                       any(t["event_id"] == pinned and t["state"] == "ROLLED BACK" for t in txs) or
                       name == "killed_during_drain", f"pinned={pinned} chain={rec['transaction_chain']}")

    # ---- driver ------------------------------------------------------------------------------------------------
    def main(self):
        user, version = dm.preflight(self.args.approval, self.args.allow_root_daemon)
        self.root.mkdir(parents=True)
        self.build()
        self.server = dm.Server(self.root, user, [
            "--performance-schema-consumer-events-statements-history-long=ON",
            "--performance-schema-events-statements-history-long-size=100000",
            "--performance-schema-consumer-events-transactions-history-long=ON",
            "--performance-schema-events-transactions-history-long-size=100000"])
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
                   for p in [HERE / "run_nco_check.py", HERE / "nco_client.cpp", HERE / "run_call_conformance.py",
                             HERE / "disposable_mysql.py"]}
        report = {"release_acceptance": False, "approval": self.args.approval, "mysqld": version, "pin": PIN,
                  "pinned_blobs": self.pinned, "performance_schema_defaults": self.defaults,
                  "client_source_sha256": self.client_sha, "source_sha256": sources, "checks": self.checks,
                  "runs": self.records, "summary": summary}
        path = self.root / "nco_check_report.json"
        path.write_text(json.dumps(report, indent=1, default=str) + "\n")
        table = self.root / "nco_check_table.md"
        table.write_text(results_table(self.records))
        print(json.dumps(summary, indent=1))
        print(f"report: {path} sha256 {hashlib.sha256(path.read_bytes()).hexdigest()}")
        print(f"table: {table} sha256 {hashlib.sha256(table.read_bytes()).hexdigest()}")
        sys.exit(1 if failed else 0)


def results_table(records):
    lines = ["# Native CALL owner on MySQL 8.0.46: wire shape, continuity, commit attempt, effect", "",
             "Owner columns are the native owner's own returns. Continuity is the session's transaction events "
             "(Performance Schema events_transactions_history_long, EVENT_ID:STATE). Commit attempt counts top-level "
             "COMMIT statements on the owner's thread. Effect is the root readback of the marker.", "",
             "| Build | Scenario | capture | CompleteProtectedCall | authority calls | Commit() | transactions | "
             "COMMIT sent | effect |",
             "|---|---|---|---|---|---|---|---|---|"]
    for r in records:
        res = r["results"]
        cap = res.get("capture", {}).get("ok", "-")
        call = res.get("call")
        callv = "-" if call is None else (call.get("value") or "refused")
        calls = "-" if call is None else call.get("authority_calls")
        commit = res.get("commit", {}).get("ok", "-")
        commits = len([e for e in r["history"] if e["nesting"] in ("", "TRANSACTION") and
                       e["name"] == "statement/sql/commit"])
        lines.append(f"| {r['build']} | {r['scenario']} | {cap} | {callv} | {calls} | {commit} | "
                     f"{' '.join(r.get('transaction_chain', []))} | {commits} | "
                     f"{'applied' if r['applied'] else 'absent'} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True, help="new directory for the disposable server and evidence")
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True, help="a git checkout that contains the pinned commit")
    parser.add_argument("--builds", default="plain,asan_ubsan")
    parser.add_argument("--only", help="comma-separated scenarios (development)")
    parser.add_argument("--client-source", help="a different nco_client.cpp (negative runs)")
    parser.add_argument("--mutant", action="append", help="mutant runs only: <header name>=<scratch copy>")
    args = parser.parse_args()
    if pathlib.Path(args.root).exists():
        dm.die(f"{args.root} already exists")
    Run(args).main()


if __name__ == "__main__":
    main()
