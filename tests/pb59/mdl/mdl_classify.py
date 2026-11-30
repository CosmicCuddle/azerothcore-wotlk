#!/usr/bin/env python3
"""Offline classifier for the U7 metadata-lock / snapshot experiments (mdl_experiments.sql). NO database access.

Strict transcript contract (anything else rejects the whole transcript, so every hypothesis is INCONCLUSIVE):
    {"flavor": "mysql"|"mariadb", "version": "<non-empty>", "events": [<event>, ...]}
    event keys, exactly: step, session, conn, status, start, end; plus
      - errno      (positive int) iff status == "error";
      - rows       (list of lists of int/str) only on SELECT steps, and required when such a step is "ok";
      - target_conn (positive int) on observer steps (H1.5, H3.5) only, and required there.
    step is a known step id; session is that step's expected session (A reader, B competitor, C observer);
    conn is the server connection id (CONNECTION_ID()), one per session and distinct across sessions;
    status is ok | error | blocked | timeout; start <= end are finite monotonic seconds. Steps of one session
    never overlap, and each step appears at most once.

Ordering uses completion: a step that must follow another starts only after that one has ENDED.
Verdicts: CONFIRMED and REFUTED need every premise positively observed. A timeout, an unexpected error, a missing
step, malformed input or an internal error is INCONCLUSIVE, never REFUTED. A classification describes the recorded
run only; it is not proof of behaviour on another version, configuration or workload.
"""
import json
import math
import sys

CONFIRMED, REFUTED, INCONCLUSIVE = "CONFIRMED", "REFUTED", "INCONCLUSIVE"
HYPOTHESES = ("H1", "H2", "H3", "H4")
ER_TABLE_DEF_CHANGED = 1412
WAITING_MDL = [["Waiting for table metadata lock"]]
STATUSES = ("ok", "error", "blocked", "timeout")
EXPECTED_SESSION = {
    "H1.1": "A", "H1.2": "A", "H1.3": "A", "H1.4": "B", "H1.5": "C", "H1.6": "A",
    "H2.1": "A", "H2.2": "A", "H2.3": "B", "H2.4": "A", "H2.5": "A",
    "H3.1": "A", "H3.2": "A", "H3.3": "A", "H3.4": "B", "H3.5": "C", "H3.6": "A", "H3.7": "A",
    "H4.1": "A", "H4.2": "A", "H4.3": "A", "H4.4": "B", "H4.5": "A", "H4.6": "A", "H4.7": "A",
}
SELECTS = {"H1.3", "H1.5", "H2.4", "H3.3", "H3.5", "H3.6", "H4.3", "H4.5", "H4.7"}
OBSERVERS = {"H1.5", "H3.5"}
BASE_KEYS = {"step", "session", "conn", "status", "start", "end"}


def _pos_int(v):
    return type(v) is int and v > 0


def _time(v):
    return type(v) in (int, float) and math.isfinite(v)


def _rows(v):
    return isinstance(v, list) and all(
        isinstance(r, list) and all(type(c) is int or type(c) is str for c in r) for r in v)


def _valid_event(e):
    if not isinstance(e, dict) or not all(type(k) is str for k in e):
        return False
    step, status = e.get("step"), e.get("status")
    if type(step) is not str or step not in EXPECTED_SESSION or type(status) is not str or status not in STATUSES:
        return False
    allowed = set(BASE_KEYS)
    if status == "error":
        allowed.add("errno")
    if step in SELECTS:
        allowed.add("rows")
    if step in OBSERVERS:
        allowed.add("target_conn")
    if not BASE_KEYS <= set(e) <= allowed:
        return False
    if e["session"] != EXPECTED_SESSION[step] or not _pos_int(e["conn"]):
        return False
    if not (_time(e["start"]) and _time(e["end"]) and e["start"] <= e["end"]):
        return False
    if status == "error" and not _pos_int(e.get("errno")):
        return False
    if "rows" in e and not _rows(e["rows"]):
        return False
    if step in SELECTS and status == "ok" and "rows" not in e:
        return False
    if step in OBSERVERS and not _pos_int(e.get("target_conn")):
        return False
    return True


def load(transcript):
    """(flavor, {step: event}) or raises ValueError for a malformed or ambiguous transcript."""
    if not isinstance(transcript, dict) or set(transcript) != {"flavor", "version", "events"}:
        raise ValueError("transcript keys must be exactly flavor, version, events")
    if transcript["flavor"] not in ("mysql", "mariadb"):
        raise ValueError("flavor must be mysql or mariadb")
    if type(transcript["version"]) is not str or not transcript["version"]:
        raise ValueError("version required")
    events = transcript["events"]
    if not isinstance(events, list):
        raise ValueError("events must be a list")
    steps, conns = {}, {}
    for e in events:
        if not _valid_event(e):
            raise ValueError("malformed event")
        if e["step"] in steps:
            raise ValueError("duplicate step")
        steps[e["step"]] = e
        if conns.setdefault(e["session"], e["conn"]) != e["conn"]:
            raise ValueError("a session changed connection")
    if len(set(conns.values())) != len(conns):
        raise ValueError("two sessions share a connection")
    by_session = {}
    for e in steps.values():
        by_session.setdefault(e["session"], []).append(e)
    for session_events in by_session.values():
        session_events.sort(key=lambda e: e["start"])
        if any(a["end"] > b["start"] for a, b in zip(session_events, session_events[1:])):
            raise ValueError("steps of one session overlap")
    return transcript["flavor"], steps


def _have(steps, names):
    return all(n in steps for n in names)


def _after(steps, first, then):
    """`then` started only after `first` completed."""
    return steps[first]["end"] < steps[then]["start"]


def _chain(steps, names):
    return all(_after(steps, a, b) for a, b in zip(names, names[1:]))


def _ok(steps, *names):
    return all(steps[n]["status"] == "ok" for n in names)


def _pending_during(steps, competitor, observer):
    """`observer` ran entirely while `competitor` had started and not yet completed."""
    c, o = steps[competitor], steps[observer]
    return c["start"] < o["start"] and o["end"] < c["end"]


def classify_h1(steps):
    names = ["H1.1", "H1.2", "H1.3", "H1.4", "H1.5", "H1.6"]
    if not _have(steps, names):
        return INCONCLUSIVE, "steps missing"
    if not _chain(steps, ["H1.1", "H1.2", "H1.3", "H1.4"]) or not _ok(steps, "H1.1", "H1.2", "H1.3"):
        return INCONCLUSIVE, "reader did not complete its setup and first access before the ALTER"
    alter, observer, rollback = steps["H1.4"], steps["H1.5"], steps["H1.6"]
    if rollback["status"] != "ok":
        return INCONCLUSIVE, "reader rollback not observed to succeed"
    if alter["status"] == "ok" and alter["end"] < rollback["start"]:
        return REFUTED, "ALTER completed while the reader's transaction was open"
    bound = observer["target_conn"] == alter["conn"]
    waiting = observer["status"] == "ok" and observer["rows"] == WAITING_MDL
    if not (bound and waiting and _pending_during(steps, "H1.4", "H1.5") and _after(steps, "H1.5", "H1.6")):
        return INCONCLUSIVE, "no metadata-lock wait observed on the competitor's own connection"
    if alter["status"] == "ok" and rollback["end"] <= alter["end"]:
        return CONFIRMED, "ALTER waited on the metadata lock and completed only after the reader's rollback"
    return INCONCLUSIVE, "ALTER did not complete after the rollback (timeout, error or still pending)"


def classify_h2(steps):
    names = ["H2.1", "H2.2", "H2.3", "H2.4", "H2.5"]
    if not _have(steps, names) or not _chain(steps, names):
        return INCONCLUSIVE, "steps missing or not completed in order"
    if not _ok(steps, "H2.1", "H2.2", "H2.3", "H2.5"):
        return INCONCLUSIVE, "snapshot, DDL or rollback did not complete successfully"
    read = steps["H2.4"]
    if read["status"] == "error" and read["errno"] == ER_TABLE_DEF_CHANGED:
        return CONFIRMED, "first access after a completed DDL failed with table-definition-changed"
    if read["status"] == "ok":
        return REFUTED, "first access after a completed DDL succeeded inside the old snapshot"
    return INCONCLUSIVE, "first access failed with another error or timed out"


def classify_h3(steps):
    names = ["H3.1", "H3.2", "H3.3", "H3.4", "H3.5", "H3.6", "H3.7"]
    if not _have(steps, names):
        return INCONCLUSIVE, "steps missing"
    if not _chain(steps, ["H3.1", "H3.2", "H3.3", "H3.4"]) or not _ok(steps, "H3.1", "H3.2", "H3.3"):
        return INCONCLUSIVE, "no completed baseline read before the ALTER"
    if not steps["H3.3"]["rows"]:
        return INCONCLUSIVE, "empty baseline"
    alter, observer, rollback = steps["H3.4"], steps["H3.5"], steps["H3.7"]
    verified = (observer["status"] == "ok" and observer["rows"] == WAITING_MDL and
                observer["target_conn"] == alter["conn"] and _pending_during(steps, "H3.4", "H3.5"))
    if not (verified and _after(steps, "H3.5", "H3.6") and _pending_during(steps, "H3.4", "H3.6")):
        return INCONCLUSIVE, "the second read did not run while a verified ALTER was pending"
    if not (rollback["status"] == "ok" and _after(steps, "H3.6", "H3.7")):
        return INCONCLUSIVE, "reader rollback not observed to succeed"
    if not (alter["status"] == "ok" and rollback["end"] <= alter["end"]):
        return INCONCLUSIVE, "ALTER did not complete after the rollback"
    read = steps["H3.6"]
    if read["status"] == "ok":
        if read["rows"] == steps["H3.3"]["rows"]:
            return CONFIRMED, "reads unchanged and error-free while ALTER waited (not proof of protection)"
        return REFUTED, "the waiting ALTER changed what the reader saw"
    if read["status"] == "error" and read["errno"] == ER_TABLE_DEF_CHANGED:
        return REFUTED, "the waiting ALTER made the reader's second access fail"
    return INCONCLUSIVE, "second read failed with another error or timed out"


def _expected_delta(baseline):
    """Baseline with B's `v = v + 1 WHERE id = 1` applied, or None if the baseline is not the expected shape."""
    if not all(len(r) == 2 and all(type(c) is int for c in r) for r in baseline):
        return None
    if [r[0] for r in baseline].count(1) != 1:
        return None
    return [[i, v + 1] if i == 1 else [i, v] for i, v in baseline]


def classify_h4(steps):
    names = ["H4.1", "H4.2", "H4.3", "H4.4", "H4.5", "H4.6", "H4.7"]
    if not _have(steps, names):
        return INCONCLUSIVE, "steps missing"
    if not _chain(steps, ["H4.1", "H4.2", "H4.3", "H4.4"]) or not _ok(steps, "H4.1", "H4.2", "H4.3"):
        return INCONCLUSIVE, "no completed baseline read before the write"
    baseline = steps["H4.3"]["rows"]
    delta = _expected_delta(baseline)
    if delta is None:
        return INCONCLUSIVE, "baseline not the expected (id, v) rows with exactly one id 1"
    write, second, rollback, after = steps["H4.4"], steps["H4.5"], steps["H4.6"], steps["H4.7"]
    if not (_ok(steps, "H4.6") and _chain(steps, ["H4.5", "H4.6", "H4.7"])):
        return INCONCLUSIVE, "rollback did not succeed before the post-snapshot read"
    # Concurrent with the snapshot: started before the rollback began (and, by the chain above, after the baseline).
    if (write["status"] == "ok" and write["start"] < rollback["start"] and rollback["end"] <= write["end"] and
            write["end"] < after["start"]):
        return REFUTED, "the writer completed only after the reader's rollback (excluded by the snapshot)"
    if not (write["status"] == "ok" and _after(steps, "H4.4", "H4.5")):
        return INCONCLUSIVE, "writer did not commit before the second read (timeout, error or still pending)"
    if second["status"] != "ok":
        return INCONCLUSIVE, "second read did not succeed"
    if second["rows"] == delta:
        return REFUTED, "the snapshot saw the concurrent committed write"
    if second["rows"] != baseline:
        return INCONCLUSIVE, "second read matches neither the baseline nor the exact delta"
    if after["status"] == "ok" and after["rows"] == delta:
        return CONFIRMED, "writer not excluded; its committed change was invisible inside the snapshot only"
    return INCONCLUSIVE, "post-snapshot read did not show exactly the committed delta"


def classify(transcript):
    try:
        _, steps = load(transcript)
    except ValueError as error:
        return {h: (INCONCLUSIVE, f"transcript rejected: {error}") for h in HYPOTHESES}
    except Exception:  # noqa: BLE001 - malformed input must never become a verdict
        return {h: (INCONCLUSIVE, "transcript rejected: unexpected input") for h in HYPOTHESES}
    result = {}
    for h, fn in zip(HYPOTHESES, (classify_h1, classify_h2, classify_h3, classify_h4)):
        try:
            result[h] = fn(steps)
        except Exception:  # noqa: BLE001
            result[h] = (INCONCLUSIVE, "internal classification error")
    return result


if __name__ == "__main__":
    with open(sys.argv[1], encoding="utf-8") as handle:
        try:
            data = json.load(handle, parse_constant=lambda c: float("nan"))
        except ValueError:
            data = None
    for hypothesis, (verdict, reason) in classify(data).items():
        print(f"{hypothesis}: {verdict} - {reason}")
