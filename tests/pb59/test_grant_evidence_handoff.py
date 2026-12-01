"""Trusted current-startup handoff (CS01 #80 7315402908). Pure; no database."""
import copy
import subprocess
import sys
import unittest
from pathlib import Path

import grant_evidence_handoff as handoff
import grant_evidence_record as rec
import grant_evidence_vectors as vec
from grant_evidence_handoff import Challenge, Delivery, Rejected
from test_grant_isolation_policy import READ, RES, WRITER, g, good

CHECKER = rec.load_checker()
BINDING, OBSERVED, COLLECTED = vec.BINDING, vec.OBSERVED, vec.COLLECTED


def issue(**observed_over):
    return Challenge.issue(binding=BINDING, observed=dict(OBSERVED, **observed_over))


def run(attestation=None, challenge=None, checker=CHECKER):
    challenge = challenge or issue()
    att = good() if attestation is None else attestation
    return challenge, handoff.audit(challenge.request(), att, checker, collected_at=COLLECTED)


class HappyPathTest(unittest.TestCase):
    def test_one_challenge_one_delivery_one_record(self):
        challenge, delivery = run()
        record = challenge.accept(delivery)
        self.assertEqual((record["security"], record["readiness"]), ("ACCEPTED", "READY"))
        self.assertEqual(record["startup_nonce"], challenge.nonce)
        self.assertEqual(record["checker_blob"], CHECKER.blob)
        self.assertEqual(set(record), set(rec.FIELDS))

    def test_refused_facts_are_delivered_as_refused(self):
        att = good()
        att["grants"].append(g(READ, "SELECT"))
        challenge, delivery = run(att)
        self.assertEqual(challenge.accept(delivery)["security"], "REFUSED")

    def test_nonces_are_random_per_startup(self):
        self.assertNotEqual(issue().nonce, issue().nonce)

    def test_expectation_comes_from_the_challenge(self):
        challenge = issue()
        e = challenge.expectation(checker_blob=CHECKER.blob, custody_schema="acore_pb59_custody", now=COLLECTED)
        self.assertEqual((e["startup_nonce"], e["principal"], e["active_role_none"], e["max_age_seconds"]),
                         (challenge.nonce, WRITER, True, 900))


class ReplayAndChallengeTest(unittest.TestCase):
    def test_accept_is_single_use(self):
        challenge, delivery = run()
        challenge.accept(delivery)
        with self.assertRaisesRegex(Rejected, "already consumed"):
            challenge.accept(delivery)

    def test_a_failed_accept_also_consumes(self):
        challenge, delivery = run()
        with self.assertRaises(Rejected):
            challenge.accept(Delivery(challenge.nonce, delivery.record_bytes + b" "))
        with self.assertRaisesRegex(Rejected, "already consumed"):
            challenge.accept(delivery)

    def test_one_request_and_one_seal_per_challenge(self):
        challenge = issue()
        request = challenge.request()
        with self.assertRaisesRegex(Rejected, "already issued"):
            challenge.request()
        handoff.audit(request, good(), CHECKER, collected_at=COLLECTED)
        with self.assertRaisesRegex(Rejected, "seal refused"):
            handoff.audit(request, good(), CHECKER, collected_at=COLLECTED)

    def test_delivery_for_another_challenge_is_rejected(self):
        first, delivery = run()
        second, _ = run()
        with self.assertRaisesRegex(Rejected, "not for this challenge"):
            second.accept(delivery)

    def test_replaying_an_old_delivery_into_a_new_startup(self):
        _, old = run()
        fresh = issue()
        handoff.audit(fresh.request(), good(), CHECKER, collected_at=COLLECTED)
        with self.assertRaisesRegex(Rejected, "not for this challenge"):
            fresh.accept(old)

    def test_a_request_cannot_seal_into_another_challenge(self):
        a, b = issue(), issue()
        request = a.request()
        with self.assertRaisesRegex(Rejected, "seal refused"):
            b._seal(request, b"{}")

    def test_unsealed_challenge_accepts_nothing(self):
        challenge = issue()
        forged = Delivery(challenge.nonce, handoff._canonical({"format": 2}))
        with self.assertRaisesRegex(Rejected, "sealed record"):
            challenge.accept(forged)

    def test_invalid_challenges_are_refused(self):
        for kwargs in ({"binding": {}, "observed": OBSERVED}, {"binding": BINDING, "observed": {}},
                       {"binding": BINDING, "observed": OBSERVED, "nonce": "0" * 32},
                       {"binding": BINDING, "observed": OBSERVED, "nonce": "ABC"},
                       {"binding": dict(BINDING, extra=1), "observed": OBSERVED}):
            with self.subTest(kwargs=list(kwargs)), self.assertRaises(Rejected):
                Challenge.issue(**kwargs)


class MutationTest(unittest.TestCase):
    def test_mutated_delivery_bytes_are_rejected(self):
        challenge, delivery = run()
        tampered = delivery.record_bytes.replace(b'"REFUSED"', b'"ACCEPTED"').replace(b'"READY"', b'"NOT_READY"')
        self.assertNotEqual(tampered, delivery.record_bytes)
        with self.assertRaisesRegex(Rejected, "sealed record"):
            challenge.accept(Delivery(challenge.nonce, tampered))

    def test_forged_refused_to_accepted_is_rejected(self):
        att = good()
        att["grants"].append(g(READ, "SELECT"))
        challenge, delivery = run(att)
        forged = delivery.record_bytes.replace(b'"REFUSED"', b'"ACCEPTED"')
        with self.assertRaisesRegex(Rejected, "sealed record"):
            challenge.accept(Delivery(challenge.nonce, forged))

    def test_delivery_is_immutable(self):
        _, delivery = run()
        with self.assertRaises(AttributeError):
            delivery.record_bytes = b"{}"
        with self.assertRaises(AttributeError):
            delivery.nonce = "0" * 32

    def test_attestation_mutated_after_freeze_cannot_change_the_verdict(self):
        """The audit evaluates a copy parsed from frozen bytes, so a caller mutating its dict mid-audit can't
        reach the verdict or the digest. Simulated by a checker whose evaluate mutates the caller's object."""
        att = good()
        att["grants"].append(g(READ, "SELECT"))
        original = copy.deepcopy(att)

        class Hostile:
            def __init__(self, inner):
                self.blob, self.module = inner.blob, self

            def __getattr__(self, name):
                return getattr(CHECKER.module, name)

            def evaluate(self, facts):
                att["grants"].clear()                          # caller's dict mutated mid-audit
                return CHECKER.module.evaluate(facts)

        hostile = rec.Checker(CHECKER.blob, Hostile(CHECKER))
        challenge, delivery = run(att, checker=hostile)
        record = challenge.accept(delivery)
        self.assertEqual(record["security"], "REFUSED")
        self.assertEqual(record["attestation_digest"], rec.attestation_digest(original))

    def test_only_an_issued_request_can_run_an_audit(self):
        challenge = issue()
        for fake in (None, challenge, {"nonce": challenge.nonce}, challenge.nonce):
            with self.subTest(fake=type(fake).__name__), self.assertRaisesRegex(Rejected, "not an audit request"):
                handoff.audit(fake, good(), CHECKER, collected_at=COLLECTED)

    def test_non_json_attestation_is_rejected(self):
        att = good()
        att["extra"] = {1, 2}
        with self.assertRaisesRegex(Rejected, "plain JSON"):
            run(att)


class ContextTest(unittest.TestCase):
    def test_attested_profile_must_equal_the_observed_connection(self):
        for over in ({"lower_case_table_names": 1}, {"version": "8.0.47-0ubuntu0.24.04.5"},
                     {"product": "mariadb"}, {"partial_revokes": True}):
            with self.subTest(over=over), self.assertRaisesRegex(Rejected, "observed connection"):
                run(challenge=issue(**over))

    def test_consistent_lctn_1_is_delivered(self):
        att = good()
        att["profile"]["lower_case_table_names"] = 1
        challenge, delivery = run(att, challenge=issue(lower_case_table_names=1))
        self.assertEqual(challenge.accept(delivery)["lower_case_table_names"], 1)

    def test_principal_must_be_the_attested_writer(self):
        for user in (RES, READ, "'pb59writer'@'127.0.0.1'", "pb59writer@localhost"):
            with self.subTest(user=user), self.assertRaisesRegex(Rejected, "record fields invalid"):
                run(challenge=issue(current_user=user))

    def test_active_role_is_rejected(self):
        with self.assertRaisesRegex(Rejected, "active role"):
            run(challenge=issue(current_role="r_custody"))

    def test_unknown_or_incomplete_facts_are_never_delivered(self):
        for mutate in (lambda a: a.pop("stored_objects"), lambda a: a.pop("grants"),
                       lambda a: a["profile"].update(version="8.0.46-0ubuntu0.24.04.5"),   # unchanged: control
                       lambda a: a["accounts"].pop(WRITER)):
            att = good()
            mutate(att)
            with self.subTest(mutate=mutate):
                if att == good():
                    run(att)                                   # the control is delivered
                    continue
                with self.assertRaisesRegex(Rejected, "incomplete or unknown"):
                    run(att)

    def test_accept_rechecks_the_challenge_binding(self):
        challenge, delivery = run()
        challenge._observed["server_uuid"] = "3f2b9c1e-5a7d-11f0-9c2e-0242ac120003"   # binding drift after audit
        with self.assertRaisesRegex(Rejected, "binding differs"):
            challenge.accept(delivery)

    def test_rejection_messages_never_echo_input(self):
        secret = "SECRET-7f3a"
        for over in ({"current_user": "'" + secret + "'@'localhost'"}, {"version": secret}):
            with self.subTest(over=over):
                try:
                    run(challenge=issue(**over))
                except Rejected as error:
                    self.assertNotIn(secret, str(error))


class VectorsTest(unittest.TestCase):
    def test_committed_vectors_are_current(self):
        here = Path(__file__).resolve().parent
        result = subprocess.run([sys.executable, "-B", str(here / "grant_evidence_vectors.py"), "--check"],
                                capture_output=True, text=True, cwd=here)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_vectors_cover_each_decision(self):
        decisions = {v["decision"] for v in vec.vectors()["vectors"]}
        self.assertEqual(decisions, {"Accepted", "Refused", "Unverified"})


if __name__ == "__main__":
    unittest.main()
