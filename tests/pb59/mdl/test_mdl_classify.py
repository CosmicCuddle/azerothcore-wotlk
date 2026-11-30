"""Synthetic transcripts for mdl_classify.py. No database; these fix the classification rules, not DB behaviour."""
import copy
import math
import re
import unittest
from pathlib import Path
from unittest import mock

import mdl_classify
from mdl_classify import CONFIRMED, INCONCLUSIVE, REFUTED, classify

BASE = [[1, 100], [2, 200]]
DELTA = [[1, 101], [2, 200]]
WAIT = [["Waiting for table metadata lock"]]
CONN = {"A": 11, "B": 12, "C": 13}


def ev(step, session, status="ok", start=0.0, end=None, **extra):
    e = {"step": step, "session": session, "conn": CONN[session], "status": status, "start": start,
         "end": start + 0.1 if end is None else end}
    e.update(extra)
    return e


def good():
    events = [
        ev("H1.1", "A", start=1), ev("H1.2", "A", start=2), ev("H1.3", "A", start=3, rows=[]),
        ev("H1.4", "B", start=4, end=9), ev("H1.5", "C", start=5, rows=WAIT, target_conn=12),
        ev("H1.6", "A", start=8),
        ev("H2.1", "A", start=11), ev("H2.2", "A", start=12), ev("H2.3", "B", start=13),
        ev("H2.4", "A", "error", start=14, errno=1412), ev("H2.5", "A", start=15),
        ev("H3.1", "A", start=21), ev("H3.2", "A", start=22), ev("H3.3", "A", start=23, rows=BASE),
        ev("H3.4", "B", start=24, end=29), ev("H3.5", "C", start=25, rows=WAIT, target_conn=12),
        ev("H3.6", "A", start=26, rows=BASE), ev("H3.7", "A", start=28),
        ev("H4.1", "A", start=31), ev("H4.2", "A", start=32), ev("H4.3", "A", start=33, rows=BASE),
        ev("H4.4", "B", start=34), ev("H4.5", "A", start=35, rows=BASE), ev("H4.6", "A", start=36),
        ev("H4.7", "A", start=37, rows=DELTA),
    ]
    return {"flavor": "mysql", "version": "8.0.36", "events": events}


def with_step(t, target, drop=(), **changes):
    t = copy.deepcopy(t)
    for e in t["events"]:
        if e["step"] == target:
            e.update(changes)
            for key in drop:
                e.pop(key, None)
    return t


def without(t, step):
    t = copy.deepcopy(t)
    t["events"] = [e for e in t["events"] if e["step"] != step]
    return t


class MdlClassifyTest(unittest.TestCase):
    def verdict(self, t, h):
        return classify(t)[h][0]

    def test_expected_run_confirms_all(self):
        self.assertEqual({h: v for h, (v, _) in classify(good()).items()},
                         {"H1": CONFIRMED, "H2": CONFIRMED, "H3": CONFIRMED, "H4": CONFIRMED})
        mariadb = copy.deepcopy(good())
        mariadb.update(flavor="mariadb", version="10.11.6")
        self.assertEqual(self.verdict(mariadb, "H2"), CONFIRMED)

    def test_h1(self):
        self.assertEqual(self.verdict(with_step(good(), "H1.4", end=6), "H1"), REFUTED)
        for t in (with_step(good(), "H1.5", rows=[["executing"]]),
                  with_step(good(), "H1.5", target_conn=11),               # observer bound to another connection
                  with_step(good(), "H1.5", start=3.5, end=3.6),           # observer before the ALTER started
                  with_step(good(), "H1.4", status="timeout"),
                  with_step(good(), "H1.4", status="blocked"),             # never seen completing
                  with_step(good(), "H1.4", status="error", errno=1205),
                  with_step(good(), "H1.4", end=8.05),                     # completed before the rollback finished
                  with_step(good(), "H1.6", status="error", errno=2013),   # rollback failed
                  with_step(good(), "H1.3", end=4.5),                      # first access finished after ALTER began
                  without(good(), "H1.5")):
            with self.subTest(t=t["events"][:6]):
                self.assertEqual(self.verdict(t, "H1"), INCONCLUSIVE)
        # A failed rollback cannot yield REFUTED either.
        self.assertEqual(self.verdict(with_step(with_step(good(), "H1.4", end=6), "H1.6", status="timeout"), "H1"),
                         INCONCLUSIVE)

    def test_h2(self):
        self.assertEqual(self.verdict(with_step(good(), "H2.4", status="ok", drop=("errno",), rows=BASE), "H2"),
                         REFUTED)
        for t in (with_step(good(), "H2.4", errno=1205), with_step(good(), "H2.4", status="timeout", drop=("errno",)),
                  with_step(good(), "H2.2", status="error", errno=1),       # snapshot never completed
                  with_step(good(), "H2.2", end=13.05),                    # snapshot finished after the DDL began
                  with_step(good(), "H2.3", end=14.05),                    # DDL finished after the first read began
                  with_step(good(), "H2.3", status="timeout"),
                  with_step(good(), "H2.5", status="error", errno=1)):
            with self.subTest(t=[e for e in t["events"] if e["step"].startswith("H2")]):
                self.assertEqual(self.verdict(t, "H2"), INCONCLUSIVE)

    def test_h3(self):
        self.assertEqual(self.verdict(with_step(good(), "H3.6", rows=[[1, 100]]), "H3"), REFUTED)
        self.assertEqual(self.verdict(with_step(good(), "H3.6", status="error", errno=1412, drop=("rows",)), "H3"),
                         REFUTED)
        for t in (with_step(good(), "H3.6", status="error", errno=1205, drop=("rows",)),
                  with_step(good(), "H3.6", status="timeout", drop=("rows",)),
                  with_step(good(), "H3.5", rows=[["executing"]]),          # wait not verified
                  with_step(good(), "H3.5", target_conn=13),
                  with_step(good(), "H3.4", end=26.05),                    # ALTER not pending through the read
                  with_step(good(), "H3.4", status="timeout"),
                  with_step(good(), "H3.7", status="error", errno=1),
                  with_step(good(), "H3.3", rows=[]),
                  without(good(), "H3.5")):
            with self.subTest(t=[e for e in t["events"] if e["step"].startswith("H3")]):
                self.assertEqual(self.verdict(t, "H3"), INCONCLUSIVE)

    def test_h4(self):
        self.assertEqual(self.verdict(with_step(good(), "H4.5", rows=DELTA), "H4"), REFUTED)
        for t in (with_step(good(), "H4.4", status="blocked", end=40),    # a timeout-like wait is not REFUTED
                  with_step(good(), "H4.4", status="timeout", end=40),
                  with_step(good(), "H4.4", status="timeout", end=36.5),   # timed out after rollback: not REFUTED
                  with_step(good(), "H4.4", status="blocked", end=36.5),
                  with_step(good(), "H4.4", start=36.2, end=36.3),         # CS02: started after the rollback
                  with_step(good(), "H4.4", end=36.5),                     # finished late: timing is not a wait
                  # CS02 #79 7279200868 test gaps M5/M7/M8:
                  with_step(good(), "H4.6", start=35.1, end=35.2),         # M5: rollback starts as the read ends
                  with_step(good(), "H4.4", start=33.05, end=33.2),        # M7: writer starts before baseline ends
                  with_step(good(), "H4.5", status="timeout", rows=DELTA), # M8: failed second read carrying rows
                  with_step(good(), "H4.4", status="error", errno=1205),
                  with_step(good(), "H4.4", end=35.05),                    # not committed before the second read
                  with_step(good(), "H4.5", rows=[[1, 99], [2, 200]]),     # neither baseline nor delta
                  with_step(good(), "H4.5", status="error", errno=1, drop=("rows",)),
                  with_step(good(), "H4.6", status="error", errno=1),       # rollback failed
                  with_step(good(), "H4.7", start=36.05, end=36.2),        # post read before rollback completed
                  with_step(good(), "H4.7", rows=BASE),
                  with_step(good(), "H4.7", rows=[[1, 102], [2, 200]]),    # not the exact delta
                  with_step(good(), "H4.7", rows=DELTA + [[3, 300]]),
                  with_step(with_step(good(), "H4.3", rows=[[2, 200]]), "H4.5", rows=[[2, 200]])):
            with self.subTest(t=[e for e in t["events"] if e["step"].startswith("H4")]):
                self.assertEqual(self.verdict(t, "H4"), INCONCLUSIVE)

    def test_malformed_transcripts_are_inconclusive_everywhere(self):
        dup = copy.deepcopy(good())
        dup["events"].append(dup["events"][0])
        unknown = copy.deepcopy(good())
        unknown["events"].append(ev("H9.1", "A"))
        bad = [
            None, [], "x", {**good(), "flavor": "postgres"}, {**good(), "version": ""}, {**good(), "events": "x"},
            {**good(), "extra": 1}, {"flavor": "mysql", "version": "8.0.36"}, dup, unknown,
            with_step(good(), "H1.4", session="A"), with_step(good(), "H2.4", drop=("errno",)),
            with_step(good(), "H1.1", end=0), with_step(good(), "H3.3", rows="rows"),
            with_step(good(), "H3.3", rows=[[1, 1.5]]), with_step(good(), "H3.3", rows=[[True, 1]]),
            with_step(good(), "H1.1", status="maybe"), with_step(good(), "H1.1", start=True),
            with_step(good(), "H1.1", start=math.nan), with_step(good(), "H1.1", end=math.inf),
            with_step(good(), "H1.1", start=-math.inf), with_step(good(), "H1.1", step=["H1.1"]),
            with_step(good(), "H1.1", status=["ok"]), with_step(good(), "H1.1", status={"ok": 1}),
            with_step(good(), "H1.1", session=["A"]), with_step(good(), "H1.1", conn=True),
            with_step(good(), "H1.1", conn=0), with_step(good(), "H1.1", conn=99),     # A changed connection
            with_step(good(), "H1.4", conn=11),                                     # B shares A's connection
            with_step(good(), "H1.1", rows=[]),                                     # rows on a non-select
            with_step(good(), "H1.1", errno=1),                                     # errno on a success
            with_step(good(), "H3.3", drop=("rows",)),                              # ok select without rows
            with_step(good(), "H1.5", drop=("target_conn",)),
            with_step(good(), "H1.3", target_conn=12),                              # target_conn off an observer
            with_step(good(), "H1.2", end=3.05),                                    # A's steps overlap
            with_step(good(), "H1.1", note="x"),
        ]
        shared = copy.deepcopy(good())
        for e in shared["events"]:
            if e["session"] == "B":
                e["conn"] = CONN["A"]                                            # every B step on A's connection
        bad.append(shared)
        bad_key = copy.deepcopy(good())
        bad_key["events"][0][("tuple",)] = 1
        for t in bad + [bad_key]:
            with self.subTest(t=str(t)[:80]):
                result = classify(t)
                self.assertEqual(set(result), {"H1", "H2", "H3", "H4"})
                self.assertTrue(all(v == INCONCLUSIVE for v, _ in result.values()))

    def test_unhashable_fields_are_rejected_not_raised(self):
        for field in ("step", "status"):
            for value in (["x"], {"x": 1}, {1}):
                event = ev("H1.1", "A")
                event[field] = value
                with self.subTest(field=field, value=value):
                    self.assertFalse(mdl_classify._valid_event(event))

    def test_internal_error_is_inconclusive(self):
        with mock.patch.object(mdl_classify, "_expected_delta", side_effect=RuntimeError):
            result = classify(good())
        self.assertEqual(result["H4"][0], INCONCLUSIVE)
        self.assertEqual(result["H1"][0], CONFIRMED)

    def test_sql_file_is_design_only(self):
        sql = (Path(__file__).parent / "mdl_experiments.sql").read_text(encoding="utf-8")
        executable = [line for line in sql.splitlines() if line.strip() and not line.lstrip().startswith("--")]
        self.assertEqual(executable, [])
        self.assertIn("DESIGN-ONLY", sql)
        observers = [line for line in sql.splitlines() if "PROCESSLIST" in line]
        self.assertEqual(len(observers), 2)
        self.assertTrue(all("WHERE ID = <B>" in line and "LIKE" not in line for line in observers))
        steps = re.findall(r"\[(H\d\.\d) ([ABC])\]", sql)
        self.assertEqual(dict(steps), mdl_classify.EXPECTED_SESSION)
        self.assertEqual(len(steps), len(mdl_classify.EXPECTED_SESSION))


if __name__ == "__main__":
    unittest.main()
