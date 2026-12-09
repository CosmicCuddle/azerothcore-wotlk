"""Check the rendered fixture's separation of roles and operations."""

import re
import unittest

from render_fixture import OPERATIONS, render


class FixtureDefinition(unittest.TestCase):
    def setUp(self):
        self.sql = render()

    def test_only_fixture_tables_and_fixed_operations(self):
        self.assertEqual(set(re.findall(r"CREATE TABLE (\w+)", self.sql)),
                         {"e4_fence", "e4_proof", "e4_permit", "e4_effect"})
        self.assertNotRegex(self.sql, r"@(?:DEFINER|OPERATION|PURPOSE|WORKER)@")
        self.assertNotRegex(self.sql, r"(?m)^\s*(DROP|TRUNCATE|ALTER|DELETE)\b")
        self.assertNotIn("pb59_custody_", self.sql)

    def test_workers_receive_only_their_own_execute_grant(self):
        grants = re.findall(r"(?ms)^GRANT (.+?);", self.sql)
        for operation, _, definer, worker in OPERATIONS:
            with self.subTest(worker=worker):
                self.assertEqual([grant for grant in grants if grant.endswith(f"TO '{worker}'")],
                                 [f"EXECUTE ON PROCEDURE pb59_e4_fixture.{operation} TO '{worker}'"])
                self.assertIn(f"CREATE USER '{definer}'@'localhost' ACCOUNT LOCK;", self.sql)

    def test_issuer_cannot_consume_permits_or_record_effects(self):
        grants = re.findall(r"(?ms)^GRANT (.+?);", self.sql)
        issuer = [grant for grant in grants if grant.endswith("TO 'pb59_e4_issuer'")]
        self.assertEqual(len(issuer), 2)
        self.assertTrue(issuer[0].startswith("INSERT (permit_id, ledger_instance, approval_id,"))
        self.assertNotIn("consumed", issuer[0])
        self.assertNotIn("e4_effect", "\n".join(issuer))
        self.assertNotIn("EXECUTE", "\n".join(issuer))

    def test_both_bodies_keep_the_physical_and_atomic_guards(self):
        for operation, purpose, _, _ in OPERATIONS:
            with self.subTest(operation=operation):
                start = self.sql.index(f"PROCEDURE {operation}(IN p_permit VARBINARY(64))")
                body = self.sql[start:self.sql.index("END//", start)]
                self.assertIn("OCTET_LENGTH(p_permit) != 32", body)
                self.assertIn(f"purpose = {purpose} AND consumed = FALSE", body)
                self.assertIn("tx.EVENT_ID = v_event AND tx.END_EVENT_ID IS NULL", body)
                self.assertIn("tx.STATE = 'ACTIVE' AND tx.ACCESS_MODE = 'READ WRITE'", body)
                self.assertIn("tx.AUTOCOMMIT = 'NO'", body)
                self.assertIn("NOT (v_thread <=> PS_CURRENT_THREAD_ID())", body)
                self.assertIn("fence_token = v_fence", body)
                self.assertIn("materialization = v_materialization", body)
                self.assertIn("ROLLBACK;", body)
                self.assertNotRegex(body, r"\bCOMMIT\b")
                self.assertLess(body.index("SET consumed = TRUE"), body.index("INSERT INTO pb59_e4_fixture.e4_effect"))
                self.assertEqual(body.count("ROW_COUNT() != 1"), 2)

    def test_current_observation_is_required_before_either_mutation(self):
        for operation, _, definer, _ in OPERATIONS:
            with self.subTest(operation=operation):
                start = self.sql.index(f"PROCEDURE {operation}(IN p_permit VARBINARY(64))")
                body = self.sql[start:self.sql.index("SET consumed = TRUE", start)]
                self.assertIn("AND worker.INSTRUMENTED = 'YES'", body)
                self.assertIn("WHERE NAME = 'transaction' AND ENABLED = 'YES'", body)
                self.assertIn("('global_instrumentation', 'thread_instrumentation', 'events_transactions_current')",
                              body)
                for table, columns in (("setup_consumers", "NAME, ENABLED"),
                                       ("setup_instruments", "NAME, ENABLED"),
                                       ("threads", "THREAD_ID, INSTRUMENTED")):
                    self.assertIn(f"GRANT SELECT ({columns}) ON performance_schema.{table} "
                                  f"TO '{definer}'@'localhost';", self.sql)

    def test_clock_read_restores_the_session_zone(self):
        for operation, _, _, _ in OPERATIONS:
            with self.subTest(operation=operation):
                start = self.sql.index(f"PROCEDURE {operation}(IN p_permit VARBINARY(64))")
                body = self.sql[start:self.sql.index("END//", start)]
                utc = body.index("SET SESSION time_zone = '+00:00';")
                expire = body.index("IF v_expires <= v_now")
                restore = "SET SESSION time_zone = v_original_zone;"
                self.assertIn("SET v_original_zone = @@SESSION.time_zone;", body[:utc])
                self.assertIn(f"{restore}\n            END IF;\n            RESIGNAL;", body[:utc])
                self.assertIn(f"SET v_now = SYSDATE(6);\n        {restore}", body[utc:expire])


if __name__ == "__main__":
    unittest.main()
