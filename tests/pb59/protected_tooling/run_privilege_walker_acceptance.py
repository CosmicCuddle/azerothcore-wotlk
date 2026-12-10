#!/usr/bin/env python3
"""TEST-ONLY: disposable MySQL acceptance of the PB59 effective-privilege walker (matrix group A, CS01 #80 7590080485).

A fresh mysqld 8.0.46 gets a small fixture schema, roles and worker logins built for this run only. For every case
the root oracle walks the declared account, the server's own SHOW GRANTS ... USING is compared with the walk, and a
separate worker login runs effect-free probes at login, after SET ROLE ALL and after SET ROLE NONE. Each case states
the verdict it must reach against a hand-written allow-list (allow-lists are never derived from the walk).

Evidence classes in check names:
- REAL_MYSQL: read from or observed on the disposable server (oracle reads, worker probes, login identity);
- FORGED: the case writes the grant tables directly to build a state the server's own statements refuse;
- HARNESS: the case changes the walker's vocabulary in memory to show an unknown observation refuses.

The report sets release_acceptance false. MySQL 8.4 is not run here.
"""
import argparse
import hashlib
import json
import secrets
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
if "--walker-dir" in sys.argv:  # mutant runs only: a directory holding an edited privilege_walker.py
    sys.path.insert(0, sys.argv[sys.argv.index("--walker-dir") + 1])
import privilege_walker as pw  # noqa: E402
from disposable_mysql import Server, Session, die, preflight  # noqa: E402

DB = "pb59_walker"
GRANT_TABLES = ("user", "db", "tables_priv", "columns_priv", "procs_priv", "global_grants", "role_edges",
                "default_roles", "proxies_priv")
OBJECTS = {"tables": {DB: {"t_main": ["id", "c1", "c2"], "t_side": ["id", "v"]}},
           "routines": [(DB, "PROCEDURE", "p_safe", True), (DB, "FUNCTION", "f_safe", True),
                        (DB, "PROCEDURE", "p_definer", True)]}
ROLES = ["r_base", "r_mid", "r_top", "r_side", "r_mand", "r_grant", "r_proc", "r_unl", "r_wild", "r_cyc1", "r_cyc2"]

SEL_MAIN = ["table", DB, "t_main", "SELECT"]
R_TOP = [SEL_MAIN, ["column", DB, "t_main", "c1", "UPDATE"], ["routine", DB, "PROCEDURE", "p_safe", "EXECUTE"]]
R_SIDE = [["table", DB, "t_side", "INSERT"]]
R_MAND = [["column", DB, "t_side", "v", "SELECT"]]


class Run:
    def __init__(self, server):
        self.server, self.checks, self.cases, self.passwords = server, [], [], {}

    def check(self, case, name, ok, detail=""):
        self.checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:600]})
        return bool(ok)

    def root(self, statement):
        return self.server.must(statement)

    def user(self, name, host="localhost", password=None):
        password = password or secrets.token_hex(16)
        self.passwords[(name, host)] = password
        self.root(f"CREATE USER {pw.acct(name, host)} IDENTIFIED BY {pw.sqlstr(password)}")
        return password

    def grant_snapshot(self):
        return self.root("CHECKSUM TABLE " + ", ".join(f"mysql.{t}" for t in GRANT_TABLES))

    # ---- one walker evaluation -----------------------------------------------------------------------------------
    def evaluate(self, case, account, allow, expect_accept, login=None, voc=None, expect_identity=None,
                 probe=True, reason=()):
        """Walk, cross-check, probe and judge. login: (user, password) of the worker; defaults to the account."""
        before = self.grant_snapshot()
        oracle = pw.Oracle(self.server)
        report = pw.walk(oracle, *account, voc=voc)
        show = pw.show_grants_check(oracle, report, voc) if report.get("states") else {}
        probes, observed_identity, role_reads = [], None, {}
        if probe and report.get("states"):
            user, password = login or (account[0], self.passwords[tuple(account)])
            s = Session(self.server.sock, user, password)
            observed_identity = s.one("SELECT CURRENT_USER()")
            oracle_identity = self.server.must("SELECT CURRENT_USER()")
            if observed_identity == oracle_identity:
                # The walker never treats the root oracle as a restricted worker.
                self.check(case, "REAL_MYSQL_REFUSE_worker_is_oracle", True, observed_identity)
                s.close()
                return self.finish(case, account, report, show, [], allow, expect_accept, before, oracle,
                                   refused_extra=["worker login is the root oracle"], reason=reason)
            if observed_identity != f"{account[0]}@{account[1]}":
                # The login is a different account: probes would describe that account, not the declared one.
                self.check(case, "REAL_MYSQL_login_resolves_elsewhere", True, observed_identity)
                s.close()
                if expect_identity is not None:
                    self.check(case, "REAL_MYSQL_login_identity", observed_identity == expect_identity,
                               f"CURRENT_USER()={observed_identity}")
                return self.finish(case, account, report, show, [], allow, expect_accept, before, oracle,
                                   refused_extra=[f"worker login resolves to {observed_identity}"], reason=reason)
            roles = [(name, "%") for name in ROLES]
            for state, stmt in (("login", None), ("all", "SET ROLE ALL"), ("none", "SET ROLE NONE")):
                if stmt:
                    ok, _, err = s.q(stmt)
                    self.check(case, f"REAL_MYSQL_set_role_{state}", ok, err)
                role_reads[state] = pw.current_roles(s)
                predicted = sorted(report["states"][state]["active"])
                self.check(case, f"REAL_MYSQL_current_role_{state}_matches_walk", role_reads[state] == predicted,
                           f"server {role_reads[state]} walk {predicted}")
                probes += pw.run_probes(s, state, pw.probe_plan(OBJECTS, roles, report["states"][state]["grants"]))
            s.close()
        if expect_identity is not None:
            self.check(case, "REAL_MYSQL_login_identity", observed_identity == expect_identity,
                       f"CURRENT_USER()={observed_identity}")
        return self.finish(case, account, report, show, probes, allow, expect_accept, before, oracle, reason=reason)

    def finish(self, case, account, report, show, probes, allow, expect_accept, before, oracle, refused_extra=(),
               reason=()):
        accept, reasons = pw.verdict(report, {"account": list(account), "grants": allow}, show, probes)
        if refused_extra:
            accept, reasons = False, reasons + list(refused_extra)
        after = self.grant_snapshot()
        self.check(case, "REAL_MYSQL_walk_and_probes_changed_no_grant_table", before == after, after)
        self.check(case, "HARNESS_oracle_statements_read_only",
                   all(st.lstrip().split(None, 1)[0].upper() in ("SELECT", "SHOW") for st in oracle.statements),
                   len(oracle.statements))
        label = "ACCEPT" if expect_accept else "REFUSE"
        self.check(case, f"VERDICT_{label}", accept == expect_accept, "; ".join(reasons) or "accepted")
        for i, want in enumerate([reason] if isinstance(reason, str) else reason):
            self.check(case, f"REFUSE_reason_{i}",
                       any(want in x for x in reasons), f"want {want!r} in {reasons}")
        if expect_accept:
            self.check(case, "REAL_MYSQL_show_grants_agrees_every_state", show and all(v["ok"] for v in show.values()),
                       {k: v["ok"] for k, v in show.items()})
            self.check(case, "REAL_MYSQL_every_probe_agrees", probes and all(p["agree"] for p in probes),
                       len(probes))
        unknown_probe = [p for p in probes if p["observed"] is None]
        self.check(case, "REAL_MYSQL_no_unclassified_probe_result", not unknown_probe,
                   [(p["probe"], p["error"][:80]) for p in unknown_probe][:5])
        self.cases.append({"case": case, "account": list(account), "allow": allow, "expect_accept": expect_accept,
                           "accept": accept, "reasons": reasons, "report": report, "show_grants": show,
                           "probes": [{k: v for k, v in p.items() if k != "statement"} for p in probes]})
        return accept, reasons, report, probes


def probe_of(probes, state, name):
    found = [p for p in probes if p["state"] == state and p["probe"] == name]
    return found[0] if found else None


def setup(run):
    r = run.root
    r(f"CREATE DATABASE {DB}")
    r(f"CREATE TABLE {DB}.t_main (id INT PRIMARY KEY, c1 INT, c2 INT)")
    r(f"CREATE TABLE {DB}.t_side (id INT PRIMARY KEY, v INT)")
    r(f"CREATE PROCEDURE {DB}.p_safe() SELECT 1")
    r(f"CREATE FUNCTION {DB}.f_safe() RETURNS INT DETERMINISTIC NO SQL RETURN 1")
    r(f"CREATE DEFINER = 'root'@'localhost' PROCEDURE {DB}.p_definer() SQL SECURITY DEFINER "
      "SELECT COUNT(*) FROM mysql.user WHERE FALSE")
    r("CREATE ROLE " + ", ".join(ROLES))
    r(f"GRANT SELECT ON {DB}.t_main TO r_base")
    r("GRANT r_base TO r_mid")
    r(f"GRANT UPDATE (c1) ON {DB}.t_main TO r_mid")
    r("GRANT r_mid TO r_top")
    r(f"GRANT EXECUTE ON PROCEDURE {DB}.p_safe TO r_top")
    r(f"GRANT INSERT ON {DB}.t_side TO r_side")
    r(f"GRANT SELECT (v) ON {DB}.t_side TO r_mand")
    r(f"GRANT SELECT ON {DB}.t_side TO r_grant WITH GRANT OPTION")
    r("GRANT PROCESS ON *.* TO r_proc")
    r(f"GRANT SELECT ON {DB}.t_side TO r_unl")
    r("GRANT SELECT ON `pb59\\_walk%`.* TO r_wild")
    r(f"GRANT SELECT ON {DB}.t_side TO r_cyc2")


def cases(run):
    r = run.root
    # 1. Exact worker: recursive inheritance r_top -> r_mid -> r_base, default role, nothing else reachable.
    run.user("w_exact")
    r("GRANT r_top TO w_exact@localhost")
    r("SET DEFAULT ROLE r_top TO w_exact@localhost")
    acc, reasons, rep, probes = run.evaluate("exact_recursive_roles", ("w_exact", "localhost"), R_TOP, True,
                                             expect_identity="w_exact@localhost")
    run.check("exact_recursive_roles", "REAL_MYSQL_inherited_three_levels",
              [list(x) for x in rep["states"]["login"]["roles"]] ==
              [["r_top", "%"], ["r_mid", "%"], ["r_base", "%"]], rep["states"]["login"]["roles"])
    p = probe_of(probes, "login", f"update {DB}.t_main.c2")
    run.check("exact_recursive_roles", "REAL_MYSQL_column_grant_denies_other_column", p and p["observed"] is False,
              p)
    p = probe_of(probes, "none", f"select {DB}.t_main.id")
    run.check("exact_recursive_roles", "REAL_MYSQL_set_role_none_denies", p and p["observed"] is False, p)

    # 2/3. Multiple granted roles, only one default: SET ROLE ALL reaches the other one.
    run.user("w_multi")
    r("GRANT r_top, r_side TO w_multi@localhost")
    r("SET DEFAULT ROLE r_top TO w_multi@localhost")
    acc, reasons, rep, probes = run.evaluate("multi_role_hidden_by_default", ("w_multi", "localhost"), R_TOP, False,
                                             reason="state all: privileges outside the allow-list")
    p = probe_of(probes, "all", f"insert {DB}.t_side.v")
    run.check("multi_role_hidden_by_default", "REAL_MYSQL_set_role_all_reaches_non_default_role",
              p and p["observed"] is True, p)
    p = probe_of(probes, "login", f"insert {DB}.t_side.v")
    run.check("multi_role_hidden_by_default", "REAL_MYSQL_login_state_does_not", p and p["observed"] is False, p)
    run.evaluate("multi_role_declared", ("w_multi", "localhost"), R_TOP + R_SIDE, True)

    # 4. Grant option inherited from a role.
    run.user("w_grant")
    r("GRANT r_grant TO w_grant@localhost")
    r("SET DEFAULT ROLE ALL TO w_grant@localhost")
    acc, reasons, rep, probes = run.evaluate("grant_option", ("w_grant", "localhost"),
                                             [["table", DB, "t_side", "SELECT"]], False,
                                             reason="outside the allow-list: [('table', 'pb59_walker', 't_side', "
                                                    "'GRANT OPTION')")
    p = probe_of(probes, "login", f"grant_option {DB}.t_side")
    run.check("grant_option", "REAL_MYSQL_grant_option_reaches_grant_check", p and p["observed"] is True and
              p["code"] == 1410, p)

    # 5. Role granted WITH ADMIN OPTION.
    run.user("w_admin")
    r("GRANT r_base TO w_admin@localhost WITH ADMIN OPTION")
    r("SET DEFAULT ROLE ALL TO w_admin@localhost")
    acc, reasons, rep, probes = run.evaluate("role_admin_option", ("w_admin", "localhost"), [SEL_MAIN], False,
                                             reason="outside the allow-list: [('role_admin', 'r_base'")
    p = probe_of(probes, "login", "role_admin r_base@%")
    run.check("role_admin_option", "REAL_MYSQL_admin_option_reaches_role_grant", p and p["observed"] is True and
              p["code"] == 3523, p)

    # 6. Global static privilege through a role.
    run.user("w_global")
    r("GRANT r_proc TO w_global@localhost")
    r("SET DEFAULT ROLE ALL TO w_global@localhost")
    acc, reasons, rep, probes = run.evaluate("global_privilege", ("w_global", "localhost"), [], False,
                                             reason="outside the allow-list: [('global', 'PROCESS')")
    p = probe_of(probes, "login", "global PROCESS")
    run.check("global_privilege", "REAL_MYSQL_process_allowed", p and p["observed"] is True, p)

    # 7. PROXY grant.
    run.user("w_proxy")
    r("GRANT PROXY ON w_exact@localhost TO w_proxy@localhost")
    run.evaluate("proxy_grant", ("w_proxy", "localhost"), [], False,
                 reason="outside the allow-list: [('proxy', 'w_exact'")

    # 8. Host identity: two accounts with one name; a socket login lands on 'localhost', not '%'.
    pw_host = run.user("w_host", "localhost")
    run.user("w_host", "%", pw_host)
    r("GRANT r_base TO w_host@localhost")
    r("SET DEFAULT ROLE ALL TO w_host@localhost")
    r("GRANT r_side TO 'w_host'@'%'")
    r("SET DEFAULT ROLE ALL TO 'w_host'@'%'")
    acc, reasons, rep, _ = run.evaluate("host_identity_wrong_declared", ("w_host", "%"), R_SIDE, False,
                                        login=("w_host", pw_host), expect_identity="w_host@localhost",
                                        reason=["identity:", "worker login resolves"])
    run.evaluate("host_identity_exact", ("w_host", "localhost"), [SEL_MAIN], True,
                 expect_identity="w_host@localhost")

    # 9. Anonymous ''@'localhost' shadows w_anon@'%' for socket logins.
    pw_anon = run.user("w_anon", "%")
    r("GRANT r_base TO 'w_anon'@'%'")
    r("SET DEFAULT ROLE ALL TO 'w_anon'@'%'")
    r(f"CREATE USER ''@'localhost' IDENTIFIED BY {pw.sqlstr(pw_anon)}")
    acc, reasons, rep, _ = run.evaluate("anonymous_shadow", ("w_anon", "%"), [SEL_MAIN], False,
                                        login=("w_anon", pw_anon), expect_identity="@localhost",
                                        reason=["identity:", "worker login resolves"])
    run.check("anonymous_shadow", "REAL_MYSQL_walker_predicted_anonymous", rep["identity"]["predicted"] ==
              ["", "localhost"], rep["identity"])
    r("DROP USER ''@'localhost'")
    run.evaluate("anonymous_removed", ("w_anon", "%"), [SEL_MAIN], True, login=("w_anon", pw_anon),
                 expect_identity="w_anon@%")

    # 10. A reachable role that is an unlocked login.
    pw_unl = secrets.token_hex(16)
    r(f"ALTER USER r_unl IDENTIFIED BY {pw.sqlstr(pw_unl)} ACCOUNT UNLOCK")
    run.user("w_unl")
    r("GRANT r_unl TO w_unl@localhost")
    r("SET DEFAULT ROLE ALL TO w_unl@localhost")
    run.evaluate("unlocked_role", ("w_unl", "localhost"), [["table", DB, "t_side", "SELECT"]], False,
                 reason="can log in")
    s = Session(run.server.sock, "r_unl", pw_unl)
    run.check("unlocked_role", "REAL_MYSQL_role_account_logs_in", s.one("SELECT CURRENT_USER()") == "r_unl@%")
    s.close()

    # 11. activate_all_roles_on_login: no default role, so the login state follows the variable.
    run.user("w_act")
    r("GRANT r_top TO w_act@localhost")
    acc, reasons, rep, probes = run.evaluate("activate_all_off", ("w_act", "localhost"), R_TOP, True)
    p = probe_of(probes, "login", f"select {DB}.t_main.id")
    run.check("activate_all_off", "REAL_MYSQL_login_without_default_denies", p and p["observed"] is False, p)
    r("SET GLOBAL activate_all_roles_on_login = ON")
    acc, reasons, rep, probes = run.evaluate("activate_all_on", ("w_act", "localhost"), R_TOP, True)
    p = probe_of(probes, "login", f"select {DB}.t_main.id")
    run.check("activate_all_on", "REAL_MYSQL_login_activates_all_granted", p and p["observed"] is True, p)
    run.check("activate_all_on", "REAL_MYSQL_walk_reads_variable", rep["activate_all_roles_on_login"] is True)

    # 12. Mandatory roles: reachable by every account through SET ROLE ALL (and at login while activate_all is ON).
    r("SET GLOBAL mandatory_roles = 'r_mand'")
    acc, reasons, rep, probes = run.evaluate("mandatory_undeclared", ("w_exact", "localhost"), R_TOP, False,
                                             reason="outside the allow-list: [('column', 'pb59_walker', 't_side', "
                                                    "'v', 'SELECT')")
    p = probe_of(probes, "login", f"select {DB}.t_side.v")
    run.check("mandatory_undeclared", "REAL_MYSQL_mandatory_active_at_login_with_activate_all",
              p and p["observed"] is True, p)
    r("SET GLOBAL activate_all_roles_on_login = OFF")
    acc, reasons, rep, probes = run.evaluate("mandatory_set_role_all", ("w_exact", "localhost"), R_TOP, False,
                                             reason="state all: privileges outside the allow-list")
    p_login, p_all = probe_of(probes, "login", f"select {DB}.t_side.v"), probe_of(probes, "all",
                                                                                     f"select {DB}.t_side.v")
    run.check("mandatory_set_role_all", "REAL_MYSQL_mandatory_inactive_at_login",
              p_login and p_login["observed"] is False, p_login)
    run.check("mandatory_set_role_all", "REAL_MYSQL_mandatory_reached_by_set_role_all",
              p_all and p_all["observed"] is True, p_all)
    run.evaluate("mandatory_declared", ("w_exact", "localhost"), R_TOP + R_MAND, True)
    r("SET GLOBAL mandatory_roles = ''")

    # 13. Root is the oracle, never a worker.
    acc, reasons, rep, _ = run.evaluate("root_declared_as_worker", ("root", "localhost"), [], False,
                                        login=("root", None), reason=["root oracle", "SYSTEM_USER"])

    # 14. Schema grant on a wildcard pattern: metadata names no exact schema, the server still allows.
    run.user("w_wild")
    r("GRANT r_wild TO w_wild@localhost")
    r("SET DEFAULT ROLE ALL TO w_wild@localhost")
    acc, reasons, rep, probes = run.evaluate("wildcard_schema", ("w_wild", "localhost"),
                                             [["schema", "pb59\\_walk%", "SELECT"]], False,
                                             reason=["unknown observations", "probe disagrees"])
    run.check("wildcard_schema", "REAL_MYSQL_unknown_wildcard_reported",
              any("wildcard" in u for u in rep["unknown"]), rep["unknown"])
    p = probe_of(probes, "login", f"select {DB}.t_main.id")
    run.check("wildcard_schema", "REAL_MYSQL_server_allows_through_pattern", p and p["observed"] is True, p)

    # 15. HARNESS: a vocabulary that lacks a column privilege must refuse, not skip it.
    voc = pw.vocabulary()
    del voc["column"]["Update"]
    acc, reasons, rep, _ = run.evaluate("harness_unknown_vocabulary", ("w_exact", "localhost"), R_TOP, False,
                                        voc=voc, probe=False, reason="unknown observations")
    run.check("harness_unknown_vocabulary", "HARNESS_unknown_reported",
              any("column privilege 'Update'" in u for u in rep["unknown"]), rep["unknown"])

    # 16. Partial revokes (late: restrictions keep partial_revokes from being turned off again).
    r("SET GLOBAL partial_revokes = ON")
    run.user("w_part")
    r("GRANT SELECT ON *.* TO w_part@localhost")
    r("REVOKE SELECT ON mysql.* FROM w_part@localhost")
    acc, reasons, rep, probes = run.evaluate("partial_revoke", ("w_part", "localhost"), [["global", "SELECT"]],
                                             False, reason=["unknown observations", "probe disagrees"])
    run.check("partial_revoke", "REAL_MYSQL_restriction_reported_unknown",
              any("attribute" in u for u in rep["unknown"]), rep["unknown"])
    p = probe_of(probes, "login", "mysql.user")
    run.check("partial_revoke", "REAL_MYSQL_server_denies_what_global_grant_suggests",
              p and p["observed"] is False and p["expected"] is True, p)

    # 17. FORGED, last because a forged graph is the one state that could upset the server. The server refuses
    # circular role grants (4027), so the cycle is written into the grant tables to test the walk.
    first, second = run.server.sql("GRANT r_cyc1 TO r_cyc2"), run.server.sql("GRANT r_cyc2 TO r_cyc1")
    run.check("forged_cycle", "REAL_MYSQL_server_refuses_circular_grant", first is not None and second is None,
              f"{first!r} {second!r}")
    run.user("w_cyc")
    r("GRANT r_cyc1 TO w_cyc@localhost")
    r("SET DEFAULT ROLE ALL TO w_cyc@localhost")
    r("INSERT INTO mysql.role_edges VALUES ('%', 'r_cyc2', '%', 'r_cyc1', 'N')")
    r("FLUSH PRIVILEGES")
    edges = r("SELECT COUNT(*) FROM mysql.role_edges WHERE FROM_USER LIKE 'r\\_cyc%' AND TO_USER LIKE 'r\\_cyc%'")
    run.check("forged_cycle", "FORGED_cycle_present", edges == "2", edges)
    started = time.monotonic()
    acc, reasons, rep, probes = run.evaluate("forged_cycle", ("w_cyc", "localhost"),
                                             [["table", DB, "t_side", "SELECT"]], False, reason="cycles")
    run.check("forged_cycle", "FORGED_walk_terminates_and_reports_cycle", rep["cycles"] and
              time.monotonic() - started < 120, rep["cycles"])
    p = probe_of(probes, "all", f"select {DB}.t_side.v")
    run.check("forged_cycle", "REAL_MYSQL_server_still_serves_cycle_login", p is not None, p)
    r("DELETE FROM mysql.role_edges WHERE FROM_USER LIKE 'r\\_cyc%' AND TO_USER LIKE 'r\\_cyc%'")
    r("FLUSH PRIVILEGES")
    run.check("forged_cycle", "HARNESS_forged_rows_removed", r("SELECT COUNT(*) FROM mysql.role_edges WHERE "
                                                                "FROM_USER LIKE 'r\\_cyc%' AND TO_USER LIKE "
                                                                "'r\\_cyc%'") == "0")

def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--walker-dir", help="mutant runs only")
    args = p.parse_args()
    user, version = preflight(args.approval, args.allow_root_daemon)
    if args.root.exists():
        die(f"{args.root} exists; use a fresh directory")
    args.root.mkdir(parents=True, mode=0o700)
    server = Server(args.root, user)
    server.start()
    run = Run(server)
    try:
        setup(run)
        cases(run)
    finally:
        server.stop()
    failed = [c for c in run.checks if not c["ok"]]
    source = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in sorted(HERE.glob("*.py"))}
    report = {"release_acceptance": False, "approval": args.approval, "mysqld": version, "source_sha256": source,
              "walker": str(Path(pw.__file__).resolve()),
              "checks": run.checks, "cases": run.cases,
              "summary": {"checks": len(run.checks), "failed": len(failed),
                          "probes": sum(len(c["probes"]) for c in run.cases),
                          "verdicts": {c["case"]: ("ACCEPT" if c["accept"] else "REFUSE") for c in run.cases}}}
    out = args.root / "privilege_walker_report.json"
    out.write_text(json.dumps(report, indent=1, default=list) + "\n")
    for c in failed:
        print(f"FAIL {c['case']} {c['check']}: {c['detail']}")
    print(json.dumps(report["summary"], indent=1))
    print(f"report: {out} sha256 {hashlib.sha256(out.read_bytes()).hexdigest()}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
