"""Adversarial cases for grant_isolation_policy.py (CS01 #80 7282155414, 7308591977). Pure; no database."""
import copy
import unittest

from grant_isolation_policy import (ACCEPTED, ACTIVE, CLEARANCE_COLUMNS, CUSTODY_SCHEMA, NOT_READY, READY, REFUSED,
                                    TABLES, UNKNOWN, evaluate_security, schema_pattern_matches)
from grant_isolation_policy import evaluate as evaluate_both

evaluate = evaluate_security

WORLD, UPD, WRITER, RES, READ, DBA = ("'acore'@'localhost'", "'acupdater'@'localhost'", "'pb59writer'@'localhost'",
                                      "'pb59resolver'@'localhost'", "'agreadback'@'localhost'", "'root'@'localhost'")
SYS = "'mysql.sys'@'localhost'"
SYSTEM = (SYS, "'mysql.session'@'localhost'", "'mysql.infoschema'@'localhost'")
VERSION = "8.0.46-0ubuntu0.24.04.5"
S = CUSTODY_SCHEMA


def g(account, privilege, schema="", table="", column="", grantable=False):
    return {"account": account, "privilege": privilege, "schema": schema, "table": table, "column": column,
            "grantable": grantable}


def good():
    grants = [g(a, "USAGE") for a in (WORLD, UPD, WRITER, RES, READ)]
    for priv in ("SELECT", "INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "INDEX", "LOCK TABLES"):
        grants += [g(WORLD, priv, "acore\\_characters"), g(UPD, priv, "acore\\_characters"),
                   g(UPD, priv, "acore\\_world")]
    grants += [g(WRITER, p, S, t) for t in TABLES for p in ("SELECT", "INSERT")]
    grants += [g(WRITER, "UPDATE", S, "pb59_custody_store", "last_generation")]
    grants += [g(RES, "SELECT", S, t) for t in TABLES]
    grants += [g(RES, "UPDATE", S, "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS]
    grants += [g(RES, "DELETE", S, t) for t in ACTIVE]
    grants += [g(READ, "SELECT", "acore_characters", t) for t in ("character_inventory", "item_instance",
                                                                   "character_gifts")]
    grants += [g(DBA, "ALL PRIVILEGES", grantable=True), g(SYS, "SELECT", "sys", "sys_config")]
    bindings = {"world": [WORLD], "updater": [UPD], "writer": [WRITER], "resolver": [RES], "readback": [READ],
                "dba": [DBA], "system": list(SYSTEM)}
    accounts = {a: {"any_role": False, "any_proxy": False, "locked": a in SYSTEM}
                for a in (WORLD, UPD, WRITER, RES, READ, DBA) + SYSTEM}
    objects = [{"type": "view", "schema": "sys", "name": "version", "definer": SYS, "sql_security": "INVOKER"},
               {"type": "procedure", "schema": "sys", "name": "ps_setup_show_enabled", "definer": SYS,
                "sql_security": "DEFINER"}]
    return {"profile": {"flavor": "mysql", "version": VERSION, "partial_revokes": False, "lower_case_table_names": 0},
            "bindings": bindings, "accounts": accounts, "grants": grants, "stored_objects": objects}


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
            a["grants"].extend([g(w2, "USAGE")] + [g(w2, p, S, t) for t in TABLES for p in ("SELECT", "INSERT")] +
                               [g(w2, "UPDATE", S, "pb59_custody_store", "last_generation")])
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
        self.assertEqual(changed(grantable), (REFUSED, [f"{WRITER}: GRANT OPTION"]))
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
                      [g(WRITER, "INSERT", S, t) for t in TABLES] +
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
        self.assertEqual(self.verdict(add(g(SYS, "SYSTEM_VARIABLES_ADMIN"))), ACCEPTED)  # admin, locked
        self.assertEqual(self.verdict(add(g(DBA, "DELETE", S, TABLES[1]))), ACCEPTED)

    def test_role_proxy_lock_and_duplicates(self):
        self.assertEqual(self.verdict(lambda a: a["accounts"][WRITER].update(any_role=True)), REFUSED)
        self.assertEqual(self.verdict(lambda a: a["accounts"][WORLD].update(any_proxy=True)), REFUSED)
        self.assertEqual(self.verdict(lambda a: a["accounts"][SYS].update(locked=False)), REFUSED)
        self.assertEqual(self.verdict(add(g(WRITER, "SELECT", S, TABLES[0]))), REFUSED)

    # (3) definer-context stored objects
    def test_definer_objects_that_bridge_custody_are_refused(self):
        for obj in ({"type": "procedure", "schema": "acore_characters", "name": "p", "definer": WRITER,
                     "sql_security": "DEFINER"},
                    {"type": "view", "schema": "acore_characters", "name": "v", "definer": RES,
                     "sql_security": "DEFINER"},
                    {"type": "trigger", "schema": "acore_characters", "name": "t", "definer": RES,
                     "sql_security": "INVOKER"},                                   # triggers always definer
                    {"type": "event", "schema": "acore_characters", "name": "e", "definer": DBA,
                     "sql_security": "INVOKER"},
                    {"type": "function", "schema": "x", "name": "f", "definer": "'gone'@'localhost'",
                     "sql_security": "DEFINER"}):
            with self.subTest(obj=obj):
                self.assertEqual(self.verdict(lambda a, o=obj: a["stored_objects"].append(o)), REFUSED)
        harmless = [{"type": "procedure", "schema": "acore_characters", "name": "p", "definer": WRITER,
                     "sql_security": "INVOKER"},
                    {"type": "trigger", "schema": "acore_characters", "name": "t", "definer": WORLD,
                     "sql_security": "DEFINER"}]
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
                 "sql_security": "DEFINER"}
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
        bad_definer = {"type": "view", "schema": "s", "name": "v", "definer": [WRITER], "sql_security": "DEFINER"}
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
        self.assertEqual(changed(drop_session),
                         (UNKNOWN, ["system account inventory differs from the supported build's built-in accounts"]))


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

if __name__ == "__main__":
    unittest.main()
