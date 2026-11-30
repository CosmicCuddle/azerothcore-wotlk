"""Negative and positive cases for grant_isolation_policy.py. Pure; no database."""
import unittest

from grant_isolation_policy import (ACTIVE, CLEARANCE_COLUMNS, CUSTODY_SCHEMA, TABLES, AccountFacts, Grant,
                                    evaluate)

WORLD, UPD, WRITER, RES, READ, DBA = ("'acore'@'localhost'", "'acupdater'@'localhost'", "'pb59writer'@'localhost'",
                                      "'pb59resolver'@'localhost'", "'agreadback'@'localhost'", "'root'@'localhost'")
S = CUSTODY_SCHEMA


def accounts(**over):
    base = {WORLD: AccountFacts("world", False, False), UPD: AccountFacts("updater", False, False),
            WRITER: AccountFacts("writer", False, False), RES: AccountFacts("resolver", False, False),
            READ: AccountFacts("readback", False, False), DBA: AccountFacts("dba", False, False)}
    base.update(over)
    return base


def good_grants():
    g = [Grant(a, "USAGE") for a in (WORLD, UPD, WRITER, RES, READ)]
    # Stock AzerothCore: ALL on the game schemas for world and updater. Fine: the custody schema is separate.
    for priv in ("SELECT", "INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "INDEX", "LOCK TABLES"):
        g += [Grant(WORLD, priv, "acore_characters"), Grant(UPD, priv, "acore_characters"),
              Grant(UPD, priv, "acore_world")]
    g += [Grant(WRITER, p, S, t) for t in TABLES for p in ("SELECT", "INSERT")]
    g += [Grant(WRITER, "UPDATE", S, "pb59_custody_store", "last_generation")]
    g += [Grant(RES, "SELECT", S, t) for t in TABLES]
    g += [Grant(RES, "UPDATE", S, "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS]
    g += [Grant(RES, "DELETE", S, t) for t in ACTIVE]
    g += [Grant(READ, "SELECT", "acore_characters", t) for t in ("character_inventory", "item_instance",
                                                                    "character_gifts")]
    g += [Grant(DBA, "ALL PRIVILEGES", grantable=True)]
    return g


class GrantIsolationTest(unittest.TestCase):
    def violations(self, extra=(), drop=(), acc=None):
        grants = [g for g in good_grants() if g not in drop] + list(extra)
        return evaluate(acc or accounts(), grants)

    def test_minimum_separated_roles_hold(self):
        self.assertEqual(self.violations(), [])

    def test_ordinary_world_gm_and_module_paths_cannot_touch_custody(self):
        for g in (Grant(WORLD, "DELETE", S, "pb59_custody_active_owner"), Grant(WORLD, "UPDATE", S),
                  Grant(WORLD, "SELECT", S, "pb59_custody_attempt"),      # even reads: no world path needs them
                  Grant(WORLD, "ALL PRIVILEGES"), Grant(WORLD, "DELETE"), Grant(WORLD, "DROP"),
                  Grant(WORLD, "UPDATE", S, "pb59_custody_attempt", "cleared_at")):
            with self.subTest(g=g):
                self.assertTrue(self.violations([g]))

    def test_updater_cannot_alter_or_drop_custody(self):
        for g in (Grant(UPD, "DROP", S), Grant(UPD, "ALTER", S, "pb59_custody_attempt"),
                  Grant(UPD, "CREATE", S), Grant(UPD, "DELETE", S, "pb59_custody_active_item"),
                  Grant(UPD, "ALTER"), Grant(UPD, "SUPER")):
            with self.subTest(g=g):
                self.assertTrue(self.violations([g]))

    def test_writer_is_insert_only(self):
        for g in (Grant(WRITER, "DELETE", S, "pb59_custody_active_owner"),
                  Grant(WRITER, "UPDATE", S, "pb59_custody_attempt"),
                  Grant(WRITER, "UPDATE", S, "pb59_custody_attempt", "cleared_at"),
                  Grant(WRITER, "UPDATE", S, "pb59_custody_store", "restore_epoch"),
                  Grant(WRITER, "UPDATE", S, "pb59_custody_store"),
                  Grant(WRITER, "INSERT", S),                                   # schema-level
                  Grant(WRITER, "SELECT", S, "unrelated_table"),
                  Grant(WRITER, "ALTER", S, "pb59_custody_attempt"),
                  Grant(WRITER, "SELECT", "acore_characters", "characters")):   # outside custody: not judged here
            with self.subTest(g=g):
                found = self.violations([g])
                if g.schema == "acore_characters":
                    self.assertEqual(found, [])     # the policy only constrains the custody schema
                else:
                    self.assertTrue(found)

    def test_resolver_is_clearance_only(self):
        for g in (Grant(RES, "INSERT", S, "pb59_custody_attempt"), Grant(RES, "DELETE", S, "pb59_custody_attempt"),
                  Grant(RES, "UPDATE", S, "pb59_custody_attempt", "owner_guid"),
                  Grant(RES, "UPDATE", S, "pb59_custody_store", "last_generation"),
                  Grant(RES, "DELETE", S, "pb59_custody_member")):
            with self.subTest(g=g):
                self.assertTrue(self.violations([g]))

    def test_grant_option_roles_proxies_and_globals(self):
        self.assertTrue(self.violations([Grant(WRITER, "SELECT", S, TABLES[0], grantable=True)],
                                        drop=[Grant(WRITER, "SELECT", S, TABLES[0])]))
        self.assertTrue(self.violations(acc=accounts(**{WRITER: AccountFacts("writer", True, False)})))
        self.assertTrue(self.violations(acc=accounts(**{WORLD: AccountFacts("world", False, True)})))
        self.assertTrue(self.violations([Grant(READ, "SELECT")]))       # global SELECT reaches custody tables
        self.assertTrue(self.violations([Grant(RES, "PROCESS")]))

    def test_role_mapping_errors(self):
        self.assertTrue(self.violations([Grant("'ghost'@'localhost'", "USAGE")]))     # unattested account
        self.assertTrue(self.violations(acc=accounts(**{"'w2'@'localhost'": AccountFacts("writer", False, False)})))
        self.assertTrue(self.violations(acc=accounts(**{WRITER: AccountFacts("superuser", False, False)})))
        self.assertEqual(evaluate({}, []), ["no account facts: policy unknown"])
        # Each case below is otherwise clean, so only the mapping rule can report it.
        w2 = "'pb59writer2'@'localhost'"
        two = [Grant(w2, "USAGE")] + [Grant(w2, p, S, t) for t in TABLES for p in ("SELECT", "INSERT")]
        self.assertEqual(self.violations(two, acc=accounts(**{w2: AccountFacts("writer", False, False)})),
                         ["more than one writer account"])
        odd = "'odd'@'localhost'"
        self.assertEqual(self.violations([Grant(odd, "USAGE")], acc=accounts(**{odd: AccountFacts("superuser", False,
                                                                                                  False)})),
                         [f"{odd}: unknown role"])

    def test_missing_required_writer_privilege_is_reported(self):
        self.assertTrue(self.violations(drop=[Grant(WRITER, "INSERT", S, "pb59_custody_member")]))
        self.assertTrue(self.violations(drop=[Grant(RES, "SELECT", S, "pb59_custody_attempt")]))

    def test_duplicate_fact_is_reported(self):
        self.assertTrue(self.violations([Grant(WRITER, "SELECT", S, TABLES[0])]))

    def test_dba_may_hold_globals_but_is_not_a_service(self):
        self.assertEqual(self.violations([Grant(DBA, "DELETE", S, TABLES[1])]), [])


if __name__ == "__main__":
    unittest.main()
