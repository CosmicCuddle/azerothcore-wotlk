# PB59 grant-evidence handoff (checker → custody startup gate)

Coordination #80 7311259341 (Codex) and 7311796204 (CS01). **Dormant and pure.** There is no caller, and no SQL,
grants, connection or clock is involved. It is not wired into `InspectBeforeUpdates`.

## Interface

Codex's consumer is `StartupSession::CheckGrantIsolation(scope) -> GrantIsolation { Unverified, Refused,
Accepted }` in `PB59CustodyBoot.h`. A session implements it as:

```cpp
return PB59::Custody::GrantEvidence::Decide(record, expectation);   // PB59GrantEvidence.h
```

- **`record`** is the one record the operator's grant audit produced (see the fields below), or `nullopt` if
  there is none.
- **`expectation`** is what the session itself knows about the connection the snapshot will use:
  - the `StoreScope`;
  - product and exact `VERSION()`;
  - `@@server_uuid`;
  - the socket path;
  - the custody and character schema names;
  - the reviewed checker blob;
  - the current Unix time;
  - a maximum age, at most 24 h.

## Decision

| Record | `Decide` |
|---|---|
| well-formed, bound to every expected field, fresh, `security = ACCEPTED` | **Accepted** |
| well-formed, bound, fresh, `security = REFUSED` | **Refused** |
| missing, malformed, `UNKNOWN`, stale, future-dated, bound to any other installation, realm, epoch, product, version, server, endpoint, schema pair or checker, or breaking READY ⇒ ACCEPTED | **Unverified** |
| invalid expectation (invalid scope, no clock, max age 0 or over a day, malformed field, same schema twice) | **Unverified** |

Readiness never affects the decision. `ReadinessOf(record, expectation)` reports it separately, and only when
`Decide` is Accepted; otherwise it is Unknown.

## Record fields (format 1)

These are the same names the Python emitter writes (`tests/pb59/grant_evidence_record.py` on #151).

| Field | Type | Rule |
|---|---|---|
| `format` | uint32 | `1` |
| `installation`, `realm`, `restore_epoch` | uint64, uint32, 16 bytes (32 lower hex in JSON) | `StoreScope::Valid()` |
| `product`, `version` | string | printable, no spaces; exact, e.g. `mysql`, `8.0.46-0ubuntu0.24.04.5` |
| `server_uuid` | string | lower-case 8-4-4-4-12 |
| `endpoint` | string | absolute socket path, ≤107 bytes, no empty, `.` or `..` component |
| `custody_schema`, `character_schema` | string | literal `[A-Za-z0-9_$]{1,64}`, and different from each other |
| `checker_blob` | string | 40 lower hex: the git blob of `grant_isolation_policy.py` that judged |
| `collected_at` | uint64 | Unix seconds, nonzero |
| `security` | enum | `ACCEPTED` / `REFUSED` / `UNKNOWN` (the checker's `evaluate()["security"]`) |
| `readiness` | enum | `READY` / `NOT_READY` / `UNKNOWN` (the checker's `evaluate()["readiness"]`) |

## Tests

`tests/pb59/grant_evidence_checks.cpp`: **93 checks**. They pass under g++ 13 with ASan+UBSan, g++ -O2 and
clang++ 18.

- **Mismatch:** each bound field mismatched, for both an ACCEPTED and a REFUSED record.
- **Freshness:** stale, future-dated and the exact boundaries; a stale refusal is Unverified.
- **Malformed records:** 24 malformed fields, including out-of-range enum values.
- **Paired malformed values:** the same bad value on both record and expectation never matches.
- **Invalid expectations:** 9 cases.
- **Readiness independence.**
- **The full security × readiness grid:** Accepted only from ACCEPTED, and Refused only from REFUSED.

**Mutants:** 28 in total, 25 killed. The 3 survivors are equivalent defense-in-depth checks:

- the record-side same-schema check (the expectation's own check plus exact equality covers it);
- the record's nonzero `collected_at` (zero is already stale);
- the explicit security enum range check (`default` in the switch is already Unverified).

## Still needed

- **Session side (Codex's lane):** building the `Record` from the stored audit, and the `Expectation` from the
  live authenticated connection (`VERSION()`, `@@server_uuid`, the socket path) and a trusted clock.
- **Trust in the facts:** grant facts are only as trustworthy as the endpoint (U1–U5). This handoff checks
  binding and freshness; it does not prove the facts.
- **Review:** independent review before any Core integration.
