#!/usr/bin/env python3
"""Offline classifier for the U7 metadata-lock / snapshot experiments (mdl_experiments.sql). NO database access.

Input: a JSON transcript the operator records while running mdl_experiments.sql by hand in a disposable instance:
    {"flavor": "mysql"|"mariadb", "version": "8.0.36", "events": [
        {"step": "H1.4", "session": "B", "status": "blocked"|"ok"|"error"|"timeout",
         "errno": 1412 (errors only), "rows": [[1,100],[2,200]] (selects only), "state": "...", "start": 0.0, "end": 1.2}]}
Output: per hypothesis CONFIRMED | REFUTED | INCONCLUSIVE with a short reason. Anything missing, malformed or
out of the expected order is INCONCLUSIVE, never CONFIRMED. A classification describes the recorded run only; it
is not proof of behaviour on another version, configuration or workload.
"""
import json
import sys

CONFIRMED, REFUTED, INCONCLUSIVE = "CONFIRMED", "REFUTED", "INCONCLUSIVE"
ER_TABLE_DEF_CHANGED = 1412
SESSIONS = {"A", "B", "C"}
STATUSES = {"ok", "error", "blocked", "timeout"}
EXPECTED_SESSION = {
    "H1.1": "A", "H1.2": "A", "H1.3": "A", "H1.4": "B", "H1.5": "C", "H1.6": "A",
    "H2.1": "A", "H2.2": "A", "H2.3": "B", "H2.4": "A", "H2.5": "A",
    "H3.1": "A", "H3.2": "A", "H3.3": "A", "H3.4": "B", "H3.5": "A", "H3.6": "A",
    "H4.1": "A", "H4.2": "A", "H4.3": "A", "H4.4": "B", "H4.5": "A", "H4.6": "A", "H4.7": "A",
}


def _valid_event(e):
    if not isinstance(e, dict) or e.get("step") not in EXPECTED_SESSION:
        return False
    if e.get("session") != EXPECTED_SESSION[e["step"]] or e.get("status") not in STATUSES:
        return False
    for key in ("start", "end"):
        if not isinstance(e.get(key), (int, float)) or isinstance(e.get(key), bool):
            return False
    if e["end"] < e["start"]:
        return False
    if e["status"] == "error" and (type(e.get("errno")) is not int or e["errno"] <= 0):
        return False
    if "rows" in e and not (isinstance(e["rows"], list) and all(isinstance(r, list) for r in e["rows"])):
        return False
    return True


def load(transcript):
    """(flavor, {step: event}) or raises ValueError for a malformed or ambiguous transcript."""
    if not isinstance(transcript, dict) or transcript.get("flavor") not in ("mysql", "mariadb"):
        raise ValueError("flavor must be mysql or mariadb")
    if not isinstance(transcript.get("version"), str) or not transcript["version"]:
        raise ValueError("version required")
    events = transcript.get("events")
    if not isinstance(events, list):
        raise ValueError("events must be a list")
    steps = {}
    for e in events:
        if not _valid_event(e):
            raise ValueError("malformed event")
        if e["step"] in steps:
            raise ValueError("duplicate step")
        steps[e["step"]] = e
    return transcript["flavor"], steps


def _have(steps, names):
    return all(n in steps for n in names)


def _ordered(steps, names):
    """Each step started after the previous one started (operator ordering)."""
    starts = [steps[n]["start"] for n in names]
    return all(a < b for a, b in zip(starts, starts[1:]))


def _setup_ok(steps, prefix):
    return all(steps[f"{prefix}.{i}"]["status"] == "ok" for i in (1, 2))


def classify_h1(steps):
    names = ["H1.1", "H1.2", "H1.3", "H1.4", "H1.5", "H1.6"]
    if not _have(steps, names) or not _ordered(steps, ["H1.1", "H1.2", "H1.3", "H1.4", "H1.5", "H1.6"]):
        return INCONCLUSIVE, "steps missing or out of order"
    if not _setup_ok(steps, "H1") or steps["H1.3"]["status"] != "ok" or steps["H1.6"]["status"] != "ok":
        return INCONCLUSIVE, "reader setup failed"
    alter, observer, release = steps["H1.4"], steps["H1.5"], steps["H1.6"]
    if alter["status"] == "ok" and alter["end"] < release["start"]:
        return REFUTED, "ALTER completed while the reader's transaction was open"
    waiting = observer["status"] == "ok" and observer.get("rows") == [["Waiting for table metadata lock"]]
    if alter["status"] in ("blocked", "ok") and alter["end"] >= release["start"] and waiting:
        return CONFIRMED, "ALTER waited on the metadata lock until the reader ended"
    return INCONCLUSIVE, "no metadata-lock wait observed (timeout, error or missing observer row)"


def classify_h2(steps):
    names = ["H2.1", "H2.2", "H2.3", "H2.4", "H2.5"]
    if not _have(steps, names) or not _ordered(steps, names):
        return INCONCLUSIVE, "steps missing or out of order"
    if not _setup_ok(steps, "H2") or steps["H2.3"]["status"] != "ok" or steps["H2.3"]["end"] > steps["H2.4"]["start"]:
        return INCONCLUSIVE, "DDL did not complete before the reader's first access"
    read = steps["H2.4"]
    if read["status"] == "error" and read["errno"] == ER_TABLE_DEF_CHANGED:
        return CONFIRMED, "first access after DDL failed with table-definition-changed"
    if read["status"] == "ok":
        return REFUTED, "first access after DDL succeeded inside the old snapshot"
    return INCONCLUSIVE, "first access failed with another error"


def _rows_equal_baseline(steps, baseline, later):
    b, l = steps[baseline], steps[later]
    return b["status"] == "ok" and l["status"] == "ok" and isinstance(b.get("rows"), list) and \
        b.get("rows") == l.get("rows")


def classify_h3(steps):
    names = ["H3.1", "H3.2", "H3.3", "H3.4", "H3.5", "H3.6"]
    if not _have(steps, names) or not _ordered(steps, names):
        return INCONCLUSIVE, "steps missing or out of order"
    if not _setup_ok(steps, "H3") or steps["H3.3"]["status"] != "ok" or not steps["H3.3"].get("rows"):
        return INCONCLUSIVE, "no baseline read"
    alter = steps["H3.4"]
    if not (alter["status"] in ("blocked", "ok") and alter["end"] >= steps["H3.6"]["start"]):
        return INCONCLUSIVE, "ALTER did not wait for the reader; H3 premise not met"
    if _rows_equal_baseline(steps, "H3.3", "H3.5"):
        return CONFIRMED, "reads unchanged and error-free while ALTER waited (not proof of protection)"
    if steps["H3.5"]["status"] == "error" or steps["H3.5"].get("rows") != steps["H3.3"].get("rows"):
        return REFUTED, "the waiting ALTER affected the reader"
    return INCONCLUSIVE, "second read not comparable"


def classify_h4(steps):
    names = ["H4.1", "H4.2", "H4.3", "H4.4", "H4.5", "H4.6", "H4.7"]
    if not _have(steps, names) or not _ordered(steps, names):
        return INCONCLUSIVE, "steps missing or out of order"
    if not _setup_ok(steps, "H4") or steps["H4.3"]["status"] != "ok" or not steps["H4.3"].get("rows"):
        return INCONCLUSIVE, "no baseline read"
    write = steps["H4.4"]
    if write["status"] == "blocked" or (write["status"] == "ok" and write["end"] >= steps["H4.6"]["start"]):
        return REFUTED, "the writer was excluded (blocked) by the snapshot"
    if write["status"] != "ok":
        return INCONCLUSIVE, "writer failed"
    if not _rows_equal_baseline(steps, "H4.3", "H4.5"):
        return REFUTED, "the snapshot saw the concurrent write"
    after = steps["H4.7"]
    if after["status"] == "ok" and after.get("rows") and after["rows"] != steps["H4.3"]["rows"]:
        return CONFIRMED, "writer not excluded; its committed change was invisible inside the snapshot only"
    return INCONCLUSIVE, "the write was not visible after the snapshot ended"


def classify(transcript):
    try:
        flavor, steps = load(transcript)
    except ValueError as error:
        return {h: (INCONCLUSIVE, f"transcript rejected: {error}") for h in ("H1", "H2", "H3", "H4")}
    return {"H1": classify_h1(steps), "H2": classify_h2(steps), "H3": classify_h3(steps), "H4": classify_h4(steps)}


if __name__ == "__main__":
    with open(sys.argv[1], encoding="utf-8") as handle:
        result = classify(json.load(handle))
    for hypothesis, (verdict, reason) in result.items():
        print(f"{hypothesis}: {verdict} - {reason}")
