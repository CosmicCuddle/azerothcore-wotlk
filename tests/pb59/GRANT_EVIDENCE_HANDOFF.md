# PB59 grant-evidence handoff (checker → custody startup gate)

Coordination #80 7311259341 (Codex), 7311796204 and 7313543529 (CS01). **Record format 2.**
**Dormant and pure.** There is no caller, and no SQL,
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
  - the observed `@@partial_revokes` and `@@lower_case_table_names`;
  - the observed, normalized `CURRENT_USER()`, which must be the audited writer;
  - whether `CURRENT_ROLE()` is `NONE` (it must be);
  - **this startup's nonce**: 16 random bytes the session issues before the audit runs;
  - the current Unix time;
  - a maximum age, at most **15 minutes**.

## Decision

| Record | `Decide` |
|---|---|
| well-formed, bound to every expected field (including profile, principal and this startup's nonce), fresh, `security = ACCEPTED` | **Accepted** |
| well-formed, bound, fresh, `security = REFUSED` | **Refused** |
| missing, malformed, `UNKNOWN`, stale, future-dated, bound to any other installation, realm, epoch, product, version, server, endpoint, schema pair or checker, or breaking READY ⇒ ACCEPTED | **Unverified** |
| invalid expectation (invalid scope, no clock, max age 0 or over 15 min, `partial_revokes` ON, lctn outside 0–2, an active role, malformed principal, zero or malformed nonce, malformed field, same schema twice) | **Unverified** |

Readiness never affects the decision. `ReadinessOf(record, expectation)` reports it separately, and only when
`Decide` is Accepted; otherwise it is Unknown.

## Trusted current-startup handoff (CS01 #80 7315402908)

Core must not accept arbitrary stored JSON. The producer side is modelled in
`tests/pb59/grant_evidence_handoff.py` (#151), as an in-process protocol between the startup session and an
isolated grant audit:

1. **Challenge.** The startup session issues one `Challenge` for this startup. It holds a random 16-byte nonce,
   the binding (scope, endpoint, character schema) and the context it observed on its own authenticated connection:
   `VERSION()`, `@@server_uuid`, `@@partial_revokes`, `@@lower_case_table_names`, the normalized
   `CURRENT_USER()` and `CURRENT_ROLE()`.
2. **One request.** The session hands the isolated audit exactly one `AuditRequest`, a capability. Only
   `Challenge.request()` creates one, and only once. The challenge seals only for that exact object, so a second
   request naming the same challenge cannot seal.
3. **Audit.** The audit:
   - freezes the attestation to canonical JSON bytes, and evaluates only a copy parsed from those bytes, so later
     mutation of the caller's data reaches neither the verdict nor the digest;
   - requires the attested profile and the single writer to equal the observed context, with no active role;
   - runs the exact checker bytes (hashed and executed from the same read);
   - refuses to deliver UNKNOWN facts;
   - seals the canonical record's hash into the challenge, at most once.
4. **Accept.** `challenge.accept(delivery, reobserved)` returns the record **at most once**, and any failure also
   consumes the challenge. `reobserved` is the session's **fresh** re-read of the same context on its
   authenticated connection, just before the snapshot. Any drift from the context frozen at issue rejects. It rejects:
   - a delivery for another challenge;
   - bytes that don't match the sealed hash (for example a forged REFUSED → ACCEPTED);
   - non-canonical bytes;
   - a replay;
   - binding drift since the audit.

   The session then calls `Decide(record, challenge.expectation(...))`.

**Serialization:** `request()`, the seal and `accept()` each take the challenge's lock, so exactly one of each
wins under contention. The native session must keep the same single-owner order: issue → request → seal → accept.

**Native acceptance precondition:** there must be no administrative grant or role change between issue and the
snapshot. Equal frozen and fresh reads on the same connection cannot see a concurrent GRANT, REVOKE or role change
by another account.

**Nonce ownership (to agree with Codex):** the startup session issues and consumes the nonce. Matching a nonce
alone is not single-use; `accept()` is.

**This is not cryptography.** There is no signing and no key: it is capability discipline inside one process.
Whoever holds the `AuditRequest` can seal one record, so the audit code is trusted as much as the session itself.
Across a process or storage boundary none of this holds, and a stored, unauthenticated record must not be treated
as trusted.

**Grant-change window.** Grants can change between the audit's reads and the startup snapshot. The protocol bounds
this window to one startup (one nonce, at most 15 minutes) but does not close it. Closing it needs one of:
- (a) running the audit and the snapshot synchronized on the same connection, with no administrative change in
  between; or
- (b) exclusive control of grant changes: no account able to GRANT, REVOKE or alter roles while custody is live.

Both are deployment and owner decisions.

## Cross-language vectors

`tests/pb59/grant_evidence_vectors.json` and `.inc` are generated on #151 by `grant_evidence_vectors.py` from the
real handoff, at checker blob `a33468f5`. A staleness check runs there, and the copies here are byte-identical.

The vectors are 20 cases: Accepted (3), Refused (1) and Unverified (16). They cover:
- stale, future-dated and exact-age records;
- the next startup's nonce, including a replayed refusal;
- lctn, principal, active role, `partial_revokes`, server, build, endpoint, epoch and checker mismatches;
- a cap exceeded;
- a format-1 record;
- a forged security value.

`tests/pb59/grant_evidence_vector_checks.cpp` replays them through `Decide` and `ReadinessOf`: **41/41** under g++ 13
ASan+UBSan, g++ -O2 and clang++ 18. Codex can use the same JSON for his record-parser tests.

## Freshness, replay and change (format 2)

- **Current-startup evidence.** The session issues a nonce for each startup, and the audit must echo it. Evidence
  from an earlier startup, or a replayed record, never matches, even inside the age bound.
- **Short bound.** The age cap is 15 minutes (it was 24 h). It only limits how long one startup may wait between
  its own audit and its snapshot. 24 h was an offline ceiling; it is not a live reuse window.
- **Change invalidation.** A grant change after the audit is not detected by this pure value. It is bounded by:
  the audit and the snapshot belonging to the same startup; the 15-minute cap; and the session re-observing the
  profile and principal at snapshot time. A change between the audit and the snapshot remains a residual window,
  and closing it needs the session to re-run the audit (see below).

## Trust boundary

- **The record is not authenticated.** Anyone who can write the record the session reads can forge one.
  Authenticity has to come from the record's storage and delivery path (session side) or from a signing scheme.
  Choosing a signing scheme is an owner decision; none is provided here.
- **`checker_blob` identifies the checker's bytes; it does not prove who ran them.** The emitter hashes the exact
  bytes it then executes, so the blob names the code that judged. It is still self-reported.
- **`attestation_digest` identifies the facts that were judged.** Core cannot re-check them. The digest supports
  audit and correlation only.
- **Facts depend on the endpoint.** Grant facts are only as trustworthy as the endpoint (U1–U5).

## Record fields (format 2)

These are the same names the Python emitter writes (`tests/pb59/grant_evidence_record.py` on #151).

| Field | Type | Rule |
|---|---|---|
| `format` | uint32 | `2` |
| `installation`, `realm`, `restore_epoch` | uint64, uint32, 16 bytes (32 lower hex in JSON) | `StoreScope::Valid()` |
| `product`, `version` | string | printable, no spaces; exact, e.g. `mysql`, `8.0.46-0ubuntu0.24.04.5` |
| `server_uuid` | string | lower-case 8-4-4-4-12 |
| `endpoint` | string | absolute socket path, ≤107 bytes, no empty, `.` or `..` component |
| `custody_schema`, `character_schema` | string | literal `[A-Za-z0-9_$]{1,64}`, and different from each other |
| `checker_blob` | string | 40 lower hex: the git blob of `grant_isolation_policy.py` that judged |
| `partial_revokes` | bool | must be false |
| `lower_case_table_names` | int | 0, 1 or 2, equal to the session's |
| `principal` | string | normalized `'user'@'host'`: the attestation's writer, equal to the session's `CURRENT_USER()` |
| `startup_nonce` | string | 32 lower hex, nonzero, equal to this startup's nonce |
| `attestation_digest` | string | 64 lower hex: SHA-256 of the canonical attestation JSON |
| `collected_at` | uint64 | Unix seconds, nonzero |
| `security` | enum | `ACCEPTED` / `REFUSED` / `UNKNOWN` (the checker's `evaluate()["security"]`) |
| `readiness` | enum | `READY` / `NOT_READY` / `UNKNOWN` (the checker's `evaluate()["readiness"]`) |

## Tests

`tests/pb59/grant_evidence_checks.cpp`: **130 checks** (93 for format 1, plus 37 for format 2).
They pass under g++ 13 with ASan+UBSan, g++ -O2 and
clang++ 18.

- **Mismatch:** each bound field mismatched, for both an ACCEPTED and a REFUSED record.
- **Freshness:** stale, future-dated and the exact boundaries; a stale refusal is Unverified.
- **Malformed records:** 24 malformed fields, including out-of-range enum values.
- **Paired malformed values:** the same bad value on both record and expectation never matches.
- **Invalid expectations:** 9 cases.
- **Readiness independence.**
- **The full security × readiness grid:** Accepted only from ACCEPTED, and Refused only from REFUSED.
- **Format 2:**
  - profile and context changes (lctn, principal, same user at another host, the next startup's nonce);
  - replay into a later startup, including a replayed refusal;
  - paired unsupported or malformed values (`partial_revokes` ON, lctn 5 and −1, zero nonce, malformed principals);
  - 11 new invalid expectations and 10 new malformed record fields;
  - a format-1 record is refused.

**Format-2 mutants:** 22, of which 15 are killed. The 7 survivors are one-sided validators: each new field is
validated on both the record and the expectation and then compared for equality, so removing one side alone
changes nothing.

**Format-1 mutants:** 28, of which 25 are killed. The 3 survivors are equivalent defense-in-depth checks:

- the record-side same-schema check (the expectation's own check plus exact equality covers it);
- the record's nonzero `collected_at` (zero is already stale);
- the explicit security enum range check (`default` in the switch is already Unverified).

## Still needed

- **Session side (Codex's lane, format evolution to agree first):**
  - building the `Record` from the stored audit;
  - building the `Expectation` from the live authenticated connection (`VERSION()`, `@@server_uuid`,
    `@@partial_revokes`, `@@lower_case_table_names`, `CURRENT_USER()`, `CURRENT_ROLE()`, the socket path) and a
    trusted clock;
  - issuing the startup nonce and consuming it once.
- **Owner decisions:**
  - whether the record must be signed, and with what key custody;
  - whether the session must re-run the grant audit itself at snapshot time, which closes the residual
    change window, instead of accepting an operator-produced record.
- **Trust in the facts:** grant facts are only as trustworthy as the endpoint (U1–U5). This handoff checks
  binding and freshness; it does not prove the facts.
- **Review:** independent review before any Core integration.
