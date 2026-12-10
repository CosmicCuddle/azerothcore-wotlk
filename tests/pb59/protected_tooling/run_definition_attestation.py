#!/usr/bin/env python3
"""TEST-ONLY: disposable MySQL acceptance of the PB59 stored-program definition attestation (tooling task D).

A fresh mysqld 8.0.46 gets a small protected schema with two procedures, one function, three triggers (two ordered on
the same event) and one event, created from the source text below with fixed session settings. The root authority
takes the manifest and its sha256 pin once. Each case then changes the server (or the manifest, the oracle, or the
claimed digest), attests, checks the verdict and the exact reasons, restores the source state and attests again, which
must accept with the same observed digest as the manifest.

Evidence classes in check names:
- REAL_MYSQL: read from the disposable server by the oracle, or a server-side change the case made;
- HARNESS: the case changes the tool's inputs (manifest bytes, claimed digest, visibility check) rather than the
  server.

The report sets release_acceptance false. MySQL 8.4 is not run here.
"""
import argparse
import hashlib
import json
import os
import secrets
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
if "--attest-dir" in sys.argv:  # mutant runs only: a directory holding an edited definition_attestation.py
    sys.path.insert(0, sys.argv[sys.argv.index("--attest-dir") + 1])
import definition_attestation as da  # noqa: E402
import privilege_walker as pw  # noqa: E402
from disposable_mysql import Server, die, preflight  # noqa: E402

DB = "pb59_def"
SQL_MODE = ("ONLY_FULL_GROUP_BY,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE,NO_ZERO_DATE,ERROR_FOR_DIVISION_BY_ZERO,"
            "NO_ENGINE_SUBSTITUTION")
SESSION = f"SET NAMES utf8mb4 COLLATE utf8mb4_0900_ai_ci; SET SESSION sql_mode = '{SQL_MODE}'; " \
          "SET SESSION time_zone = '+00:00';"
OWNER = "`pb59_def_owner`@`localhost`"
ROOT = "`root`@`localhost`"
SOURCE = {
    "p_mark": ("PROCEDURE", f"CREATE DEFINER={OWNER} PROCEDURE {DB}.p_mark(IN t VARCHAR(64)) SQL SECURITY DEFINER "
                            f"MODIFIES SQL DATA BEGIN INSERT INTO {DB}.t_audit (note) VALUES (t); "
                            "SELECT CAST(1 AS SIGNED) AS v; END"),
    "p_read": ("PROCEDURE", f"CREATE DEFINER={ROOT} PROCEDURE {DB}.p_read() SQL SECURITY INVOKER READS SQL DATA "
                            f"SELECT COUNT(*) FROM {DB}.t_item"),
    "f_double": ("FUNCTION", f"CREATE DEFINER={ROOT} FUNCTION {DB}.f_double(x INT) RETURNS INT DETERMINISTIC NO SQL "
                             "RETURN x * 2"),
    "tr_item_bi": ("TRIGGER", f"CREATE DEFINER={ROOT} TRIGGER {DB}.tr_item_bi BEFORE INSERT ON {DB}.t_item "
                              "FOR EACH ROW SET NEW.v = IFNULL(NEW.v, 0)"),
    "tr_item_bi2": ("TRIGGER", f"CREATE DEFINER={ROOT} TRIGGER {DB}.tr_item_bi2 BEFORE INSERT ON {DB}.t_item "
                               "FOR EACH ROW FOLLOWS tr_item_bi SET NEW.v = NEW.v + 0"),
    "tr_item_au": ("TRIGGER", f"CREATE DEFINER={ROOT} TRIGGER {DB}.tr_item_au AFTER UPDATE ON {DB}.t_item "
                              f"FOR EACH ROW INSERT INTO {DB}.t_audit (note) VALUES ('update')"),
    "ev_purge": ("EVENT", f"CREATE DEFINER={ROOT} EVENT {DB}.ev_purge ON SCHEDULE EVERY 1 DAY "
                          "STARTS '2030-01-01 00:00:00' ON COMPLETION PRESERVE DISABLE "
                          f"DO DELETE FROM {DB}.t_audit WHERE id < 0"),
}
ORDER = ["p_mark", "p_read", "f_double", "tr_item_bi", "tr_item_bi2", "tr_item_au", "ev_purge"]


def drop(name):
    kind = SOURCE[name][0]
    return f"DROP {kind} IF EXISTS {DB}.{name};"


class AccountOracle(pw.Oracle):
    """Read-only oracle that logs in as a named account (password through the environment only)."""

    def __init__(self, server, user, password):
        super().__init__(server)
        self.user, self.password = user, password

    def rows(self, statement):
        head = statement.lstrip().split(None, 1)[0].upper()
        if head not in ("SELECT", "SHOW"):
            raise ValueError(f"oracle is read-only: {statement[:60]}")
        env = dict(os.environ, MYSQL_PWD=self.password)
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.server.sock}", f"--user={self.user}",
                            "--batch", "--skip-column-names", "--raw", "-e", statement],
                           capture_output=True, text=True, env=env)
        if r.returncode:
            raise RuntimeError(f"oracle statement failed: {statement[:160]}: {r.stderr.strip()[:200]}")
        out = r.stdout.rstrip("\n")
        return [line.split("\t") for line in out.split("\n")] if out else []


class Run:
    def __init__(self, server):
        self.server, self.checks, self.cases = server, [], []

    def check(self, case, name, ok, detail=""):
        self.checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:600]})
        if not ok:
            print(f"    FAIL {case} {name}: {str(detail)[:300]}")
        return bool(ok)

    def root(self, statement):
        return self.server.must(statement)

    def create(self, name, session=SESSION, edit=None):
        text = SOURCE[name][1]
        if edit:
            old, new = edit
            if text.count(old) != 1:
                die(f"edit {old!r} not found once in {name}")
            text = text.replace(old, new)
        self.root(f"{session}\nDELIMITER //\n{drop(name)}//\n{text}//")

    def restore_all(self):
        self.root(" ".join(drop(n) for n in reversed(ORDER)))
        for name in ORDER:
            self.create(name)

    def setup(self):
        self.root(f"CREATE DATABASE {DB} CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci")
        self.root(f"CREATE TABLE {DB}.t_item (id INT PRIMARY KEY, v INT NULL)")
        self.root(f"CREATE TABLE {DB}.t_audit (id INT AUTO_INCREMENT PRIMARY KEY, note VARCHAR(64))")
        self.root(f"CREATE USER pb59_def_owner@localhost IDENTIFIED BY {pw.sqlstr(secrets.token_hex(16))} "
                  "ACCOUNT LOCK")
        self.root(f"GRANT INSERT ON {DB}.t_audit TO pb59_def_owner@localhost")
        self.auditor_password = secrets.token_hex(16)
        self.root(f"CREATE USER pb59_def_auditor@localhost IDENTIFIED BY {pw.sqlstr(self.auditor_password)}")
        self.root(f"GRANT SELECT, EXECUTE ON {DB}.* TO pb59_def_auditor@localhost")
        self.root("SET GLOBAL event_scheduler = ON")
        for name in ORDER:
            self.create(name)
        self.oracle = pw.Oracle(self.server)
        manifest = da.snapshot(self.oracle, [DB], "root@localhost")
        self.manifest_bytes = da.canonical(manifest)
        self.pin = hashlib.sha256(self.manifest_bytes).hexdigest()
        self.manifest = manifest
        # The manifest reflects the source text, not a laundered server state.
        case = "authority_manifest"
        objs = manifest["objects"]
        self.check(case, "REAL_MYSQL_manifest_object_set", sorted(objs) == sorted(
            [f"routine:{DB}.PROCEDURE.p_mark", f"routine:{DB}.PROCEDURE.p_read", f"routine:{DB}.FUNCTION.f_double",
             f"trigger:{DB}.tr_item_bi", f"trigger:{DB}.tr_item_bi2", f"trigger:{DB}.tr_item_au",
             f"event:{DB}.ev_purge"]), sorted(objs))
        for name in ORDER:
            kind = SOURCE[name][0]
            key = (f"routine:{DB}.{kind}.{name}" if kind in ("PROCEDURE", "FUNCTION") else
                   f"trigger:{DB}.{name}" if kind == "TRIGGER" else f"event:{DB}.{name}")
            field = {"TRIGGER": "ACTION_STATEMENT", "EVENT": "EVENT_DEFINITION"}.get(kind, "ROUTINE_DEFINITION")
            body = bytes.fromhex(objs[key][field]).decode()
            self.check(case, f"REAL_MYSQL_{name}_stored_body_is_source_text", body in SOURCE[name][1], body)
        order = (objs[f"trigger:{DB}.tr_item_bi"]["ACTION_ORDER"], objs[f"trigger:{DB}.tr_item_bi2"]["ACTION_ORDER"])
        self.check(case, "REAL_MYSQL_trigger_order", order == ("1", "2"), order)
        self.check(case, "REAL_MYSQL_p_mark_definer_and_security",
                   (objs[f"routine:{DB}.PROCEDURE.p_mark"]["DEFINER"],
                    objs[f"routine:{DB}.PROCEDURE.p_mark"]["SECURITY_TYPE"]) == ("pb59_def_owner@localhost", "DEFINER"),
                   objs[f"routine:{DB}.PROCEDURE.p_mark"]["DEFINER"])
        again = da.canonical(da.snapshot(self.oracle, [DB], "root@localhost"))
        self.check(case, "REAL_MYSQL_snapshot_deterministic", again == self.manifest_bytes)

    def attest(self, oracle=None, manifest_bytes=None, pin=None, **kw):
        return da.attest(oracle or self.oracle, manifest_bytes or self.manifest_bytes, pin or self.pin, **kw)

    def case(self, name, change, expect_accept, reasons, restore, evidence="REAL_MYSQL", **attest_kw):
        """change/restore are callables; reasons are substrings that must each appear in some reason."""
        before = self.attest()
        self.check(name, "REAL_MYSQL_accepts_before_change", before["accept"], before["reasons"])
        change()
        report = self.attest(**attest_kw)
        self.cases.append({"case": name, "report": report})
        verdict = "ACCEPT" if expect_accept else "REFUSE"
        self.check(name, f"{evidence}_{verdict}", report["accept"] == expect_accept, report["reasons"])
        for i, want in enumerate(reasons):
            self.check(name, f"{evidence}_reason_{i}", any(want in r for r in report["reasons"]),
                       f"want {want!r} in {report['reasons']}")
        restore()
        after = self.attest()
        self.check(name, "REAL_MYSQL_accepts_after_restore", after["accept"], after["reasons"])
        self.check(name, "REAL_MYSQL_restored_digest_equals_manifest",
                   after.get("observed_digest") == after.get("manifest_objects_digest"), after.get("observed_digest"))

    def cases_all(self):
        r = self.root
        key_mark, key_read = f"routine:{DB}.PROCEDURE.p_mark", f"routine:{DB}.PROCEDURE.p_read"
        key_f = f"routine:{DB}.FUNCTION.f_double"
        nothing = lambda: None  # noqa: E731
        self.case("baseline_accept", nothing, True, [], nothing)
        self.case("recreate_all_identical", self.restore_all, True, [], nothing)
        # unknown objects
        self.case("unknown_procedure",
                  lambda: r(f"CREATE DEFINER={ROOT} PROCEDURE {DB}.p_extra() SELECT 1"),
                  False, [f"unknown routine:{DB}.PROCEDURE.p_extra"], lambda: r(f"DROP PROCEDURE {DB}.p_extra"))
        self.case("unknown_function",
                  lambda: r(f"CREATE DEFINER={ROOT} FUNCTION {DB}.f_extra() RETURNS INT DETERMINISTIC RETURN 1"),
                  False, [f"unknown routine:{DB}.FUNCTION.f_extra"], lambda: r(f"DROP FUNCTION {DB}.f_extra"))
        self.case("unknown_trigger",
                  lambda: r(f"CREATE DEFINER={ROOT} TRIGGER {DB}.tr_item_bd BEFORE DELETE ON {DB}.t_item "
                            "FOR EACH ROW SET @pb59 = 1"),
                  False, [f"unknown trigger:{DB}.tr_item_bd"], lambda: r(f"DROP TRIGGER {DB}.tr_item_bd"))
        self.case("unknown_event",
                  lambda: r(f"CREATE DEFINER={ROOT} EVENT {DB}.ev_extra ON SCHEDULE EVERY 1 DAY "
                            "STARTS '2030-01-01 00:00:00' DISABLE DO SELECT 1"),
                  False, [f"unknown event:{DB}.ev_extra"], lambda: r(f"DROP EVENT {DB}.ev_extra"))
        # missing objects
        self.case("missing_procedure", lambda: r(f"DROP PROCEDURE {DB}.p_read"), False, [f"missing {key_read}"],
                  lambda: self.create("p_read"))
        self.case("missing_trigger", lambda: r(f"DROP TRIGGER {DB}.tr_item_au"), False,
                  [f"missing trigger:{DB}.tr_item_au"], lambda: self.create("tr_item_au"))
        self.case("missing_event", lambda: r(f"DROP EVENT {DB}.ev_purge"), False, [f"missing event:{DB}.ev_purge"],
                  lambda: self.create("ev_purge"))
        # changed routine fields
        self.case("changed_body_comment", lambda: self.create("p_mark", edit=("BEGIN ", "BEGIN /* x */ ")), False,
                  [f"changed {key_mark} ROUTINE_DEFINITION"], lambda: self.create("p_mark"))
        self.case("changed_definer", lambda: self.create("p_mark", edit=(f"DEFINER={OWNER}", f"DEFINER={ROOT}")),
                  False, [f"changed {key_mark} DEFINER"], lambda: self.create("p_mark"))
        self.case("changed_security", lambda: r(f"ALTER PROCEDURE {DB}.p_read SQL SECURITY DEFINER"), False,
                  [f"changed {key_read} SECURITY_TYPE"], lambda: self.create("p_read"))
        self.case("changed_data_access", lambda: r(f"ALTER PROCEDURE {DB}.p_read MODIFIES SQL DATA"), False,
                  [f"changed {key_read} SQL_DATA_ACCESS"], lambda: self.create("p_read"))
        self.case("changed_comment", lambda: r(f"ALTER PROCEDURE {DB}.p_read COMMENT 'pb59'"), False,
                  [f"changed {key_read} ROUTINE_COMMENT"], lambda: self.create("p_read"))
        self.case("changed_sql_mode",
                  lambda: self.create("p_mark", session=SESSION.replace(SQL_MODE, "NO_ENGINE_SUBSTITUTION")), False,
                  [f"changed {key_mark} SQL_MODE"], lambda: self.create("p_mark"))
        self.case("changed_character_set_client",
                  lambda: self.create("p_mark", session=SESSION.replace(
                      "SET NAMES utf8mb4 COLLATE utf8mb4_0900_ai_ci", "SET NAMES latin1")), False,
                  [f"changed {key_mark} CHARACTER_SET_CLIENT", f"changed {key_mark} COLLATION_CONNECTION"],
                  lambda: self.create("p_mark"))
        self.case("changed_collation_connection",
                  lambda: self.create("p_mark", session=SESSION.replace("utf8mb4_0900_ai_ci", "utf8mb4_bin")), False,
                  [f"changed {key_mark} COLLATION_CONNECTION"], lambda: self.create("p_mark"))
        self.case("changed_database_collation",
                  lambda: (r(f"ALTER DATABASE {DB} COLLATE utf8mb4_bin"), self.create("p_mark")), False,
                  [f"changed {key_mark} DATABASE_COLLATION"],
                  lambda: (r(f"ALTER DATABASE {DB} COLLATE utf8mb4_0900_ai_ci"), self.create("p_mark")))
        self.case("changed_parameter_type", lambda: self.create("p_mark", edit=("VARCHAR(64)", "VARCHAR(65)")),
                  False, [f"changed {key_mark} PARAMETERS"], lambda: self.create("p_mark"))
        self.case("changed_parameter_mode", lambda: self.create("p_mark", edit=("IN t", "INOUT t")), False,
                  [f"changed {key_mark} PARAMETERS"], lambda: self.create("p_mark"))
        self.case("changed_function_determinism",
                  lambda: self.create("f_double", edit=(" DETERMINISTIC", " NOT DETERMINISTIC")), False,
                  [f"changed {key_f} IS_DETERMINISTIC"], lambda: self.create("f_double"))
        self.case("changed_return_type", lambda: self.create("f_double", edit=("RETURNS INT", "RETURNS BIGINT")),
                  False, [f"changed {key_f} DTD_IDENTIFIER", f"changed {key_f} PARAMETERS"],
                  lambda: self.create("f_double"))
        # changed trigger fields
        self.case("changed_trigger_body",
                  lambda: self.create("tr_item_au", edit=("VALUES ('update')", "VALUES ('updated')")), False,
                  [f"changed trigger:{DB}.tr_item_au ACTION_STATEMENT"], lambda: self.create("tr_item_au"))
        self.case("changed_trigger_timing", lambda: self.create("tr_item_au", edit=("AFTER UPDATE", "BEFORE UPDATE")),
                  False, [f"changed trigger:{DB}.tr_item_au ACTION_TIMING"], lambda: self.create("tr_item_au"))
        self.case("changed_trigger_order",
                  lambda: self.create("tr_item_bi2", edit=("FOLLOWS tr_item_bi", "PRECEDES tr_item_bi")), False,
                  [f"changed trigger:{DB}.tr_item_bi ACTION_ORDER", f"changed trigger:{DB}.tr_item_bi2 ACTION_ORDER"],
                  lambda: self.create("tr_item_bi2"))
        self.case("changed_trigger_definer", lambda: self.create("tr_item_au", edit=(f"DEFINER={ROOT}",
                                                                                     f"DEFINER={OWNER}")),
                  False, [f"changed trigger:{DB}.tr_item_au DEFINER"], lambda: self.create("tr_item_au"))
        # changed event fields
        self.case("changed_event_schedule", lambda: r(f"ALTER EVENT {DB}.ev_purge ON SCHEDULE EVERY 2 DAY "
                                                      "STARTS '2030-01-01 00:00:00'"), False,
                  [f"changed event:{DB}.ev_purge INTERVAL_VALUE"], lambda: self.create("ev_purge"))
        self.case("changed_event_status", lambda: r(f"ALTER EVENT {DB}.ev_purge ENABLE"), False,
                  [f"changed event:{DB}.ev_purge STATUS"], lambda: self.create("ev_purge"))
        self.case("changed_event_body", lambda: r(f"ALTER EVENT {DB}.ev_purge DO DELETE FROM {DB}.t_audit"),
                  False, [f"changed event:{DB}.ev_purge EVENT_DEFINITION"], lambda: self.create("ev_purge"))
        self.case("event_scheduler_off", lambda: r("SET GLOBAL event_scheduler = OFF"), False,
                  ["event_scheduler is OFF"], lambda: r("SET GLOBAL event_scheduler = ON"))
        # definer account gone while every definition is unchanged
        self.case("definer_account_missing", lambda: r("DROP USER pb59_def_owner@localhost"), False,
                  ["definer account missing for routine:pb59_def.PROCEDURE.p_mark"],
                  lambda: (r(f"CREATE USER pb59_def_owner@localhost IDENTIFIED BY "
                             f"{pw.sqlstr(secrets.token_hex(16))} ACCOUNT LOCK"),
                           r(f"GRANT INSERT ON {DB}.t_audit TO pb59_def_owner@localhost")))
        # oracle visibility
        auditor = AccountOracle(self.server, "pb59_def_auditor", self.auditor_password)
        self.case("inaccessible_oracle_not_authority", nothing, False,
                  ["oracle is pb59_def_auditor@localhost, not the manifest authority root@localhost",
                   "oracle cannot see every definition"], nothing, oracle=auditor)
        auditor_manifest = dict(self.manifest, authority="pb59_def_auditor@localhost")
        auditor_bytes = da.canonical(auditor_manifest)
        auditor_pin = hashlib.sha256(auditor_bytes).hexdigest()
        self.case("inaccessible_authority_without_visibility", nothing, False,
                  ["oracle cannot see every definition"], nothing, oracle=auditor, manifest_bytes=auditor_bytes,
                  pin=auditor_pin)
        self.case("inaccessible_definitions_with_visibility_check_off", nothing, False,
                  [f"unreadable {key_mark} ROUTINE_DEFINITION", f"missing trigger:{DB}.tr_item_au",
                   f"missing event:{DB}.ev_purge"], nothing, evidence="HARNESS", oracle=auditor,
                  manifest_bytes=auditor_bytes, pin=auditor_pin, check_visibility=False)
        # manifest authority and claimed digests
        tampered = json.loads(self.manifest_bytes)
        tampered["objects"][key_mark]["DEFINER"] = "root@localhost"
        tampered_bytes = da.canonical(tampered)
        self.case("tampered_manifest_matching_changed_server",
                  lambda: self.create("p_mark", edit=(f"DEFINER={OWNER}", f"DEFINER={ROOT}")), False,
                  ["does not match the authority pin"], lambda: self.create("p_mark"), evidence="HARNESS",
                  manifest_bytes=tampered_bytes)
        self.case("worker_claimed_digest_ignored", lambda: self.create("p_mark", edit=("BEGIN ", "BEGIN /* y */ ")),
                  False, [f"changed {key_mark} ROUTINE_DEFINITION"], lambda: self.create("p_mark"),
                  evidence="HARNESS", claimed={"objects_digest": da.digest(self.manifest["objects"]),
                                               "manifest_digest": self.pin})
        last = self.cases[-1]["report"]
        self.check("worker_claimed_digest_ignored", "HARNESS_claim_recorded_not_used",
                   last["claimed_ignored"] is not None and last["observed_digest"] != last["manifest_objects_digest"],
                   last.get("observed_digest"))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--attest-dir", help="mutant runs only")
    args = parser.parse_args()
    root = Path(args.root)
    if root.exists():
        die(f"{root} already exists")
    user, version = preflight(args.approval, args.allow_root_daemon)
    root.mkdir(parents=True)
    server = Server(root, user)
    server.start()
    run = Run(server)
    try:
        run.setup()
        run.cases_all()
    except Exception as exc:  # a crash is a failed check, never a pass
        run.check("suite", "HARNESS_suite_completed", False, repr(exc))
    finally:
        server.stop()
    failed = [c for c in run.checks if not c["ok"]]
    summary = {"checks": len(run.checks), "failed": len(failed), "cases": len(run.cases),
               "verdicts": {c["case"]: "ACCEPT" if c["report"]["accept"] else "REFUSE" for c in run.cases},
               "manifest_pin": getattr(run, "pin", None)}
    sources = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(HERE.glob("*.py"))}
    attest_file = Path(da.__file__)
    report = {"release_acceptance": False, "approval": args.approval, "mysqld": version, "source_sha256": sources,
              "attestation_module": str(attest_file),
              "attestation_sha256": hashlib.sha256(attest_file.read_bytes()).hexdigest(),
              "manifest": json.loads(run.manifest_bytes) if hasattr(run, "manifest_bytes") else None,
              "checks": run.checks, "cases": run.cases, "summary": summary}
    path = root / "definition_attestation_report.json"
    path.write_text(json.dumps(report, indent=1) + "\n")
    print(json.dumps(summary, indent=1))
    print(f"report: {path} sha256 {hashlib.sha256(path.read_bytes()).hexdigest()}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
