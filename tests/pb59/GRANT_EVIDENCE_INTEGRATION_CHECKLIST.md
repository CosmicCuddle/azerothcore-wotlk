# Grant-evidence handoff: native integration acceptance checklist

Coordination #80 7320163184. **This is a checklist, not an implementation.** No production code, grants, SQL or
native activation is added, and the frozen Core160 tuple is untouched.

It lists what the native startup integration (Codex's lane) must demonstrate before
`CheckGrantIsolation` may ever return Accepted from a real audit.

**Producer reference:** `tests/pb59/grant_evidence_handoff.py` on #151 `968761b6`.
**Consumer value:** `PB59GrantEvidence.h::Decide` here.
**Owner** is who must provide the evidence. **Evidence** names an existing reference test where one exists; every
row still needs native proof.

## A. Immutable startup context

| # | Requirement | Owner | Reference evidence |
|---|---|---|---|
| A1 | One `Challenge` per startup, issued by the startup session before the audit, holding a fresh random nonce | Codex | `test_nonces_are_random_per_startup` |
| A2 | The context is read once on the **authenticated startup connection** at issue (`VERSION()`, `@@server_uuid`, `@@partial_revokes`, `@@lower_case_table_names`, normalized `CURRENT_USER()`, `CURRENT_ROLE()`) and then frozen | Codex | `test_observed_context_is_a_copy` |
| A3 | That connection is the **custody writer** account (the format-2 principal) with no active role | Codex + owner | `test_principal_must_be_the_attested_writer`, `test_active_role_is_rejected` |
| A4 | The audit runs **in the same process** under that connection; no stored or external record is consumed | Codex | design; vectors are for parser tests only |
| A5 | Immediately before the snapshot, the session **re-reads** the context on the same connection and passes it to `accept`; any drift refuses | Codex | `test_fresh_reobservation_must_equal_the_frozen_context` |
| A6 | `Expectation` is built only from the challenge, plus the configured reviewed checker blob, the custody schema and a trusted clock | Codex | vector `accepted, ready`; `test_expectation_comes_from_the_challenge` |

## B. Administrative-change exclusion

| # | Requirement | Owner | Reference evidence |
|---|---|---|---|
| B1 | **No GRANT, REVOKE or role change** by any account between issue and the snapshot. Equal frozen and fresh reads cannot detect one | owner + deployment | none possible in-process; precondition documented |
| B2 | Either the audit and the snapshot run synchronized on the one connection under an administrative change freeze, **or** no live account can GRANT, REVOKE or alter roles while custody is live | owner decision | `GRANT_ISOLATION_POLICY.md` (only the dba role holds globals) |
| B3 | The audit-to-snapshot interval is within the cap (≤ 15 min; recommended much shorter) | Codex | vectors `exactly max age`, `stale by one second`, `max age over cap` |

## C. One-shot request, seal and accept

| # | Requirement | Owner | Reference evidence |
|---|---|---|---|
| C1 | Exactly one audit request per challenge; requests cannot be constructed elsewhere | Codex | `test_one_request_and_one_seal_per_challenge`, `test_direct_construction_is_refused` |
| C2 | The seal is accepted only from the exact issued request, at most once | Codex | `test_a_second_request_object_for_the_same_challenge_cannot_seal` |
| C3 | `accept` is single-use; any failure also consumes the challenge | Codex | `test_accept_is_single_use`, `test_a_failed_accept_also_consumes` |
| C4 | Issue → request → seal → accept is serialized by a single owner | Codex | `test_each_state_change_happens_under_the_challenge_lock`, contention tests |
| C5 | A delivery for another challenge, mutated bytes, or a replay into a later startup is refused | Codex | `ReplayAndChallengeTest`, `MutationTest`; vectors `next startup's nonce`, `replayed refusal…` |

## D. Refusal and missing-audit paths (fail closed)

| # | Condition | Required outcome | Reference evidence |
|---|---|---|---|
| D1 | The audit finds a violation | `Refused`. Startup must not proceed to custody writes | vector `refused grant` |
| D2 | Facts unknown or incomplete, or an unsupported profile | No delivery, so `nullopt`, which is `Unverified` | `test_unknown_or_incomplete_facts_are_never_delivered`, `test_attested_profile_must_equal_the_observed_connection` |
| D3 | The audit is missing, times out, or throws | `nullopt`, which is `Unverified`; never a default Accepted | `Decide(std::nullopt, …)` check |
| D4 | Any binding, freshness, principal, profile, checker or nonce mismatch | `Unverified` | 16 Unverified vectors |
| D5 | Readiness NotReady (for example a locked writer) with isolation Accepted | Isolation stays Accepted; the startup reports not-ready separately and does not write | vector `accepted, writer locked` |
| D6 | The `Unverified` and `Refused` paths go through the existing `InspectBeforeUpdates` abandon path (`BootStatus::Unconfirmed`) | Codex | to be shown natively |

## E. Shutdown and interruption paths

| # | Interruption | Required outcome | Owner |
|---|---|---|---|
| E1 | Shutdown or crash **before issue** | Nothing to clean up; the next startup issues a new challenge | Codex |
| E2 | Shutdown or crash **during the audit** (before the seal) | The challenge dies with the process. No record is persisted, so the next startup's nonce makes any leftover useless | Codex |
| E3 | Shutdown **after the seal, before accept** | No accept, so no decision and no snapshot. Nothing is persisted, and a restart issues a new challenge | Codex |
| E4 | Shutdown **after accept, before the snapshot** | No custody writes happened. On restart, the old record cannot satisfy the new nonce | Codex |
| E5 | Connection loss between issue and the re-observation | Re-observation fails, so `accept` refuses and the result is `Unverified`. Never reconnect and reuse the frozen context | Codex |
| E6 | No handoff state (challenge, request, sealed hash, record) is written to disk or a database | Codex | design requirement |

## F. Out of scope here, and still open

- **Authenticity across a process or storage boundary:** an owner decision on signing and key custody, if it is
  ever needed. The in-process model makes no cryptographic claim.
- **Endpoint trust:** the facts are only as trustworthy as the endpoint (U1–U5).
- **Independent review:** every count above is contributor-reported until independently rerun.
