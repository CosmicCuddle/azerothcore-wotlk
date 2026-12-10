#!/usr/bin/env python3
"""TEST-ONLY: the private fixed marker executor of CS01's unchanged native MySqlCustodyConnection (Core #277)
against a real, disposable MySQL 8.0.46.

The headers under test are taken from the pinned commit and their blob hashes are checked before every build; they
are never copied into this branch or edited. nex_client.cpp reaches the private methods through a test-only
explicit specialization of the existing friend template MySqlCustodyObserver. Built plain and with ASan/UBSan
against the real libmysqlclient; the suite runs once per build.

The executor prepares, binds and executes its own fixed CALL (`pb59_lock_restart_marker(?)` or
`pb59_record_restart_marker(?)`, resolved in the connection's default schema) with a 32-byte binary permit. The
routines it calls here are INERT TEST FIXTURES that exist only in disposable schemas: the lock routine takes
FOR UPDATE on a test root-generation row and returns that generation; the record routine returns 1. Each writes an
inert log row keyed by the permit so the row effect can be read back. One schema per variant (wrong final scalar,
SIGNAL, missing routine, no EXECUTE, wrong parameter count, COMMIT inside) gives real prepare and execute refusals.
None of this is a production routine, a custody table, an issuer or an authority fence.

Each case reports separately: the owner's returns and authority callback counts; continuity (the owner thread's
Performance Schema transaction history, and the root-row lock in data_locks); commit attempts and CALL executions
on the owner's thread (statement history); and the inert row effect (root readback after the session ended).

Check prefixes: OWNER, REAL_MYSQL, HARNESS. Not acceptance of a protected executor, an issuer or a fence.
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
import run_nco_check as nco  # noqa: E402  (oracle: history, transactions, server_statements)

PIN = "6944ea9163a96ca85b40e294618bb0acefc666b0"
IMPL = "src/server/database/Database/Implementation/"
PINNED = (
    (IMPL + "PB59MySqlCustodyConnection.h", "3754d74f0b85ef8f030442e2c489bec526d8eda6"),
    (IMPL + "PB59PreparedCallCompletion.h", "b991f6350fc7c7b12dcd63fc33c104438a2932db"),
    (IMPL + "PB59PreparedCallTransactionIdentity.h", "2931cc06003b7b772f5198659ca71d4fc606cfa5"),
    (IMPL + "PB59PreparedCallScalar.h", "b78c41fc6779f34656ba0ac50067f65ff3e21067"),
    ("src/server/database/Database/MySQLWorkaround.h", "04bfad2072f0468f235ddc0023475d827e90f602"),
)
SHARED = "pb59_nex"
GENERATION = 7
CHECK = "IF p IS NULL OR LENGTH(p) <> 32 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'permit shape'; END IF;"


def log(kind):
    return f"INSERT INTO {SHARED}.effect (permit, kind) VALUES (p, '{kind}');"


LOCK = CHECK + log("lock") + f"SELECT generation FROM {SHARED}.root WHERE id = 1 FOR UPDATE;"
RECORD = CHECK + log("record") + "SELECT CAST(1 AS UNSIGNED) AS v;"
# schema: (lock body, record body, parameter list); None = no routine
VARIANTS = {
    "nex_good": (LOCK, RECORD, "p VARBINARY(32)"),
    "nex_final2": (LOCK, CHECK + log("record") + "SELECT CAST(2 AS UNSIGNED) AS v;", "p VARBINARY(32)"),
    "nex_final0": (LOCK, CHECK + log("record") + "SELECT CAST(0 AS UNSIGNED) AS v;", "p VARBINARY(32)"),
    "nex_signal": (CHECK + log("lock") + "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'inert refusal';", RECORD,
                   "p VARBINARY(32)"),
    "nex_twoparam": (LOCK, RECORD, "p VARBINARY(32), q INT"),
    "nex_commit_inside": (LOCK, CHECK + log("record") + "COMMIT; START TRANSACTION; SELECT CAST(1 AS UNSIGNED) AS v;",
                          "p VARBINARY(32)"),
    "nex_noexec": (LOCK, RECORD, "p VARBINARY(32)"),
    "nex_missing": (None, None, None),
}

B = ("begin_rr", True, None)
C = ("capture", True, None)
LOCK_OK = ("lock", str(GENERATION), 2)
MUT_OK = ("mutation", "1", 2)
CP_NONE = ("commit_protected", False, 0)
# name: (schema, capture generation, steps, expectations)
#   step: (command, expected ok or value, expected authority calls or None). Commands: begin_rr, capture, lock[:n],
#         mutation[:n], commit_protected[:n] (n: the authority callback answers false on its n-th call), commit,
#         mutate (ordinary ExecuteMutation of an INSERT into the effect table), lock_zero_permit, locks (oracle only)
#   effect: inert rows committed in the end; commits: top-level COMMIT statements on the owner's thread;
#   calls: CALL executions on the owner's thread; errno: an error the server recorded on the owner's thread
SCENARIOS = {
    "guarded_commit": ("nex_good", GENERATION, [B, C, LOCK_OK, ("locks", None, None), MUT_OK,
                                                 ("commit_protected", True, 1)],
                       dict(effect={"lock", "record"}, commits=1, calls=2)),
    "ordinary_commit_after_mutation": ("nex_good", GENERATION, [B, C, LOCK_OK, MUT_OK, ("commit", False, None)],
                                       dict(effect=set(), commits=0, calls=2)),
    "ordinary_mutation_after_capture": ("nex_good", GENERATION, [B, C, ("mutate", False, None), CP_NONE],
                                        dict(effect=set(), commits=0, calls=0)),
    "ordinary_mutation_control": ("nex_good", GENERATION, [B, ("mutate", True, None), ("commit", True, None)],
                                  dict(effect={"ordinary"}, commits=1, calls=0)),
    "wrong_generation": ("nex_good", GENERATION + 1, [B, C, ("lock", None, 1), CP_NONE],
                         dict(effect=set(), commits=0, calls=1)),
    "zero_generation": ("nex_good", 0, [B, ("capture", False, None), ("lock", None, 0), CP_NONE],
                        dict(effect=set(), commits=0, calls=0)),
    "mutation_before_lock": ("nex_good", GENERATION, [B, C, ("mutation", None, 0), CP_NONE],
                             dict(effect=set(), commits=0, calls=0)),
    "lock_twice": ("nex_good", GENERATION, [B, C, LOCK_OK, ("lock", None, 0), CP_NONE],
                   dict(effect=set(), commits=0, calls=1)),
    "mutation_twice": ("nex_good", GENERATION, [B, C, LOCK_OK, MUT_OK, ("mutation", None, 0), CP_NONE],
                       dict(effect=set(), commits=0, calls=2)),
    "commit_before_mutation": ("nex_good", GENERATION, [B, C, LOCK_OK, CP_NONE],
                               dict(effect=set(), commits=0, calls=1)),
    "final_scalar_two": ("nex_final2", GENERATION, [B, C, LOCK_OK, ("mutation", None, 1), CP_NONE],
                         dict(effect=set(), commits=0, calls=2)),
    "final_scalar_zero": ("nex_final0", GENERATION, [B, C, LOCK_OK, ("mutation", None, 1), CP_NONE],
                          dict(effect=set(), commits=0, calls=2)),
    "prepare_missing_routine": ("nex_missing", GENERATION, [B, C, ("lock", None, 1), CP_NONE],
                                dict(effect=set(), commits=0, calls=0, errno=1305)),
    "prepare_no_execute": ("nex_noexec", GENERATION, [B, C, ("lock", None, 1), CP_NONE],
                           dict(effect=set(), commits=0, calls=0, errno=1370)),
    "parameter_count_mismatch": ("nex_twoparam", GENERATION, [B, C, ("lock", None, 1), CP_NONE],
                                 dict(effect=set(), commits=0, calls=0)),
    "execute_signal": ("nex_signal", GENERATION, [B, C, ("lock", None, 1), CP_NONE],
                       dict(effect=set(), commits=0, calls=1, errno=1644)),
    "execute_lock_wait_on_root_row": ("nex_good", GENERATION, [B, C, ("lock", None, 1), CP_NONE],
                                      dict(effect=set(), commits=0, calls=1, errno=1205, locker=True)),
    "zero_permit": ("nex_good", GENERATION, [B, C, ("lock_zero_permit", None, 0), CP_NONE],
                    dict(effect=set(), commits=0, calls=0)),
    "authority_refuses_preflight": ("nex_good", GENERATION, [B, C, ("lock:1", None, 1), CP_NONE],
                                    dict(effect=set(), commits=0, calls=0)),
    "authority_refuses_completion": ("nex_good", GENERATION, [B, C, ("lock:2", None, 2), CP_NONE],
                                     dict(effect=set(), commits=0, calls=1)),
    "authority_refuses_commit": ("nex_good", GENERATION, [B, C, LOCK_OK, MUT_OK, ("commit_protected:1", False, 1)],
                                 dict(effect=set(), commits=0, calls=2)),
    "record_commits_inside": ("nex_commit_inside", GENERATION, [B, C, LOCK_OK, ("mutation", None, 1), CP_NONE],
                              dict(effect={"lock", "record"}, commits=0, calls=2, boundary=True)),
}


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


class Worker(nco.Worker):
    def __init__(self, binary, sock, user, password, env):  # pylint: disable=super-init-not-called
        self.proc = subprocess.Popen([str(binary), str(sock), user], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, env=dict(env, PB59_NEX_PASSWORD=password))
        self.lines = nco.rc.queue.Queue()
        nco.rc.threading.Thread(target=self._pump, daemon=True).start()


class Run(nco.Run):
    def build(self):
        include = self.root / "pinned"
        self.pinned = fetch_pinned(pathlib.Path(self.args.repo), include)
        for spec in self.args.mutant or []:
            # Mutant runs only: the pinned files are still extracted and checked, then a scratch copy replaces one.
            target, path = spec.split("=", 1)
            data = pathlib.Path(path).read_bytes()
            (include / target).write_bytes(data)
            self.pinned[f"MUTANT {target}"] = hashlib.sha256(data).hexdigest()
        source = HERE / "nex_client.cpp"
        self.client_sha = hashlib.sha256(source.read_bytes()).hexdigest()
        flags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout
        libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout
        variants = {"plain": [], "asan_ubsan": ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                                                "-fno-omit-frame-pointer"]}
        for name in self.args.builds.split(","):
            binary = self.root / f"nex_client_{name}"
            r = subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-g", *variants[name],
                                f"-I{include}", *flags.split(), str(source), "-o", str(binary), *libs.split()],
                               capture_output=True, text=True)
            if r.returncode:
                dm.die(f"nex_client ({name}) did not compile: {r.stderr[:2000]}")
            self.builds[name] = binary

    def setup(self):
        s = self.server
        s.must(f"CREATE DATABASE {SHARED}")
        s.must(f"CREATE TABLE {SHARED}.root (id INT PRIMARY KEY, generation BIGINT UNSIGNED NOT NULL)")
        s.must(f"INSERT INTO {SHARED}.root VALUES (1, {GENERATION})")
        s.must(f"CREATE TABLE {SHARED}.effect (permit VARBINARY(32) NOT NULL, kind VARCHAR(16) NOT NULL, "
               "PRIMARY KEY (permit, kind))")
        self.password = os.urandom(16).hex()
        account = "pb59_nex_owner@localhost"
        s.must(f"CREATE USER {account} IDENTIFIED BY '{self.password}'")
        s.must(f"GRANT SELECT ON performance_schema.* TO {account}")
        s.must(f"GRANT INSERT ON {SHARED}.effect TO {account}")
        for schema, (lock, record, params) in VARIANTS.items():
            s.must(f"CREATE DATABASE {schema}")
            if lock is not None:
                s.must(f"DELIMITER //\nCREATE PROCEDURE {schema}.pb59_lock_restart_marker({params}) "
                       f"BEGIN {lock} END//")
                s.must(f"DELIMITER //\nCREATE PROCEDURE {schema}.pb59_record_restart_marker({params}) "
                       f"BEGIN {record} END//")
            # Default-schema access: EXECUTE everywhere except nex_noexec, which only gets SELECT.
            s.must(f"GRANT {'SELECT' if schema == 'nex_noexec' else 'EXECUTE'} ON {schema}.* TO {account}")
        self.defaults = {"routines": s.must("SELECT ROUTINE_SCHEMA, ROUTINE_NAME FROM information_schema.ROUTINES "
                                            "WHERE ROUTINE_SCHEMA LIKE 'nex%' ORDER BY 1, 2")}

    def effect(self, permit):
        out = self.sql(f"SELECT kind FROM {SHARED}.effect WHERE permit = UNHEX('{permit}') ORDER BY kind")
        return set(out.splitlines()) if out else set()

    def root_row_locks(self, thread):
        return self.sql("SELECT COUNT(*) FROM performance_schema.data_locks WHERE OBJECT_SCHEMA = "
                        f"'{SHARED}' AND OBJECT_NAME = 'root' AND LOCK_TYPE = 'RECORD' AND LOCK_MODE LIKE 'X%' "
                        f"AND THREAD_ID = {int(thread)}")

    def run_case(self, build, name):
        schema, generation, steps, expect = SCENARIOS[name]
        case = f"{build}/{name}"
        permit = hashlib.sha256(f"{name}-{build}-{os.urandom(8).hex()}".encode()).hexdigest()
        rec = {"case": case, "build": build, "scenario": name, "schema": schema, "permit": permit, "steps": []}
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        worker = Worker(self.builds[build], self.server.sock, "pb59_nex_owner", self.password, env)
        thread, locker = None, None
        try:
            connect = worker.cmd("connect", schema)
            rec["connect"] = connect
            if not connect.get("ok"):
                self.check(case, "HARNESS_owner_connected", False, connect)
                return rec
            conn = connect["thread"]
            thread = self.thread_id(conn)
            for command, _, _ in steps:
                base, _, fail = command.partition(":")
                if base == "locks":
                    rec["root_row_locks"] = self.root_row_locks(thread)
                    rec["steps"].append({"step": "locks", "count": rec["root_row_locks"]})
                    continue
                if base == "capture":
                    rec["before_capture"] = self.transaction(conn)
                    out = worker.cmd("capture", str(generation))
                elif base in ("lock", "mutation", "lock_zero_permit"):
                    if expect.get("locker") and locker is None:
                        locker = dm.Session(self.server.sock, "root")
                        locker.q("START TRANSACTION")
                        locker.q(f"SELECT generation FROM {SHARED}.root WHERE id = 1 FOR UPDATE")
                    kind = "mutation" if base == "mutation" else "lock"
                    out = worker.cmd("exec", kind, "00" * 32 if base == "lock_zero_permit" else permit, fail or "0")
                elif base == "commit_protected":
                    out = worker.cmd("commit_protected", fail or "0")
                elif base == "mutate":
                    out = worker.cmd("mutate", f"INSERT INTO {SHARED}.effect (permit, kind) "
                                               f"VALUES (UNHEX('{permit}'), 'ordinary')")
                else:
                    out = worker.cmd(base)
                rec["steps"].append(out)
            rec["end"] = worker.cmd("state")
        finally:
            worker.finish()
            if locker:
                locker.q("ROLLBACK")
                locker.close()
        rec["exit"] = worker.proc.returncode
        rec["stderr"] = worker.proc.stderr.read()[-3000:]
        time.sleep(0.2)
        rec["history"] = self.history(thread) if thread else []
        rec["transactions"] = self.transactions(thread) if thread else []
        rec["transaction_chain"] = [f"{t['event_id']}:{t['state']}" for t in rec["transactions"]]
        rec["server_statements_after_disconnect"] = self.server_statements(thread) if thread else None
        rec["effect"] = sorted(self.effect(permit))
        self.evaluate_nex(name, rec, steps, expect)
        self.records.append(rec)

    def evaluate_nex(self, name, rec, steps, expect):
        case = rec["case"]
        sanitizer = [m for m in ("AddressSanitizer", "runtime error:") if m in rec["stderr"]]
        self.check(case, "HARNESS_no_sanitizer_report_and_clean_exit", not sanitizer and rec["exit"] == 0,
                   f"exit={rec['exit']} {rec['stderr'][-400:]}")
        outs = rec["steps"]
        self.check(case, "HARNESS_every_step_answered", len(outs) == len(steps), [o.get("step") for o in outs])
        refused = False
        for index, ((command, want, calls), out) in enumerate(zip(steps, outs)):
            base = command.partition(":")[0]
            label = f"OWNER_step{index}_{base}"
            if base == "locks":
                self.check(case, "REAL_MYSQL_lock_holds_root_row_x_lock", (out.get("count") or "0") != "0", out)
                continue
            got = out.get("value") if base in ("lock", "mutation", "lock_zero_permit") else out.get("ok")
            self.check(case, f"{label}_{'returns_' + want if isinstance(want, str) else want}", got == want, out)
            if calls is not None:
                self.check(case, f"{label}_authority_calls_{calls}", out.get("authority_calls") == calls, out)
            failed = got in (None, False) and base != "begin_rr"
            if base in ("commit", "commit_protected"):
                # Any commit attempt ends the lease, acknowledged or not.
                self.check(case, f"{label}_owner_closed", out.get("current") is False and out.get("borrow") is False,
                           out)
            elif failed or refused:
                self.check(case, f"{label}_owner_closed", out.get("current") is False and out.get("borrow") is False,
                           out)
            else:
                self.check(case, f"{label}_owner_open", out.get("current") is True, out)
            refused = refused or failed
        end = rec.get("end") or {}
        self.check(case, "OWNER_closed_at_end", end.get("current") is False and end.get("borrow") is False, end)

        history = rec["history"]
        top = [e for e in history if e["nesting"] in ("", "TRANSACTION")]
        commits = [e for e in top if e["name"] == "statement/sql/commit"]
        self.check(case, f"REAL_MYSQL_owner_commit_statements_{expect['commits']}",
                   len(commits) == expect["commits"], [e["name"] for e in top])
        calls = [e for e in top if e["name"] == "statement/com/Execute" and
                 any(c["parent"] == e["id"] and c["name"].startswith("statement/sp/") for c in history)]
        self.check(case, f"REAL_MYSQL_call_executions_{expect['calls']}", len(calls) == expect["calls"], len(calls))
        if expect.get("errno"):
            errs = sorted({e["errno"] for e in history if e["errno"]})
            self.check(case, f"REAL_MYSQL_server_error_{expect['errno']}", expect["errno"] in errs, errs)
        self.check(case, f"REAL_MYSQL_effect_{'_'.join(sorted(expect['effect'])) or 'none'}",
                   set(rec["effect"]) == expect["effect"], rec["effect"])
        left = rec["server_statements_after_disconnect"]
        self.check(case, "REAL_MYSQL_no_prepared_statement_left", left in (0, None), left)

        # Nothing after the first refusal may reach the server as a COMMIT.
        if commits and expect["commits"] == 0:
            self.check(case, "REAL_MYSQL_no_commit_after_refusal", False, [e["id"] for e in commits])

        pinned = (rec.get("before_capture") or {}).get("event_id")
        txs = rec["transactions"]
        if pinned and pinned != "0":
            final = {t["event_id"]: t["state"] for t in txs}
            later = [t for t in txs if int(t["event_id"]) > int(pinned)]
            if expect.get("boundary"):
                self.check(case, "REAL_MYSQL_pinned_committed_inside_call_and_new_transaction",
                           final.get(pinned) == "COMMITTED" and bool(later), rec["transaction_chain"])
            elif expect["commits"]:
                self.check(case, "REAL_MYSQL_pinned_transaction_committed_by_guarded_commit",
                           final.get(pinned) == "COMMITTED" and not later, rec["transaction_chain"])
            else:
                self.check(case, "REAL_MYSQL_pinned_transaction_rolled_back",
                           final.get(pinned) == "ROLLED BACK" and not later, rec["transaction_chain"])

    def main(self):
        user, version = dm.preflight(self.args.approval, self.args.allow_root_daemon)
        self.root.mkdir(parents=True)
        self.build()
        self.server = dm.Server(self.root, user, [
            "--performance-schema-consumer-events-statements-history-long=ON",
            "--performance-schema-events-statements-history-long-size=100000",
            "--performance-schema-consumer-events-transactions-history-long=ON",
            "--performance-schema-events-transactions-history-long-size=100000",
            "--innodb-lock-wait-timeout=2", "--innodb-rollback-on-timeout=OFF"])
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
        self.report_nex(version)

    def report_nex(self, version):
        failed = [c for c in self.checks if not c["ok"]]
        summary = {"checks": len(self.checks), "failed": len(failed), "runs": len(self.records), "by_class": {}}
        for c in self.checks:
            key = c["check"].split("_")[0]
            summary["by_class"][key] = summary["by_class"].get(key, 0) + 1
        sources = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                   for p in [HERE / "run_nex_check.py", HERE / "nex_client.cpp", HERE / "run_nco_check.py",
                             HERE / "run_call_conformance.py", HERE / "disposable_mysql.py"]}
        report = {"release_acceptance": False, "approval": self.args.approval, "mysqld": version, "pin": PIN,
                  "pinned_blobs": self.pinned, "fixture": self.defaults, "client_source_sha256": self.client_sha,
                  "source_sha256": sources, "checks": self.checks, "runs": self.records, "summary": summary}
        path = self.root / "nex_check_report.json"
        path.write_text(json.dumps(report, indent=1, default=str) + "\n")
        table = self.root / "nex_check_table.md"
        table.write_text(results_table(self.records))
        print(json.dumps(summary, indent=1))
        print(f"report: {path} sha256 {hashlib.sha256(path.read_bytes()).hexdigest()}")
        print(f"table: {table} sha256 {hashlib.sha256(table.read_bytes()).hexdigest()}")
        sys.exit(1 if failed else 0)


def results_table(records):
    lines = ["# Fixed marker executor on MySQL 8.0.46 (inert fixture routines)", "",
             "Steps are the owner's own returns (value or ok, then authority callback calls). Transactions is the "
             "owner thread's Performance Schema transaction history. COMMITs and CALLs are top-level events on the "
             "owner's thread. Effect is the inert log rows committed for the case's permit.", "",
             "| Build | Scenario | Steps | Transactions | COMMITs | CALLs | Effect |", "|---|---|---|---|---|---|---|"]
    for r in records:
        parts = []
        for out in r["steps"]:
            step = out.get("step")
            if step == "locks":
                parts.append(f"locks={out.get('count')}")
                continue
            value = out.get("value", out.get("ok"))
            calls = f"/{out['authority_calls']}" if "authority_calls" in out else ""
            parts.append(f"{step}={value if value is not None else 'refused'}{calls}")
        top = [e for e in r["history"] if e["nesting"] in ("", "TRANSACTION")]
        commits = len([e for e in top if e["name"] == "statement/sql/commit"])
        calls = len([e for e in top if e["name"] == "statement/com/Execute" and
                     any(c["parent"] == e["id"] and c["name"].startswith("statement/sp/") for c in r["history"])])
        lines.append(f"| {r['build']} | {r['scenario']} | {' '.join(parts)} | {' '.join(r['transaction_chain'])} | "
                     f"{commits} | {calls} | {','.join(r['effect']) or 'none'} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True, help="new directory for the disposable server and evidence")
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True, help="a git checkout that contains the pinned commit")
    parser.add_argument("--builds", default="plain,asan_ubsan")
    parser.add_argument("--only", help="comma-separated scenarios (development)")
    parser.add_argument("--mutant", action="append", help="mutant runs only: <header name>=<scratch copy>")
    args = parser.parse_args()
    if pathlib.Path(args.root).exists():
        dm.die(f"{args.root} already exists")
    Run(args).main()


if __name__ == "__main__":
    main()
