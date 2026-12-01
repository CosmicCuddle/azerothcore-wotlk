#!/usr/bin/env python3
"""Format-2 grant-evidence test vectors for the Core consumer (#80 7315402908). Pure; no database.

Every vector's record is produced by the real handoff (grant_evidence_handoff: challenge -> audit -> accept) from a
fixture attestation, then optionally varied. Each carries the Expectation the startup session would pass and the
GrantIsolation/Readiness that PB59GrantEvidence.h::Decide/ReadinessOf must return.

    python3 grant_evidence_vectors.py            # rewrite grant_evidence_vectors.json and .inc
    python3 grant_evidence_vectors.py --check    # exit 1 if either file is stale

The .inc is a C++ initializer list for tests/pb59/grant_evidence_checks.cpp on the handoff branch; the JSON is the
same data for Codex's record parser tests. Both record the checker blob they were generated with.
"""
import copy
import json
import sys
from pathlib import Path

import grant_evidence_handoff as handoff
import grant_evidence_record as rec
from test_grant_isolation_policy import READ, WRITER, g, good

HERE = Path(__file__).resolve().parent
NONCE = "8c1f0e2d3b4a59687766554433221100"
COLLECTED = 1_764_590_340
BINDING = {"installation": 7, "realm": 1, "restore_epoch": "0" * 30 + "2a",
           "endpoint": "/srv/pb59/pb59-mysql.T8oQnhz59g/run/mysqld.sock", "character_schema": "acore_characters"}
OBSERVED = {"product": "mysql", "version": "8.0.46-0ubuntu0.24.04.5",
            "server_uuid": "3f2b9c1e-5a7d-11f0-9c2e-0242ac120002", "partial_revokes": False,
            "lower_case_table_names": 0, "current_user": WRITER, "current_role": "NONE"}


def delivered(mutate=lambda a: None):
    att = copy.deepcopy(good())
    mutate(att)
    checker = rec.load_checker()
    challenge = handoff.Challenge.issue(binding=BINDING, observed=OBSERVED, nonce=NONCE)
    delivery = handoff.audit(challenge.request(), att, checker, collected_at=COLLECTED)
    return challenge, challenge.accept(delivery, challenge.observed_context), checker


def vectors():
    challenge, base, checker = delivered()
    expect = challenge.expectation(checker_blob=checker.blob, custody_schema=checker.module.CUSTODY_SCHEMA,
                                   now=COLLECTED + 60, max_age_seconds=600)
    _, refused, _ = delivered(lambda a: a["grants"].append(g(READ, "SELECT")))
    _, locked, _ = delivered(lambda a: a["accounts"][WRITER].update(locked=True))
    out = []

    def add(name, record, decision, readiness, **expect_over):
        e = dict(expect, **expect_over)
        out.append({"name": name, "record": record, "expectation": e, "decision": decision,
                    "readiness": readiness})

    add("accepted, ready", base, "Accepted", "Ready")
    add("refused grant", refused, "Refused", "Unknown")
    add("accepted, writer locked", locked, "Accepted", "NotReady")
    add("exactly max age", base, "Accepted", "Ready", now=COLLECTED + 600)
    add("stale by one second", base, "Unverified", "Unknown", now=COLLECTED + 601)
    add("future-dated", base, "Unverified", "Unknown", now=COLLECTED - 1)
    add("next startup's nonce", base, "Unverified", "Unknown", startup_nonce="f" * 32)
    add("replayed refusal into next startup", refused, "Unverified", "Unknown", startup_nonce="f" * 32)
    add("lctn changed", base, "Unverified", "Unknown", lower_case_table_names=1)
    add("principal changed", base, "Unverified", "Unknown", principal="'pb59resolver'@'localhost'")
    add("active role", base, "Unverified", "Unknown", active_role_none=False)
    add("partial_revokes on", base, "Unverified", "Unknown", partial_revokes=True)
    add("other server", base, "Unverified", "Unknown", server_uuid="3f2b9c1e-5a7d-11f0-9c2e-0242ac120003")
    add("other build", base, "Unverified", "Unknown", version="8.0.47-0ubuntu0.24.04.5")
    add("other endpoint", base, "Unverified", "Unknown", endpoint="/var/run/mysqld/mysqld.sock")
    add("other epoch", base, "Unverified", "Unknown", restore_epoch="0" * 30 + "2b")
    add("other checker", base, "Unverified", "Unknown", checker_blob="0" * 39 + "1")
    add("max age over cap", base, "Unverified", "Unknown", max_age_seconds=901)
    add("format 1 record", dict(base, format=1), "Unverified", "Unknown")
    add("security forged to unknown value", dict(base, security="MAYBE"), "Unverified", "Unknown")
    return {"checker_blob": checker.blob, "vectors": out}


CPP_ENUM = {"Accepted": "GrantIsolation::Accepted", "Refused": "GrantIsolation::Refused",
            "Unverified": "GrantIsolation::Unverified"}
CPP_READY = {"Ready": "Readiness::Ready", "NotReady": "Readiness::NotReady", "Unknown": "Readiness::Unknown"}
CPP_SECURITY = {"ACCEPTED": "Security::Accepted", "REFUSED": "Security::Refused"}
CPP_RECORD_READY = {"READY": "Readiness::Ready", "NOT_READY": "Readiness::NotReady", "UNKNOWN": "Readiness::Unknown"}


def _epoch(hex32):
    return "{" + ", ".join(f"0x{hex32[i:i + 2]}" for i in range(0, 32, 2)) + "}"


def _s(text):
    return json.dumps(text)                         # a valid C++ string literal for these ASCII values


def cpp(data):
    lines = ["// Generated by tests/pb59/grant_evidence_vectors.py on #151; do not edit.",
             f"// Checker blob at generation: {data['checker_blob']}"]
    for v in data["vectors"]:
        r, e = v["record"], v["expectation"]
        security = CPP_SECURITY.get(r["security"], "static_cast<Security>(7)")
        lines.append("{" + _s(v["name"]) + ",")
        lines.append(f"    Rec({r['format']}, {r['installation']}, {r['realm']}, {_epoch(r['restore_epoch'])}, "
                     f"{_s(r['product'])}, {_s(r['version'])}, {_s(r['server_uuid'])}, {_s(r['endpoint'])}, "
                     f"{_s(r['custody_schema'])}, {_s(r['character_schema'])}, {_s(r['checker_blob'])}, "
                     f"{'true' if r['partial_revokes'] else 'false'}, {r['lower_case_table_names']}, "
                     f"{_s(r['principal'])}, {_s(r['startup_nonce'])}, {_s(r['attestation_digest'])}, "
                     f"{r['collected_at']}, {security}, {CPP_RECORD_READY[r['readiness']]}),")
        lines.append(f"    Exp({e['installation']}, {e['realm']}, {_epoch(e['restore_epoch'])}, {_s(e['product'])}, "
                     f"{_s(e['version'])}, {_s(e['server_uuid'])}, {_s(e['endpoint'])}, "
                     f"{_s(e['custody_schema'])}, {_s(e['character_schema'])}, {_s(e['checker_blob'])}, "
                     f"{'true' if e['partial_revokes'] else 'false'}, {e['lower_case_table_names']}, "
                     f"{_s(e['principal'])}, {'true' if e['active_role_none'] else 'false'}, "
                     f"{_s(e['startup_nonce'])}, {e['now']}, {e['max_age_seconds']}),")
        lines.append(f"    {CPP_ENUM[v['decision']]}, {CPP_READY[v['readiness']]}}},")
    return "\n".join(lines) + "\n"


def render():
    data = vectors()
    return json.dumps(data, indent=1, sort_keys=True) + "\n", cpp(data)


def main():
    text, inc = render()
    paths = (HERE / "grant_evidence_vectors.json", HERE / "grant_evidence_vectors.inc")
    if "--check" in sys.argv:
        stale = [p.name for p, t in zip(paths, (text, inc)) if not p.exists() or p.read_text() != t]
        print("stale: " + ", ".join(stale) if stale else "vectors current")
        sys.exit(1 if stale else 0)
    for p, t in zip(paths, (text, inc)):
        p.write_text(t)


if __name__ == "__main__":
    main()
