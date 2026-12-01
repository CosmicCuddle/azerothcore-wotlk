"""grant_evidence_record.py: the checker-side half of the handoff. Pure; no database."""
import copy
import subprocess
import unittest
from pathlib import Path

import grant_evidence_record as rec
import grant_isolation_policy as policy
from test_grant_isolation_policy import READ, RES, WRITER, g, good

BIND = {"installation": 7, "realm": 1, "restore_epoch": "0" * 30 + "2a",
        "server_uuid": "3f2b9c1e-5a7d-11f0-9c2e-0242ac120002",
        "endpoint": "/srv/pb59/pb59-mysql.T8oQnhz59g/run/mysqld.sock", "character_schema": "acore_characters",
        "collected_at": 1_764_590_340}


def emit(mutate=lambda a: None, **over):
    att = copy.deepcopy(good())
    mutate(att)
    return rec.emit(att, **dict(BIND, **over))


class EmitterTest(unittest.TestCase):
    def test_accepted_ready_record_has_exactly_the_cpp_fields(self):
        r = emit()
        self.assertEqual(tuple(r), rec.FIELDS)
        self.assertEqual((r["format"], r["security"], r["readiness"]), (1, "ACCEPTED", "READY"))
        self.assertEqual((r["product"], r["version"]), ("mysql", "8.0.46-0ubuntu0.24.04.5"))
        self.assertEqual(r["custody_schema"], policy.CUSTODY_SCHEMA)

    def test_checker_blob_is_the_git_blob_of_the_running_checker(self):
        path = Path(policy.__file__)
        expected = subprocess.run(["git", "hash-object", str(path)], capture_output=True, text=True,
                                  check=True, cwd=path.parent).stdout.strip()
        self.assertEqual(emit()["checker_blob"], expected)

    def test_verdicts_come_only_from_the_checker(self):
        self.assertEqual(emit(lambda a: a["grants"].append(g(READ, "SELECT")))["security"], "REFUSED")
        self.assertEqual(emit(lambda a: a["grants"].append(g(READ, "SELECT")))["readiness"], "NOT_READY")
        unsupported = emit(lambda a: a["profile"].update(lower_case_table_names=9))
        self.assertEqual((unsupported["security"], unsupported["readiness"]), ("UNKNOWN", "UNKNOWN"))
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
                     {"character_schema": policy.CUSTODY_SCHEMA}, {"character_schema": ["x"]},
                     {"collected_at": 0}, {"collected_at": 1.5}):
            with self.subTest(over=over):
                self.assertIsNone(emit(**over))

    def test_invalid_profile_identity_emits_nothing(self):
        for mutate in (lambda a: a.pop("profile"), lambda a: a["profile"].update(version=["8"]),
                       lambda a: a["profile"].update(version="8.0.46 x"), lambda a: a["profile"].pop("version"),
                       lambda a: a["profile"].update(flavor="")):
            with self.subTest(mutate=mutate):
                self.assertIsNone(emit(mutate))
        self.assertIsNone(rec.emit(None, **BIND))
        self.assertIsNone(rec.emit([], **BIND))


if __name__ == "__main__":
    unittest.main()
