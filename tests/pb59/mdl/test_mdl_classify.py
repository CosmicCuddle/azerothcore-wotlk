"""Synthetic transcripts for mdl_classify.py. No database; these fix the classification rules, not DB behaviour."""
import copy
import unittest

from mdl_classify import CONFIRMED, INCONCLUSIVE, REFUTED, classify

BASE = [[1, 100], [2, 200]]


def ev(step, session, status="ok", start=0.0, end=None, **extra):
    e = {"step": step, "session": session, "status": status, "start": start, "end": start + 0.1 if end is None else end}
    e.update(extra)
    return e


def good():
    events = [
        ev("H1.1", "A", start=1), ev("H1.2", "A", start=2), ev("H1.3", "A", start=3, rows=[]),
        ev("H1.4", "B", "ok", start=4, end=9), ev("H1.5", "C", start=5, rows=[["Waiting for table metadata lock"]]),
        ev("H1.6", "A", start=8),
        ev("H2.1", "A", start=11), ev("H2.2", "A", start=12), ev("H2.3", "B", start=13),
        ev("H2.4", "A", "error", start=14, errno=1412), ev("H2.5", "A", start=15),
        ev("H3.1", "A", start=21), ev("H3.2", "A", start=22), ev("H3.3", "A", start=23, rows=BASE),
        ev("H3.4", "B", "ok", start=24, end=29), ev("H3.5", "A", start=25, rows=BASE), ev("H3.6", "A", start=28),
        ev("H4.1", "A", start=31), ev("H4.2", "A", start=32), ev("H4.3", "A", start=33, rows=BASE),
        ev("H4.4", "B", start=34), ev("H4.5", "A", start=35, rows=BASE), ev("H4.6", "A", start=36),
        ev("H4.7", "A", start=37, rows=[[1, 101], [2, 200]]),
    ]
    return {"flavor": "mysql", "version": "8.0.36", "events": events}


def with_step(t, step, **changes):
    t = copy.deepcopy(t)
    for e in t["events"]:
        if e["step"] == step:
            e.update(changes)
    return t


def without(t, step):
    t = copy.deepcopy(t)
    t["events"] = [e for e in t["events"] if e["step"] != step]
    return t


class MdlClassifyTest(unittest.TestCase):
    def test_expected_run_confirms_all(self):
        self.assertEqual({h: v for h, (v, _) in classify(good()).items()},
                         {"H1": CONFIRMED, "H2": CONFIRMED, "H3": CONFIRMED, "H4": CONFIRMED})
        mariadb = copy.deepcopy(good())
        mariadb.update(flavor="mariadb", version="10.11.6")
        self.assertEqual(classify(mariadb)["H2"][0], CONFIRMED)

    def test_h1_refuted_and_inconclusive(self):
        self.assertEqual(classify(with_step(good(), "H1.4", end=6))["H1"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H1.5", rows=[["executing"]]))["H1"][0], INCONCLUSIVE)
        self.assertEqual(classify(with_step(good(), "H1.4", status="timeout"))["H1"][0], INCONCLUSIVE)
        self.assertEqual(classify(without(good(), "H1.5"))["H1"][0], INCONCLUSIVE)

    def test_h2(self):
        self.assertEqual(classify(with_step(good(), "H2.4", status="ok", errno=None, rows=BASE))["H2"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H2.4", errno=1205))["H2"][0], INCONCLUSIVE)
        self.assertEqual(classify(with_step(good(), "H2.3", end=20))["H2"][0], INCONCLUSIVE)

    def test_h3(self):
        self.assertEqual(classify(with_step(good(), "H3.5", rows=[[1, 100]]))["H3"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H3.5", status="error", errno=1412))["H3"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H3.4", end=26))["H3"][0], INCONCLUSIVE)
        self.assertEqual(classify(with_step(good(), "H3.3", rows=[]))["H3"][0], INCONCLUSIVE)

    def test_h4(self):
        self.assertEqual(classify(with_step(good(), "H4.4", status="blocked", end=40))["H4"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H4.4", end=36.5))["H4"][0], REFUTED)  # waited for the reader
        self.assertEqual(classify(with_step(good(), "H4.5", rows=[[1, 101], [2, 200]]))["H4"][0], REFUTED)
        self.assertEqual(classify(with_step(good(), "H4.7", rows=BASE))["H4"][0], INCONCLUSIVE)
        self.assertEqual(classify(with_step(good(), "H4.4", status="error", errno=1205))["H4"][0], INCONCLUSIVE)

    def test_malformed_transcripts_are_inconclusive_everywhere(self):
        bad = [
            {**good(), "flavor": "postgres"}, {**good(), "version": ""}, {**good(), "events": "x"},
            with_step(good(), "H1.4", session="A"), with_step(good(), "H2.4", errno=None),
            with_step(good(), "H1.1", end=0), with_step(good(), "H3.3", rows="rows"),
            with_step(good(), "H1.1", status="maybe"), with_step(good(), "H1.1", start=True),
        ]
        dup = copy.deepcopy(good())
        dup["events"].append(dup["events"][0])
        unknown = copy.deepcopy(good())
        unknown["events"].append(ev("H9.1", "A"))
        for t in bad + [dup, unknown]:
            with self.subTest(t=str(t)[:60]):
                self.assertTrue(all(v == INCONCLUSIVE for v, _ in classify(t).values()))

    def test_out_of_order_is_inconclusive(self):
        self.assertEqual(classify(with_step(good(), "H1.4", start=2.5, end=9))["H1"][0], INCONCLUSIVE)
        self.assertEqual(classify(with_step(good(), "H4.5", start=33.5))["H4"][0], INCONCLUSIVE)


if __name__ == "__main__":
    unittest.main()
