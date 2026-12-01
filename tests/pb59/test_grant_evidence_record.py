"""grant_evidence_record.py, format 2: the checker-side half of the handoff (CS01 #80 7313543529). Pure."""
import copy
import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

import grant_evidence_record as rec
from test_grant_isolation_policy import READ, RES, WRITER, g, good

CHECKER = rec.load_checker()
NONCE = "8c1f0e2d3b4a59687766554433221100"
BIND = {"installation": 7, "realm": 1, "restore_epoch": "0" * 30 + "2a",
        "server_uuid": "3f2b9c1e-5a7d-11f0-9c2e-0242ac120002",
        "endpoint": "/srv/pb59/pb59-mysql.T8oQnhz59g/run/mysqld.sock", "character_schema": "acore_characters",
        "principal": WRITER, "startup_nonce": NONCE, "collected_at": 1_764_590_340}


def emit(mutate=lambda a: None, checker=CHECKER, **over):
    att = copy.deepcopy(good())
    mutate(att)
    return rec.emit(att, checker, **dict(BIND, **over))


class EmitterTest(unittest.TestCase):
    def test_accepted_ready_record_has_exactly_the_cpp_fields(self):
        r = emit()
        self.assertEqual(tuple(r), rec.FIELDS)
        self.assertEqual((r["format"], r["security"], r["readiness"]), (2, "ACCEPTED", "READY"))
        self.assertEqual((r["product"], r["version"]), ("mysql", "8.0.46-0ubuntu0.24.04.5"))
        self.assertEqual((r["partial_revokes"], r["lower_case_table_names"]), (False, 0))
        self.assertEqual((r["principal"], r["startup_nonce"]), (WRITER, NONCE))
        self.assertEqual(r["custody_schema"], CHECKER.module.CUSTODY_SCHEMA)

    def test_checker_blob_is_the_git_blob_of_the_checker_file(self):
        path = rec.DEFAULT_CHECKER
        expected = subprocess.run(["git", "hash-object", str(path)], capture_output=True, text=True,
                                  check=True, cwd=path.parent).stdout.strip()
        self.assertEqual(emit()["checker_blob"], expected)

    def test_verdicts_come_only_from_the_checker(self):
        refused = emit(lambda a: a["grants"].append(g(READ, "SELECT")))
        self.assertEqual((refused["security"], refused["readiness"]), ("REFUSED", "NOT_READY"))
        unknown = emit(lambda a: a.pop("stored_objects"))
        self.assertEqual((unknown["security"], unknown["readiness"]), ("UNKNOWN", "UNKNOWN"))
        locked = emit(lambda a: a["accounts"][WRITER].update(locked=True))
        self.assertEqual((locked["security"], locked["readiness"]), ("ACCEPTED", "NOT_READY"))
        resolver = emit(lambda a: a["accounts"][RES].update(locked=True))
        self.assertEqual((resolver["security"], resolver["readiness"]), ("ACCEPTED", "READY"))

    def test_invalid_binding_fields_emit_nothing(self):
        for over in ({"installation": 0}, {"installation": 2 ** 64}, {"installation": True}, {"realm": 0},
                     {"realm": 256}, {"realm": "1"}, {"restore_epoch": "0" * 32}, {"restore_epoch": "2A" * 16},
                     {"restore_epoch": "2a"}, {"server_uuid": "3F2B9C1E-5A7D-11F0-9C2E-0242AC120002"},
                     {"server_uuid": "x"}, {"endpoint": "run/mysqld.sock"}, {"endpoint": "/srv/../x.sock"},
                     {"endpoint": "/srv/"}, {"endpoint": "/srv//x"}, {"endpoint": "/" + "a" * 107},
                     {"endpoint": "/srv/my sock"}, {"character_schema": "acore%"},
                     {"character_schema": CHECKER.module.CUSTODY_SCHEMA}, {"character_schema": ["x"]},
                     {"collected_at": 0}, {"collected_at": 1.5}):
            with self.subTest(over=over):
                self.assertIsNone(emit(**over))

    def test_invalid_profile_identity_emits_nothing(self):
        for mutate in (lambda a: a.pop("profile"), lambda a: a["profile"].update(version=["8"]),
                       lambda a: a["profile"].update(version="8.0.46 x"), lambda a: a["profile"].pop("version"),
                       lambda a: a["profile"].update(flavor=""), lambda a: a.pop("bindings")):
            with self.subTest(mutate=mutate):
                self.assertIsNone(emit(mutate))
        self.assertIsNone(rec.emit(None, CHECKER, **BIND))
        self.assertIsNone(rec.emit([], CHECKER, **BIND))
        self.assertIsNone(rec.emit(good(), None, **BIND))
        self.assertIsNone(rec.emit(good(), CHECKER.module, **BIND))   # a bare module is not an identified checker


class ProfileAndContextTest(unittest.TestCase):
    """Profile and principal are bound into the record; unsupported or inconsistent ones emit nothing."""

    def test_lower_case_table_names_is_carried(self):
        for lctn in (0, 1, 2):
            with self.subTest(lctn=lctn):
                r = emit(lambda a, v=lctn: a["profile"].update(lower_case_table_names=v))
                self.assertEqual(r["lower_case_table_names"], lctn)
                self.assertEqual(r["security"], "ACCEPTED")

    def test_unsupported_profile_emits_nothing(self):
        for change in ({"partial_revokes": True}, {"partial_revokes": None}, {"partial_revokes": 0},
                       {"lower_case_table_names": 3}, {"lower_case_table_names": -1},
                       {"lower_case_table_names": True}, {"lower_case_table_names": "0"}):
            with self.subTest(change=change):
                self.assertIsNone(emit(lambda a, c=change: a["profile"].update(c)))

    def test_principal_must_be_the_single_bound_writer(self):
        for principal in (RES, READ, "pb59writer@localhost", "'pb59writer'@'%'", "'pb59writer'@'LOCALHOST'",
                          "''@'localhost'", None, [WRITER]):
            with self.subTest(principal=principal):
                self.assertIsNone(emit(principal=principal))
        self.assertIsNone(emit(lambda a: a["bindings"].update(writer=[])))
        self.assertIsNone(emit(lambda a: a["bindings"].update(writer=[WRITER, WRITER])))
        # A non-normalized writer binding is not rescued by passing the same string as the principal.
        self.assertIsNone(emit(lambda a: a["bindings"].update(writer=["pb59writer@localhost"]),
                               principal="pb59writer@localhost"))

    def test_startup_nonce_is_bound(self):
        other = emit(startup_nonce="ffffffffffffffffffffffffffffffff")
        self.assertNotEqual(other["startup_nonce"], emit()["startup_nonce"])
        for nonce in ("0" * 32, NONCE.upper(), NONCE[:-1], NONCE + "0", None, 7):
            with self.subTest(nonce=nonce):
                self.assertIsNone(emit(startup_nonce=nonce))


class DigestTest(unittest.TestCase):
    def test_digest_is_sha256_of_canonical_json(self):
        att = good()
        canonical = json.dumps(att, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()
        self.assertEqual(emit()["attestation_digest"], hashlib.sha256(canonical).hexdigest())

    def test_digest_changes_with_any_fact_and_not_with_key_order(self):
        base = emit()["attestation_digest"]
        self.assertNotEqual(emit(lambda a: a["grants"].append(g(WRITER, "USAGE")))["attestation_digest"], base)
        self.assertNotEqual(emit(lambda a: a["profile"].update(lower_case_table_names=1))["attestation_digest"],
                            base)
        reordered = dict(reversed(list(good().items())))
        self.assertEqual(rec.emit(reordered, CHECKER, **BIND)["attestation_digest"], base)

    def test_non_json_attestation_emits_nothing(self):
        self.assertIsNone(emit(lambda a: a.update(extra={1, 2})))
        self.assertIsNone(emit(lambda a: a.update(extra=float("nan"))))


class CheckerBytesTest(unittest.TestCase):
    """CS01: a blob computed after import could name code that never ran. The emitter hashes what it executes."""

    def test_file_replaced_after_loading_does_not_change_what_ran_or_its_blob(self):
        original = rec.DEFAULT_CHECKER.read_bytes()
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "grant_isolation_policy.py"
            path.write_bytes(original)
            loaded = rec.load_checker(path)
            forged = original + b'''

def evaluate(att):
    return {"security": ("ACCEPTED", []), "readiness": ("READY", [])}
'''
            path.write_bytes(forged)
            r = emit(lambda a: a["grants"].append(g(READ, "SELECT")), checker=loaded)
            self.assertEqual(r["security"], "REFUSED")                  # the original code judged
            self.assertEqual(r["checker_blob"], rec.git_blob(original))  # and the blob names it
            self.assertNotEqual(r["checker_blob"], rec.git_blob(forged))

    def test_a_replaced_checker_has_a_different_blob(self):
        original = rec.DEFAULT_CHECKER.read_bytes()
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "grant_isolation_policy.py"
            path.write_bytes(original + b"\n# changed\n")
            changed = rec.load_checker(path)
        self.assertNotEqual(changed.blob, CHECKER.blob)
        self.assertNotEqual(emit(checker=changed)["checker_blob"], emit()["checker_blob"])

    def test_bytes_are_read_once_so_a_concurrent_change_cannot_split_hash_and_code(self):
        from unittest import mock
        original = rec.DEFAULT_CHECKER.read_bytes()
        forged = original + b"\n# swapped between reads\n"
        reads = iter([original, forged, forged])
        with mock.patch.object(Path, "read_bytes", lambda self: next(reads)):
            loaded = rec.load_checker()
        self.assertEqual(loaded.blob, rec.git_blob(original))

    def test_custody_schema_comes_from_the_checker_that_ran(self):
        original = rec.DEFAULT_CHECKER.read_text()
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "grant_isolation_policy.py"
            path.write_text(original.replace('CUSTODY_SCHEMA = "acore_pb59_custody"',
                                             'CUSTODY_SCHEMA = "acore_other_custody"'))
            other = rec.load_checker(path)
        self.assertEqual(other.module.CUSTODY_SCHEMA, "acore_other_custody")
        self.assertEqual(emit(checker=other)["custody_schema"], "acore_other_custody")

    def test_loaded_checkers_are_isolated_modules(self):
        a, b = rec.load_checker(), rec.load_checker()
        self.assertIsNot(a.module, b.module)
        self.assertEqual(a.blob, b.blob)


if __name__ == "__main__":
    unittest.main()
