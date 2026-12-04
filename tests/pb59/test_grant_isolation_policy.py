"""Adversarial cases for grant_isolation_policy.py (CS01 #80 7282155414, 7308591977). Pure; no database."""
import copy
import json
import unittest
from pathlib import Path

from grant_isolation_policy import (ACCEPTED, ACTIVE, CHARACTER_TABLES, CLEARANCE_COLUMNS, CUSTODY_SCHEMA, NOT_READY,
                                    READY, REFUSED, SUPPORTED_PROFILES, TABLES, UNKNOWN, definition_digest,
                                    evaluate_security, schema_pattern_matches)
from grant_isolation_policy import evaluate as evaluate_both

evaluate = evaluate_security

WORLD, UPD, WRITER, RES, READ, DBA = ("'acore'@'localhost'", "'acupdater'@'localhost'", "'pb59writer'@'localhost'",
                                      "'pb59resolver'@'localhost'", "'agreadback'@'localhost'", "'root'@'localhost'")
SYS = "'mysql.sys'@'localhost'"
SYSTEM = (SYS, "'mysql.session'@'localhost'", "'mysql.infoschema'@'localhost'")
VERSION = "8.0.46-0ubuntu0.24.04.5"
S = CUSTODY_SCHEMA
C = "acore_characters"
BUILD = SUPPORTED_PROFILES[("mysql", VERSION)]
D = definition_digest(["SELECT 1"])


def g(account, privilege, schema="", table="", column="", grantable=False):
    return {"account": account, "privilege": privilege, "schema": schema, "table": table, "column": column,
            "grantable": grantable}


def writer_grants(account):
    """The disposable R1 writer: no INSERT on the dba-provisioned store row, plus the D1-A schema LOCK TABLES."""
    return ([g(account, "SELECT", S, t) for t in TABLES] + [g(account, "INSERT", S, t) for t in TABLES[1:]] +
            [g(account, "UPDATE", S, "pb59_custody_store", "last_generation"), g(account, "LOCK TABLES", S)] +
            [g(account, "INSERT", C, t) for t in CHARACTER_TABLES])


def builtin_objects():
    """The 150 objects mysql.sys defines on that build; the two DEFINER triggers carry their reviewed digests."""
    data = json.loads(Path(__file__).with_name("builtin_objects_mysql_8.0.46.json").read_text())
    out = []
    for o in data["objects"]:
        key = (o["type"], o["schema"], o["name"], SYS)
        digest = BUILD["builtin_definer_objects"].get(key) or definition_digest([o["name"]])
        out.append(dict(o, definer=SYS, definition_sha256=digest))
    return out


def obj_(type_, schema, name, definer, security, definition="SELECT 1"):
    return {"type": type_, "schema": schema, "name": name, "definer": definer, "sql_security": security,
            "definition_sha256": definition_digest([definition])}


def builtin_system_grants():
    """Exactly what the R6 observer read from the built-in accounts of a fresh 8.0.46-0ubuntu0.24.04.5."""
    infoschema, session = SYSTEM[2], SYSTEM[1]
    out = [g(a, "AUDIT_ABORT_EXEMPT") for a in SYSTEM] + [g(a, "FIREWALL_EXEMPT") for a in SYSTEM]
    out += [g(a, "SYSTEM_USER") for a in SYSTEM]
    out += [g(infoschema, "SELECT"), g(SYS, "USAGE"), g(SYS, "TRIGGER", "sys"), g(SYS, "SELECT", "sys", "sys_config")]
    out += [g(session, p) for p in ("AUTHENTICATION_POLICY_ADMIN", "BACKUP_ADMIN", "CLONE_ADMIN", "CONNECTION_ADMIN",
                                    "PERSIST_RO_VARIABLES_ADMIN", "SESSION_VARIABLES_ADMIN", "SHUTDOWN", "SUPER",
                                    "SYSTEM_VARIABLES_ADMIN")]
    out += [g(session, "SELECT", "mysql", "user"), g(session, "SELECT", "performance_schema")]
    return out


def no_roles():
    return {"edges": [], "default_roles": [], "mandatory_roles": "", "activate_all_roles_on_login": False}


def good():
    grants = [g(a, "USAGE") for a in (WORLD, UPD, WRITER, RES, READ)]
    for priv in ("SELECT", "INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "INDEX", "LOCK TABLES"):
        grants += [g(WORLD, priv, "acore\\_characters"), g(UPD, priv, "acore\\_characters"),
                   g(UPD, priv, "acore\\_world")]
    grants += writer_grants(WRITER)
    grants += [g(RES, "SELECT", S, t) for t in TABLES] + [g(RES, "LOCK TABLES", S)]
    grants += [g(RES, "UPDATE", S, "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS]
    grants += [g(RES, "DELETE", S, t) for t in ACTIVE]
    grants += [g(READ, "SELECT", "acore_characters", t) for t in ("character_inventory", "item_instance",
                                                                   "character_gifts")]
    grants += [g(DBA, "ALL PRIVILEGES", grantable=True)] + builtin_system_grants()
    bindings = {"world": [WORLD], "updater": [UPD], "writer": [WRITER], "resolver": [RES], "readback": [READ],
                "dba": [DBA], "system": list(SYSTEM), "role": []}
    accounts = {a: {"any_role": False, "any_proxy": False, "locked": a in SYSTEM}
                for a in (WORLD, UPD, WRITER, RES, READ, DBA) + SYSTEM}
    return {"profile": {"flavor": "mysql", "version": VERSION, "partial_revokes": False, "lower_case_table_names": 0},
            "bindings": bindings, "accounts": accounts, "grants": grants, "stored_objects": builtin_objects(),
            "role_graph": no_roles(), "character_schema": C}


def changed(mutate):
    att = copy.deepcopy(good())
    mutate(att)
    return evaluate(att)


def add(*grants):
    return lambda att: att["grants"].extend(grants)


def drop(grant):
    return lambda att: att["grants"].remove(grant)


class PolicyTest(unittest.TestCase):
    def verdict(self, mutate):
        return changed(mutate)[0]

    def test_complete_minimum_profile_is_accepted(self):
        self.assertEqual(evaluate(good()), (ACCEPTED, []))
        self.assertEqual(self.verdict(lambda a: a["profile"].update(lower_case_table_names=1)), ACCEPTED)

    def reasons(self, mutate):
        return " | ".join(changed(mutate)[1])

    def test_each_rule_reports_its_own_reason(self):
        """Survivor-driven: each case below fails for exactly the rule under test."""
        self.assertFalse(schema_pattern_matches("acore\\xpb59_custody", S, False))     # escape is literal
        w2 = "'w2'@'localhost'"
        def second_writer(a):
            a["bindings"]["writer"].append(w2)
            a["accounts"][w2] = {"any_role": False, "any_proxy": False, "locked": False}
            a["grants"].extend([g(w2, "USAGE")] + writer_grants(w2))
        self.assertEqual(changed(second_writer), (REFUSED, ["more than one writer account"]))
        for role, account in (("writer", WRITER), ("resolver", RES), ("world", WORLD), ("updater", UPD)):
            def unbind(a, role=role, account=account):
                a["bindings"][role] = []
                a["accounts"].pop(account)
                a["grants"] = [x for x in a["grants"] if x["account"] != account]
            with self.subTest(role=role):
                self.assertEqual(changed(unbind), (UNKNOWN, [f"no {role} account bound"]))
        self.assertIn("binding entry is not a normalized account",
                      self.reasons(lambda a: a["bindings"].update(system=[SYS, "'mysql.evil'@'localhost'"])))
        def grantable(a):
            a["grants"].remove(g(WRITER, "SELECT", S, TABLES[0]))
            a["grants"].append(g(WRITER, "SELECT", S, TABLES[0], grantable=True))
        self.assertEqual(changed(grantable), (REFUSED, [f"{WRITER} (writer): GRANT OPTION"]))
        def upper_table(a):
            a["profile"]["lower_case_table_names"] = 1
            a["grants"].remove(g(WRITER, "SELECT", S, TABLES[0]))
            a["grants"].append(g(WRITER, "SELECT", S, TABLES[0].upper()))
        self.assertEqual(changed(upper_table), (ACCEPTED, []))

    # (1) schema patterns, escapes, case
    def test_pattern_matching(self):
        self.assertTrue(schema_pattern_matches("acore%", S, False))
        self.assertTrue(schema_pattern_matches("acore_pb59_custody", S, False))       # _ is a wildcard too
        self.assertTrue(schema_pattern_matches("acore_pb59_custod_", S, False))
        self.assertTrue(schema_pattern_matches("%", S, False))
        self.assertFalse(schema_pattern_matches("acore\\_characters", S, False))
        self.assertFalse(schema_pattern_matches("acore_characters", S, False))
        self.assertFalse(schema_pattern_matches("acore\\%", S, False))                # escaped: literal %
        self.assertFalse(schema_pattern_matches("ACORE%", S, False))
        self.assertTrue(schema_pattern_matches("ACORE%", S, True))
        self.assertIsNone(schema_pattern_matches("acore\\", S, False))

    def test_wildcard_schema_grants_reaching_custody_are_refused(self):
        for grant in (g(WORLD, "DELETE", "acore%"), g(UPD, "DROP", "%"), g(WORLD, "SELECT", "acore_pb59_%"),
                      g(WORLD, "UPDATE", "acore_pb59_custod_"), g(WRITER, "INSERT", S),
                      g(RES, "DELETE", "acore\\_pb59\\_custody"), g(READ, "SELECT", "a%y")):
            with self.subTest(grant=grant):
                self.assertEqual(self.verdict(add(grant)), REFUSED)

    def test_case_folding_follows_the_attested_profile(self):
        upper = g(WORLD, "DELETE", "ACORE%")
        self.assertEqual(self.verdict(add(upper)), ACCEPTED)                           # lctn 0: no match
        self.assertEqual(self.verdict(lambda a: (a["profile"].update(lower_case_table_names=1),
                                                 a["grants"].append(upper))), REFUSED)
        upper_table = g(WORLD, "DELETE", "ACORE_PB59_CUSTODY", "PB59_CUSTODY_ACTIVE_OWNER")
        self.assertEqual(self.verdict(lambda a: (a["profile"].update(lower_case_table_names=2),
                                                 a["grants"].append(upper_table))), REFUSED)

    def test_unsupported_or_missing_profile_is_unknown(self):
        for change in ({"partial_revokes": True}, {"flavor": "mariadb"}, {"lower_case_table_names": 3},
                       {"lower_case_table_names": True}):
            with self.subTest(change=change):
                self.assertEqual(self.verdict(lambda a, c=change: a["profile"].update(c)), UNKNOWN)
        self.assertEqual(self.verdict(lambda a: a.pop("profile")), UNKNOWN)
        # A violation still refuses under an unknown profile, judged case-insensitively.
        self.assertEqual(self.verdict(lambda a: (a["profile"].update(partial_revokes=True),
                                                 a["grants"].append(g(WORLD, "DELETE", "ACORE%")))), REFUSED)
        self.assertEqual(self.verdict(add(g(WORLD, "SELECT", "acore\\"))), UNKNOWN)   # dangling escape

    # (2) completeness and exact bindings
    def test_empty_or_partial_attestations_are_never_accepted(self):
        self.assertEqual(evaluate(None)[0], UNKNOWN)
        dba_only = {"profile": good()["profile"], "bindings": {r: [] for r in good()["bindings"]},
                    "accounts": {}, "grants": [], "stored_objects": []}
        dba_only["bindings"]["dba"] = [DBA]
        dba_only["accounts"] = {DBA: {"any_role": False, "any_proxy": False, "locked": False}}
        self.assertEqual(evaluate(dba_only)[0], UNKNOWN)
        for mutate in (lambda a: a["bindings"].pop("system"), lambda a: a.pop("grants"),
                       lambda a: a["bindings"].update(writer=[]), lambda a: a["bindings"].update(resolver=[]),
                       lambda a: a["bindings"].update(world=[]), lambda a: a["accounts"].pop(UPD),
                       lambda a: a["accounts"][WORLD].pop("locked"), lambda a: a.pop("stored_objects"),
                       lambda a: a["grants"].append({"account": WORLD, "privilege": "select"})):
            with self.subTest(mutate=mutate):
                self.assertNotEqual(changed(mutate)[0], ACCEPTED)

    def test_every_required_privilege_is_needed_for_readiness_not_isolation(self):
        for grant in ([g(WRITER, "UPDATE", S, "pb59_custody_store", "last_generation")] +
                      [g(WRITER, "INSERT", S, t) for t in TABLES[1:]] + [g(WRITER, "LOCK TABLES", S)] +
                      [g(RES, "LOCK TABLES", S)] +
                      [g(RES, "UPDATE", S, "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS] +
                      [g(RES, "DELETE", S, t) for t in ACTIVE] + [g(RES, "SELECT", S, "pb59_custody_member")]):
            with self.subTest(missing=grant):
                att = copy.deepcopy(good())
                drop(grant)(att)
                result = evaluate_both(att)
                self.assertEqual(result["security"], (ACCEPTED, []))       # a missing right weakens nothing
                self.assertEqual(result["readiness"][0], NOT_READY)
                self.assertTrue(any("required privileges missing" in r for r in result["readiness"][1]))

    def test_binding_errors(self):
        for mutate in (lambda a: a["bindings"].update(writer=[WRITER, "'w2'@'localhost'"]),
                       lambda a: a["bindings"].update(world=[WORLD, DBA]),            # dba credential reuse
                       lambda a: a["bindings"].update(writer=[DBA]),
                       lambda a: a["bindings"].update(world=["acore@localhost"]),     # not normalized
                       lambda a: a["bindings"].update(system=["'mysql.evil'@'localhost'"]),
                       add(g("'ghost'@'localhost'", "USAGE"))):
            with self.subTest(mutate=mutate):
                self.assertEqual(changed(mutate)[0], REFUSED)

    # role-specific negatives (ordinary world, GM, module and updater paths)
    def test_service_roles_outside_their_rights(self):
        for grant in (g(WORLD, "SELECT", S, "pb59_custody_attempt"), g(WORLD, "ALL PRIVILEGES"),
                      g(WORLD, "SET_USER_ID"), g(UPD, "ALTER", S, "pb59_custody_attempt"), g(UPD, "SUPER"),
                      g(WRITER, "DELETE", S, "pb59_custody_active_owner"),
                      g(WRITER, "UPDATE", S, "pb59_custody_attempt", "cleared_at"),
                      g(WRITER, "SELECT", S, "unrelated"), g(RES, "INSERT", S, "pb59_custody_attempt"),
                      g(RES, "UPDATE", S, "pb59_custody_attempt", "owner_guid"),
                      g(RES, "DELETE", S, "pb59_custody_member"), g(READ, "SELECT"),
                      g(WRITER, "SELECT", S, TABLES[0], grantable=True), g(SYS, "SELECT", S, TABLES[0]),
                      g(SYS, "SELECT")):
            with self.subTest(grant=grant):
                self.assertEqual(self.verdict(add(grant)), REFUSED)
        # CS01 §1: even an administrative global is refused unless it is exactly the build's own.
        self.assertEqual(self.verdict(add(g(SYS, "SYSTEM_VARIABLES_ADMIN"))), REFUSED)
        self.assertEqual(self.verdict(add(g(DBA, "DELETE", S, TABLES[1]))), ACCEPTED)

    def test_role_proxy_lock_and_duplicates(self):
        self.assertEqual(self.verdict(lambda a: a["accounts"][WRITER].update(any_role=True)), REFUSED)
        self.assertEqual(self.verdict(lambda a: a["accounts"][WORLD].update(any_proxy=True)), REFUSED)
        self.assertEqual(self.verdict(lambda a: a["accounts"][SYS].update(locked=False)), REFUSED)
        self.assertEqual(self.verdict(add(g(WRITER, "SELECT", S, TABLES[0]))), REFUSED)

    # (3) definer-context stored objects
    def test_definer_objects_that_bridge_custody_are_refused(self):
        for obj in ({"type": "procedure", "schema": "acore_characters", "name": "p", "definer": WRITER,
                     "sql_security": "DEFINER", "definition_sha256": D},
                    {"type": "view", "schema": "acore_characters", "name": "v", "definer": RES,
                     "sql_security": "DEFINER", "definition_sha256": D},
                    {"type": "trigger", "schema": "acore_characters", "name": "t", "definer": RES,
                     "sql_security": "INVOKER", "definition_sha256": D},       # triggers always definer
                    {"type": "event", "schema": "acore_characters", "name": "e", "definer": DBA,
                     "sql_security": "INVOKER", "definition_sha256": D},
                    {"type": "function", "schema": "x", "name": "f", "definer": "'gone'@'localhost'",
                     "sql_security": "DEFINER", "definition_sha256": D}):
            with self.subTest(obj=obj):
                self.assertEqual(self.verdict(lambda a, o=obj: a["stored_objects"].append(o)), REFUSED)
        harmless = [{"type": "procedure", "schema": "acore_characters", "name": "p", "definer": WRITER,
                     "sql_security": "INVOKER", "definition_sha256": D},
                    {"type": "trigger", "schema": "acore_characters", "name": "t", "definer": WORLD,
                     "sql_security": "DEFINER", "definition_sha256": D}]
        self.assertEqual(self.verdict(lambda a: a["stored_objects"].extend(harmless)), ACCEPTED)
        self.assertEqual(self.verdict(lambda a: a["stored_objects"].append({"type": "macro"})), UNKNOWN)


SECRET = "SECRET-raw-evidence-7f3a"
SECRET_TEXT = "SECRET-raw-evidence-7f3a who/what"   # a well-typed string that no name or account pattern accepts
BACKSTOP = "internal error on malformed attestation"


class TypedFailureTest(unittest.TestCase):
    """CS01 #80 7308591977 (1): malformed structured input gives a typed verdict, never an exception or a leak."""

    def malformed_cases(self):
        def obj(**over):
            o = {"type": "procedure", "schema": "acore_characters", "name": "p", "definer": WORLD,
                 "sql_security": "DEFINER", "definition_sha256": D}
            o.update(over)
            return lambda a: a["stored_objects"].append(o)
        bad_values = ([SECRET], {SECRET: 1}, {SECRET}, 7, None, True, 1.5, b"x", (SECRET,), SECRET_TEXT)
        cases = []
        for v in bad_values:
            cases += [obj(definer=v), obj(schema=v), obj(name=v), obj(type=v), obj(sql_security=v),
                      lambda a, v=v: a["bindings"]["writer"].append(v),
                      lambda a, v=v: a["bindings"]["system"].append(v),
                      lambda a, v=v: a["bindings"].update(readback=[v]),
                      lambda a, v=v: a["grants"].append(g(v, "SELECT")),
                      lambda a, v=v: a["grants"].append(dict(g(WORLD, "SELECT"), privilege=v)),
                      lambda a, v=v: a["grants"].append(dict(g(WORLD, "SELECT"), schema=v)),
                      lambda a, v=v: a["grants"].append(dict(g(WORLD, "SELECT"), grantable=v)),
                      lambda a, v=v: a["accounts"][WORLD].update(locked=v if type(v) is not bool else [v]),
                      lambda a, v=v: a["accounts"].update({WORLD: v}),
                      lambda a, v=v: a["profile"].update(version=v),
                      lambda a, v=v: a["profile"].update(flavor=v),
                      lambda a, v=v: a["profile"].update(lower_case_table_names=v),
                      lambda a, v=v: a["grants"].append(v),
                      lambda a, v=v: a["stored_objects"].append(v),
                      lambda a, v=v: a.update(grants=v), lambda a, v=v: a.update(stored_objects=v),
                      lambda a, v=v: a.update(profile=v), lambda a, v=v: a.update(bindings=v)]
        cases += [lambda a: a["accounts"].update({7: {"any_role": False, "any_proxy": False, "locked": False}}),
                  lambda a: a["accounts"].update({(SECRET,): {}})]
        return cases

    def test_every_malformed_shape_is_typed_without_the_backstop(self):
        for n, mutate in enumerate(self.malformed_cases()):
            with self.subTest(case=n):
                att = copy.deepcopy(good())
                mutate(att)
                security = evaluate_security(att)
                both = evaluate_both(att)
                self.assertIn(security[0], (REFUSED, UNKNOWN))
                self.assertNotIn(BACKSTOP, security[1])                     # typed handling, not the catch-all
                self.assertEqual(both["security"], security)
                self.assertIn(both["readiness"][0], (NOT_READY, UNKNOWN))
                self.assertNotIn(SECRET, repr(security) + repr(both))       # no raw evidence in reasons

    def test_cs01_reported_crashes(self):
        bad_definer = {"type": "view", "schema": "s", "name": "v", "definer": [WRITER], "sql_security": "DEFINER",
                       "definition_sha256": D}
        for mutate in (lambda a: a["stored_objects"].append(bad_definer),
                       lambda a: a["bindings"]["writer"].append([WRITER])):
            att = copy.deepcopy(good())
            mutate(att)
            self.assertIn(evaluate_security(att)[0], (REFUSED, UNKNOWN))

    def test_backstop_is_typed_and_silent(self):
        import grant_isolation_policy as policy
        original = policy._analyse
        def boom(att):
            raise RuntimeError(SECRET)
        policy._analyse = boom
        try:
            self.assertEqual(evaluate_security(good()), (UNKNOWN, [BACKSTOP]))
            self.assertEqual(evaluate_both(good()), {"security": (UNKNOWN, [BACKSTOP]),
                                                     "readiness": (UNKNOWN, [BACKSTOP])})
        finally:
            policy._analyse = original

    def test_top_level_garbage(self):
        for att in (None, [], SECRET, 3, {"profile": [SECRET]}, {}):
            with self.subTest(att=type(att).__name__):
                self.assertEqual(evaluate_security(att)[0], UNKNOWN)
                self.assertEqual(evaluate_both(att)["readiness"][0], UNKNOWN)


class VersionBindingTest(unittest.TestCase):
    """CS01 #80 7308591977 (2): the profile is bound to an exact reviewed product/version and its system accounts."""

    def test_exact_reviewed_build_only(self):
        self.assertEqual(evaluate_security(good()), (ACCEPTED, []))
        for change in ({"version": "8.0.46"}, {"version": "8.0.47-0ubuntu0.24.04.5"}, {"version": "8.4.3"},
                       {"version": ""}, {"flavor": "mariadb"}, {"flavor": "MySQL"}):
            with self.subTest(change=change):
                self.assertEqual(changed(lambda a, c=change: a["profile"].update(c))[0], UNKNOWN)
        self.assertEqual(changed(lambda a: a["profile"].pop("version"))[0], UNKNOWN)       # no-version baseline

    def test_system_inventory_must_match_the_build(self):
        session = "'mysql.session'@'localhost'"
        def drop_session(a):
            a["bindings"]["system"].remove(session)
            a["accounts"].pop(session)
            a["grants"] = [x for x in a["grants"] if x["account"] != session]
        self.assertEqual(changed(drop_session),
                         (UNKNOWN, ["system account inventory differs from the supported build's built-in accounts",
                                    "built-in grants differ from the supported build (missing)"]))


class ReadinessTest(unittest.TestCase):
    """CS01 #80 7308591977 (3): isolation and operational readiness are separate verdicts."""

    def both(self, mutate=lambda a: None):
        att = copy.deepcopy(good())
        mutate(att)
        return evaluate_both(att)

    def test_baseline_is_accepted_and_ready(self):
        self.assertEqual(self.both(), {"security": (ACCEPTED, []), "readiness": (READY, [])})

    def test_missing_readback_is_isolated_but_not_ready(self):
        def drop_readback(a):
            a["bindings"]["readback"] = []
            a["accounts"].pop(READ)
            a["grants"] = [x for x in a["grants"] if x["account"] != READ]
        result = self.both(drop_readback)
        self.assertEqual(result["security"], (ACCEPTED, []))
        self.assertEqual(result["readiness"][0], NOT_READY)
        self.assertIn("readback", result["readiness"][1][0])

    def test_locked_writer_is_not_ready_but_locked_resolver_is(self):
        writer = self.both(lambda a: a["accounts"][WRITER].update(locked=True))
        self.assertEqual(writer["security"], (ACCEPTED, []))
        self.assertEqual(writer["readiness"], (NOT_READY, [f"{WRITER} (writer): account locked"]))
        self.assertEqual(self.both(lambda a: a["accounts"][RES].update(locked=True)),
                         {"security": (ACCEPTED, []), "readiness": (READY, [])})

    def test_ready_implies_accepted(self):
        refused = self.both(lambda a: a["grants"].append(g(WORLD, "DELETE", "acore%")))
        self.assertEqual(refused["security"][0], REFUSED)
        self.assertEqual(refused["readiness"], (NOT_READY, ["custody isolation refused"]))
        unknown = self.both(lambda a: a["profile"].pop("version"))
        self.assertEqual(unknown["security"][0], UNKNOWN)
        self.assertEqual(unknown["readiness"], (UNKNOWN, ["custody isolation unknown"]))


ROLE, INNER = "'pb59_custody_all'@'%'", "'pb59_inner'@'%'"


def role_account(a, account, *grants):
    a["bindings"]["role"].append(account)
    a["accounts"][account] = {"any_role": False, "any_proxy": False, "locked": True}
    a["grants"].extend([g(account, "USAGE")] + list(grants))


def grant_role(a, role, grantee, admin=False, default=False):
    a["role_graph"]["edges"].append({"role": role, "grantee": grantee, "admin": admin})
    a["accounts"][grantee]["any_role"] = True
    if default:
        a["role_graph"]["default_roles"].append({"account": grantee, "role": role})


class RoleGraphTest(unittest.TestCase):
    """CS01 #80 7423123607 D2: a granted role is a privilege path even while inactive (disposable R7)."""

    def result(self, mutate):
        return changed(mutate)

    def test_r7_inactive_non_default_role_on_the_writer_is_refused_and_named(self):
        def r7(a):                      # exactly the disposable R7 shape: ALL on custody, granted, not default
            role_account(a, ROLE, g(ROLE, "ALL PRIVILEGES", S))
            grant_role(a, ROLE, WRITER)
        verdict, reasons = self.result(r7)
        self.assertEqual(verdict, REFUSED)
        self.assertIn(f"{WRITER} (writer): holds role {ROLE}", reasons)
        self.assertIn(f"{WRITER} (writer) via role {ROLE}: schema-level grant on {S} reaches custody", reasons)
        self.assertIn(f"{WRITER}: role or proxy present", reasons)

    def test_nested_roles_are_followed_transitively(self):
        def nested(a):
            role_account(a, INNER, g(INNER, "DELETE", S, "pb59_custody_active_item"))
            role_account(a, ROLE)
            grant_role(a, INNER, ROLE)
            grant_role(a, ROLE, WORLD, default=True)
        reasons = self.result(nested)[1]
        self.assertIn(f"{WORLD} (world) via role {INNER}: custody privilege not allowed for this role", reasons)
        self.assertNotIn(f"{WORLD} (world) via role {ROLE}: custody privilege not allowed for this role", reasons)

    def test_cycles_terminate(self):
        def cycle(a):
            role_account(a, ROLE, g(ROLE, "SELECT", S, TABLES[0]))
            role_account(a, INNER)
            grant_role(a, INNER, ROLE)
            grant_role(a, ROLE, INNER)
            grant_role(a, ROLE, READ)
        verdict, reasons = self.result(cycle)
        self.assertEqual(verdict, REFUSED)
        self.assertIn(f"{READ} (readback) via role {ROLE}: custody privilege not allowed for this role", reasons)

    def test_an_ordinary_account_granted_as_a_role_carries_its_rights(self):
        # GRANT 'pb59resolver'@'localhost' TO 'acore'@'localhost' is legal in MySQL 8: the world gets clearance rights.
        verdict, reasons = self.result(lambda a: grant_role(a, RES, WORLD))
        self.assertEqual(verdict, REFUSED)
        self.assertIn(f"{WORLD} (world) via role {RES}: custody privilege not allowed for this role", reasons)
        dba = self.result(lambda a: grant_role(a, DBA, UPD))[1]
        self.assertIn(f"{UPD} (updater) via role {DBA}: global privilege reaches custody", dba)
        self.assertIn(f"{UPD} (updater) via role {DBA}: GRANT OPTION", dba)

    def test_the_lock_exception_does_not_pass_through_a_role_to_other_services(self):
        def lock_role(a):
            role_account(a, ROLE, g(ROLE, "LOCK TABLES", S))
            grant_role(a, ROLE, UPD)
        reasons = self.result(lock_role)[1]
        self.assertIn(f"{UPD} (updater) via role {ROLE}: schema-level grant on {S} reaches custody", reasons)

    def test_admin_option_is_named(self):
        def admin(a):
            role_account(a, ROLE)
            grant_role(a, ROLE, RES, admin=True)
        self.assertIn(f"{RES} (resolver): holds role {ROLE} WITH ADMIN OPTION", self.result(admin)[1])

    def test_dba_roles_and_unreached_custody_roles_are_accepted(self):
        def dba_role(a):
            role_account(a, ROLE, g(ROLE, "ALL PRIVILEGES", S))
            grant_role(a, ROLE, DBA, default=True)
        self.assertEqual(self.result(dba_role), (ACCEPTED, []))
        self.assertEqual(self.result(lambda a: role_account(a, ROLE, g(ROLE, "ALL PRIVILEGES", S))), (ACCEPTED, []))

    def test_global_role_settings(self):
        self.assertEqual(self.result(lambda a: a["role_graph"].update(mandatory_roles="`pb59_custody_all`@`%`")),
                         (REFUSED, ["mandatory_roles is set: every account would hold those roles"]))
        self.assertEqual(self.result(lambda a: a["role_graph"].update(activate_all_roles_on_login=True)),
                         (REFUSED, ["activate_all_roles_on_login is ON"]))
        for key, value in (("mandatory_roles", None), ("activate_all_roles_on_login", "OFF")):
            with self.subTest(key=key):
                self.assertEqual(self.result(lambda a, k=key, v=value: a["role_graph"].update({k: v}))[0], UNKNOWN)

    def test_unknown_or_unbound_edges_fail_closed(self):
        ghost = "'ghost'@'%'"
        self.assertEqual(self.result(lambda a: (a["role_graph"]["edges"].append(
            {"role": ghost, "grantee": DBA, "admin": False}), a["accounts"][DBA].update(any_role=True))),
            (UNKNOWN, [f"{DBA}: holds a role that is not a bound account (rights unknown)"]))
        self.assertEqual(self.result(lambda a: role_account(a, ROLE) or a["role_graph"]["edges"].append(
            {"role": ROLE, "grantee": "'ghost'@'localhost'", "admin": False}))[0], REFUSED)
        self.assertEqual(self.result(lambda a: a.pop("role_graph")), (UNKNOWN, ["role graph not attested"]))
        self.assertEqual(self.result(lambda a: a["bindings"].pop("role"))[0], UNKNOWN)
        for bad in ({"role": ROLE}, {"role": ROLE, "grantee": WRITER, "admin": "N"}, [ROLE, WRITER], None):
            with self.subTest(bad=bad):
                self.assertEqual(self.result(lambda a, b=bad: a["role_graph"]["edges"].append(b))[0], UNKNOWN)

    def test_role_facts_must_agree_with_the_graph(self):
        self.assertEqual(self.result(lambda a: a["accounts"][DBA].update(any_role=True)),
                         (UNKNOWN, [f"{DBA}: any_role fact contradicts the role graph"]))
        def hidden(a):                  # an edge the per-account fact denies is still judged from the graph
            role_account(a, ROLE)
            grant_role(a, ROLE, WRITER)
            a["accounts"][WRITER]["any_role"] = False
        verdict, reasons = self.result(hidden)
        self.assertEqual(verdict, REFUSED)
        self.assertIn(f"{WRITER} (writer): holds role {ROLE}", reasons)
        self.assertIn(f"{WRITER}: any_role fact contradicts the role graph", reasons)
        self.assertEqual(self.result(lambda a: a["role_graph"]["default_roles"].append(
            {"account": WRITER, "role": ROLE})), (UNKNOWN, [f"{WRITER}: default role without a matching role edge"]))

    def test_role_accounts_must_be_locked_and_unproxied(self):
        def unlocked(a):
            role_account(a, ROLE)
            a["accounts"][ROLE]["locked"] = False
        self.assertEqual(self.result(unlocked), (REFUSED, [f"{ROLE}: role account not locked"]))
        def proxied(a):
            role_account(a, ROLE)
            a["accounts"][ROLE]["any_proxy"] = True
        self.assertEqual(self.result(proxied), (REFUSED, [f"{ROLE}: proxy present"]))
        definer = {"type": "procedure", "schema": "acore_characters", "name": "p", "definer": ROLE,
                   "sql_security": "DEFINER", "definition_sha256": D}
        self.assertEqual(self.result(lambda a: role_account(a, ROLE) or a["stored_objects"].append(definer))[0],
                         REFUSED)


class LockTablesExceptionTest(unittest.TestCase):
    """CS01 #80 7423123607 D1-A: exactly LOCK TABLES, schema-level, literal custody schema, writer and resolver."""

    def test_exact_exception_is_accepted_and_required_for_readiness(self):
        self.assertEqual(evaluate_both(good())["readiness"], (READY, []))
        escaped = lambda a: (a["grants"].remove(g(RES, "LOCK TABLES", S)),
                             a["grants"].append(g(RES, "LOCK TABLES", "acore\\_pb59\\_custody")))
        att = copy.deepcopy(good())
        escaped(att)
        self.assertEqual(evaluate_both(att), {"security": (ACCEPTED, []), "readiness": (READY, [])})
        for account in (WRITER, RES):
            with self.subTest(account=account):
                att = copy.deepcopy(good())
                att["grants"].remove(g(account, "LOCK TABLES", S))
                result = evaluate_both(att)
                self.assertEqual(result["security"], (ACCEPTED, []))
                self.assertEqual(result["readiness"][0], NOT_READY)

    def test_boundaries(self):
        for grant in (g(WORLD, "LOCK TABLES", S), g(UPD, "LOCK TABLES", S), g(READ, "LOCK TABLES", S),
                      g(SYS, "LOCK TABLES", S), g(WRITER, "LOCK TABLES", "acore%"), g(RES, "LOCK TABLES", "%"),
                      g(WRITER, "LOCK TABLES", "acore_pb59_custod_"), g(WRITER, "LOCK TABLES"),
                      g(WRITER, "SELECT", S), g(RES, "CREATE TEMPORARY TABLES", S),
                      g(WRITER, "LOCK TABLES", S, TABLES[0])):
            with self.subTest(grant=grant):
                self.assertEqual(changed(add(grant))[0], REFUSED)
        def grantable(a):
            a["grants"].remove(g(WRITER, "LOCK TABLES", S))
            a["grants"].append(g(WRITER, "LOCK TABLES", S, grantable=True))
        self.assertEqual(changed(grantable), (REFUSED, [f"{WRITER} (writer): GRANT OPTION",
                                                       f"{WRITER} (writer): schema-level grant on {S} reaches "
                                                       "custody"]))
        upper = lambda a: (a["grants"].remove(g(WRITER, "LOCK TABLES", S)),
                           a["grants"].append(g(WRITER, "LOCK TABLES", S.upper())))
        att = copy.deepcopy(good())
        upper(att)                                    # lctn 0: another schema, so the writer lacks the exception
        self.assertEqual(evaluate_both(att)["security"], (ACCEPTED, []))
        self.assertEqual(evaluate_both(att)["readiness"][0], NOT_READY)
        self.assertEqual(changed(lambda a: (a["profile"].update(lower_case_table_names=1), upper(a)))[0], ACCEPTED)

    def test_writer_may_not_insert_the_store_row(self):
        self.assertEqual(changed(add(g(WRITER, "INSERT", S, "pb59_custody_store"))),
                         (REFUSED, [f"{WRITER} (writer): custody privilege not allowed for this role"]))

    def test_grant_ledger_tables_are_custody(self):
        for grant in (g(WORLD, "SELECT", S, "pb59_custody_grant_set"),
                      g(RES, "INSERT", S, "pb59_custody_grant_candidate"),
                      g(WRITER, "DELETE", S, "pb59_custody_grant_set"),
                      g(WRITER, "UPDATE", S, "pb59_custody_grant_candidate")):
            with self.subTest(grant=grant):
                self.assertEqual(changed(add(grant))[0], REFUSED)
        for missing in (g(WRITER, "INSERT", S, "pb59_custody_grant_set"),
                        g(RES, "SELECT", S, "pb59_custody_grant_candidate")):
            with self.subTest(missing=missing):
                att = copy.deepcopy(good())
                att["grants"].remove(missing)
                self.assertEqual(evaluate_both(att)["readiness"][0], NOT_READY)


class BuiltinSystemTest(unittest.TestCase):
    """R6 finding: the real 8.0.46 built-ins hold data-reaching globals; exactly those are accepted, nothing more."""
    INFO, SESSION = SYSTEM[2], SYSTEM[1]

    def test_real_builtins_are_accepted(self):
        self.assertEqual(evaluate_both(good()), {"security": (ACCEPTED, []), "readiness": (READY, [])})

    def test_anything_beyond_the_builtins_is_refused(self):
        for grant in (g(SYS, "SELECT"), g(SYS, "SUPER"), g(self.SESSION, "SELECT"), g(self.INFO, "SUPER"),
                      g(self.INFO, "INSERT"), g(self.SESSION, "SET_USER_ID"), g(self.INFO, "SELECT", S),
                      g(self.SESSION, "SELECT", S, TABLES[1])):
            with self.subTest(grant=grant):
                self.assertEqual(changed(add(grant))[0], REFUSED)
        def grantable(a):
            a["grants"].remove(g(self.INFO, "SELECT"))
            a["grants"].append(g(self.INFO, "SELECT", grantable=True))
        self.assertEqual(changed(grantable)[0], REFUSED)

    def test_builtin_globals_are_not_judged_without_the_build(self):
        verdict, reasons = changed(lambda a: a["profile"].update(version="8.0.47-0ubuntu0.24.04.5"))
        self.assertEqual(verdict, UNKNOWN)
        self.assertIn(f"{self.INFO} (system): built-in grant not judged without a supported build", reasons)

    def test_only_the_builtin_definer_objects_may_run_as_a_system_account(self):
        for obj in (obj_("trigger", "sys", "extra", SYS, "DEFINER"),
                    {"type": "procedure", "schema": "acore_characters", "name": "p", "definer": self.INFO,
                     "sql_security": "DEFINER", "definition_sha256": D},
                    {"type": "event", "schema": "sys", "name": "sys_config_insert_set_user", "definer": self.SESSION,
                     "sql_security": "DEFINER", "definition_sha256": D},
                    {"type": "trigger", "schema": "acore_characters", "name": "sys_config_insert_set_user",
                     "definer": SYS, "sql_security": "DEFINER", "definition_sha256": D}):
            with self.subTest(obj=obj):
                self.assertEqual(changed(lambda a, o=obj: a["stored_objects"].append(o))[0], REFUSED)
        invoker = {"type": "procedure", "schema": "acore_characters", "name": "p", "definer": self.INFO,
                   "sql_security": "INVOKER", "definition_sha256": D}
        # An INVOKER object bridges no rights, but it is not the build's: the built-in inventory no longer matches.
        inventory = "objects defined by built-in accounts differ from the supported build's inventory"
        self.assertEqual(changed(lambda a: a["stored_objects"].append(invoker)), (UNKNOWN, [inventory]))
        verdict, reasons = changed(lambda a: a["profile"].update(version="8.4.3"))
        self.assertEqual(verdict, UNKNOWN)
        self.assertIn("trigger sys.sys_config_insert_set_user: system definer not judged without a supported build",
                      reasons)

class BuiltinExactnessTest(unittest.TestCase):
    """CS01 #68 7425977446 §1: the built-in exception covers exactly the reviewed build's facts, nothing more."""

    def test_the_observed_build_is_accepted_and_ready(self):
        self.assertEqual(evaluate_both(good()), {"security": (ACCEPTED, []), "readiness": (READY, [])})

    def test_a_missing_builtin_grant_is_unknown(self):
        verdict, reasons = changed(drop(g(SYS, "TRIGGER", "sys")))
        self.assertEqual((verdict, reasons), (UNKNOWN, ["built-in grants differ from the supported build (missing)"]))

    def test_extra_or_changed_builtin_grants_are_refused(self):
        for grant in (g(SYS, "SELECT", "sys", "sys_config", "variable"), g(SYS, "INSERT", "sys", "sys_config"),
                      g(SYS, "TRIGGER", "%"), g(SYS, "BACKUP_ADMIN"), g(self.INFO, "SELECT", "mysql", "user")):
            with self.subTest(grant=grant):
                self.assertEqual(changed(add(grant)),
                                 (REFUSED, [f"{grant['account']} (system): grant is not a built-in of the supported "
                                            "build"]))
        def moved(a):                     # same privilege, different object: one extra and one missing
            a["grants"].remove(g(SYS, "SELECT", "sys", "sys_config"))
            a["grants"].append(g(SYS, "SELECT", "sys", "version"))
        self.assertEqual(changed(moved)[0], REFUSED)

    def test_builtins_must_be_locked_unproxied_and_hold_no_role(self):
        self.assertEqual(changed(lambda a: a["accounts"][SYS].update(locked=False))[0], REFUSED)
        self.assertEqual(changed(lambda a: a["accounts"][SYS].update(any_proxy=True))[0], REFUSED)
        def holds_role(a):
            a["accounts"][SYS]["any_role"] = True
            a["role_graph"]["edges"].append({"role": DBA, "grantee": SYS, "admin": False})
        self.assertIn(f"{SYS} (system): holds role {DBA}", changed(holds_role)[1])

    def test_a_changed_builtin_definition_is_refused(self):
        def tamper(a):
            for o in a["stored_objects"]:
                if o["name"] == "sys_config_update_set_user":
                    o["definition_sha256"] = definition_digest(["BEFORE", "UPDATE", "sys", "sys_config", "ROW",
                                                                "BEGIN SET NEW.set_by = CURRENT_USER(); END"])
        self.assertEqual(changed(tamper), (REFUSED, ["trigger sys.sys_config_update_set_user: built-in definition "
                                                     "differs from the supported build"]))

    def test_the_builtin_inventory_must_be_exact(self):
        def remove(a):
            a["stored_objects"] = [o for o in a["stored_objects"] if o["name"] != "x$session"]
        def flip(a):
            for o in a["stored_objects"]:
                if o["name"] == "version":
                    o["sql_security"] = "DEFINER"
        reason = "objects defined by built-in accounts differ from the supported build's inventory"
        self.assertEqual(changed(remove), (UNKNOWN, [reason]))
        verdict, reasons = changed(flip)  # an INVOKER view turned DEFINER is a new bridge, not only a changed build
        self.assertEqual(verdict, REFUSED)
        self.assertIn("view sys.version: definer-context object as 'mysql.sys'@'localhost' is not a built-in of the "
                      "supported build", reasons)

    def test_digests_are_well_formed(self):
        bad = obj_("view", "x", "v", WORLD, "INVOKER")
        bad["definition_sha256"] = "ABC"
        self.assertEqual(changed(lambda a: a["stored_objects"].append(bad)),
                         (UNKNOWN, ["malformed stored-object fact"]))

    INFO = "'mysql.infoschema'@'localhost'"


class CharacterSchemaTest(unittest.TestCase):
    """CS01 #68 7425977446 §4: the protected-grant writer's least-privilege character grants (isolated proposal)."""

    def test_writer_needs_exactly_the_two_inserts(self):
        for table in CHARACTER_TABLES:
            with self.subTest(table=table):
                result = evaluate_both(apply(drop(g(WRITER, "INSERT", C, table))))
                self.assertEqual(result["security"], (ACCEPTED, []))
                self.assertEqual(result["readiness"][0], NOT_READY)

    def test_writer_holds_nothing_else_in_the_character_schema(self):
        for grant in (g(WRITER, "UPDATE", C, "item_instance"), g(WRITER, "DELETE", C, "character_inventory"),
                      g(WRITER, "SELECT", C, "item_instance"), g(WRITER, "INSERT", C, "mail_items"),
                      g(WRITER, "INSERT", C, "characters"), g(WRITER, "INSERT", C, "item_instance", "guid"),
                      g(WRITER, "INSERT", C), g(WRITER, "SELECT", "acore\\_characters"), g(WRITER, "INSERT", "acore%"),
                      g(WRITER, "LOCK TABLES", C), g(WRITER, "TRIGGER", C, "item_instance")):
            with self.subTest(grant=grant):
                verdict, reasons = changed(add(grant))
                self.assertEqual(verdict, REFUSED)
                self.assertTrue(any("character" in r for r in reasons), reasons)

    def test_grant_option_on_the_character_inserts_is_refused(self):
        def grantable(a):
            a["grants"].remove(g(WRITER, "INSERT", C, "item_instance"))
            a["grants"].append(g(WRITER, "INSERT", C, "item_instance", grantable=True))
        self.assertEqual(changed(grantable), (REFUSED, [f"{WRITER} (writer): GRANT OPTION"]))

    def test_operator_and_readback_may_not_write_character_tables(self):
        for account in (RES, READ):
            for grant in (g(account, "INSERT", C, "item_instance"), g(account, "UPDATE", C, "character_inventory"),
                          g(account, "DELETE", C, "item_instance"), g(account, "INSERT", "acore\\_characters")):
                with self.subTest(grant=grant):
                    self.assertEqual(changed(add(grant))[0], REFUSED)
        # Reads are justified separately (U6, clearance), so they are not judged here.
        for grant in (g(RES, "SELECT", C, "item_instance"), g(RES, "LOCK TABLES", C), g(READ, "SELECT", C)):
            with self.subTest(grant=grant):
                self.assertEqual(changed(add(grant)), (ACCEPTED, []))

    def test_world_and_updater_are_not_judged_on_character_writes(self):
        self.assertEqual(changed(add(g(WORLD, "INSERT", C, "mail_items"))), (ACCEPTED, []))

    def test_the_character_schema_must_be_attested_and_distinct(self):
        reason = "character schema not attested as a literal name"
        for value in (None, "", "acore_%", 7, "a b"):
            with self.subTest(value=value):
                self.assertEqual(changed(lambda a, v=value: a.update(character_schema=v)), (UNKNOWN, [reason]))
        self.assertEqual(changed(lambda a: a.pop("character_schema")), (UNKNOWN, [reason]))
        verdict, reasons = changed(lambda a: a.update(character_schema=S))
        self.assertEqual(verdict, REFUSED)
        self.assertIn("character schema is the custody schema", reasons)

    def test_case_rules_follow_lower_case_table_names(self):
        upper = g(WRITER, "UPDATE", C.upper(), "item_instance")
        self.assertEqual(changed(add(upper))[0], ACCEPTED)        # another schema when names are case-sensitive
        def folded(a):
            a["profile"]["lower_case_table_names"] = 1
            a["grants"].append(upper)
        self.assertEqual(changed(folded)[0], REFUSED)


def apply(mutate):
    att = copy.deepcopy(good())
    mutate(att)
    return att


if __name__ == "__main__":
    unittest.main()
