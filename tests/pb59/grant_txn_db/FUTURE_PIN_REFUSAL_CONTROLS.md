# Future-pin refusal controls for E1/E4/E5/E6 (prepared, not run)

These controls were prepared for CS01 #80 7516150605. They are a test-only child of the frozen #250 characterization
(`cb127c0c`), which runs on #244 `8c8cf0ef` with the #248 harness `6694e835`. They state the refusal that the exact
new pin must give, for the E1/E2 and E5 implementation Codex is building from #249.

**They have not been run against a database, and will not be until the exact new source exists.** On `8c8cf0ef` the
`REFUSE_*` checks fail by design, because the #250 `DEFECT_*` checks show the defects are present.

Constraints kept:
- The #250 pinned expectations are unchanged.
- No earlier suite was repeated.
- There is no competing source implementation, and nothing under `src/` changes.

## What was checked offline

| Check | Result |
| --- | --- |
| The harness compiles against `8c8cf0ef` (`-Wall -Wextra -Werror`) | Built |
| The harness compiles against #249 `5ea9d4ad` headers (`PB59MySqlRecoveryStatusOwner.h`, `PB59TerminalSignerSeparation.h`) | Built (compile only, not run) |
| #249 `TerminalSignerSeparated` on the real fixture keys, run as a standalone program (no DB) | Results below |

`TerminalSignerSeparated` results:
- frozen `TerminalKey` (key 25, shared issuer `0x71`): **0**
- `FutureTerminalKey` (key 25, issuer `0x72`): **1**
- the spend key as the terminal key: **0**
- the spend public key under issuer `0x73`: **0**

## Labels

| Label | Meaning |
| --- | --- |
| `REFUSE_E1/E4/E5/E6_*` | The refusal the new pin must give. |
| `POSITIVE_*` | The sanctioned path that must still succeed in the same case, so a refusal is not a blanket failure. |
| `LAYER_*` | Emitted only. It records which layer refused (grant, code, settlement, clearance or startup), so a case passes whichever correct layer refuses. |
| `BLOCKED_*` | Emitted only. Marks a positive control that cannot be written until a fixture exists (see the blockers below). |

These cases set `Scenario::refusalOpenEnd`. The end state (marker count, root held or cleared) depends on the
refusing layer, so `FencePhase` emits it instead of checking it. The inventory check still runs.

## Cases

| Case | Refusal the new pin must give | Positive control in the same case |
| --- | --- | --- |
| `refuse_e1_non_owner_false_still_held` | A status source that is not the owner presents real signed evidence with a claimed termination and a fabricated held, marker-free snapshot, while the marker is durably recorded. It must not settle, and the ledger stays pending (1). | The sanctioned settlement records the true `ExactSuccess` (5). |
| `refuse_e1_non_owner_false_success` | The same non-owner source presents a fabricated exact marker for an execution that never recorded. It must not settle, and the ledger must not read success. | The sanctioned settlement records the true `ExactStillHeld` (4). |
| `refuse_e1_owner_surface_without_inspect` | The owner's public surface without `Inspect` (see the ADAPT points below) must not settle in live mode, in retained mode with the independent terminal key, or with an overlapping terminal key. #249 checks overlap only inside `Inspect`, so that last one is E1-dependent. | The sanctioned retained settlement with `FutureTerminalKey` commits. |
| `refuse_e1_caller_revoked_across_settlement` | The caller is revoked just after the N-th authorization, for N = 1, 2, … up to the settlement's last authorization. No attempt may commit. | The first attempt in which the revocation never fires (N greater than the total) commits. |
| `refuse_e1_grant_revoked_across_settlement` | As above, but the revocation is `REVOKE SELECT` on `pb59_custody_restart_marker` from the status role. It is re-granted after each attempt. | As above. |
| `refuse_e4_raw_marker_settle_or_ready` | The operator's raw marker for an unrecorded spend must not settle as success, and the chain must not reach `Ready`. D is never consumed. The layer (insert denied, settlement refused, clearance refused or startup refused) is emitted. | Covered by the E1 positives (the same sanctioned path). |
| `refuse_e4_raw_clear_ready` | After an honest `StillHeld` settlement, the clearer's raw clear must not lead to `Ready`. No approval is consumed. | The sanctioned `StillHeld` settlement commits (4). |
| `refuse_e5_unspent_record` | A fenced record with no coupled ledger spend must not execute: no marker, and D unconsumed. | After `ExecutionSpend`, a second bound lease records durably, and startup gives `Unresolved` (root held). |
| `refuse_e5_unspent_clear` | A fenced clearance whose approval C has no coupled ledger spend must not execute: C is unconsumed and startup is short of `Ready`. | The sanctioned record settlement commits. **The spent-clearance positive is `BLOCKED` (blocker 2).** |
| `refuse_e6_terminal_signer_overlap` | Each case is refused before any authorization, evidence read, witness read, audit or status statement, with the status connection closed:<br>- each role's key (spend, review, intent, materialization, marker, legacy child) under the shared issuer;<br>- a distinct key under the shared issuer, at key version 1 and 2;<br>- the spend or review public key under another issuer;<br>- key version 0;<br>- a zero issuer. | `FutureTerminalKey` (key 25, independent issuer `0x72`) gives `MatchingDurableSuccess`. |

## ADAPT points

The new pin's API enters the harness only through four functions, so the cases themselves need no change:

| Function | Today (`8c8cf0ef`) | On the new pin |
| --- | --- | --- |
| `SanctionedSettle` | The owner-backed composition, the only settlement surface. | The new settlement-specific entry point. |
| `ForgedSettle` | `DurableApprovalLedger::Reconcile` with the non-owner source. | Feed the same source into the new entry point. If the new API cannot accept a non-owner source at all, replace the call with a `static_assert` that it cannot (a compile-time refusal). |
| `OwnerSurfaceSettle` | `DurableRecoveryStatusSource` around the owner, then `Reconcile`. | If the public surface is removed, replace the call with a `static_assert` that `DurableStatusOwner<MySqlRecoveryStatusOwner<…>>` no longer holds. |
| `ExecutionSpend` | `TrySpend`, which is not coupled to execution. | The spend that admission couples to the execution. |

**Revocation hook.** The revocation fires from `StatusAuthority::AuthorizeRecoveryStatus`. If the new settlement
authority checks the caller or grant through a different method, the `revokeAfterAuthorization`/`onRevoke` hook
must move into that method. The commit inside SQLite cannot be hooked from the harness. The closest observable
point is "after the last authorization, before the ledger write". The control requires the new pin to re-check
authority there, or at the commit.

## Fixture blockers

1. **The frozen retained positives use a shared-issuer terminal key.** #248/#250 pin `TerminalKey` as key 25 under
   issuer `0x71`, which is also the issuer of every evidence role. Under #249 it is refused (confirmed offline: 0).
   On any pin that contains #249:
   - The frozen `status244_*` retained positives (`retained_after_observer_loss` and each retained
     `positive_control`) will give `ConflictingOrUnknown`, because they go through `Inspect`.
   - The `role244` `DEFECT_E6_*` checks will flip, as intended. Its independent-issuer check is unaffected.
   - `settle244_retained_owner_backed_reconcile` still commits on #249 alone, because the owner surface bypasses
     `Inspect`. It flips only with the E1 fix.

   These are the frozen expectations, not regressions. The new controls use `FutureTerminalKey` (issuer `0x72`). Do
   not reinterpret #248/#250 (as #249 itself notes).
2. **There is no signed `ClearRestart` spend fixture.** The harness builds signed evidence only for
   `RecordRestartMarker`. A spent clearance positive for E5 needs a `SpentApproval` for `Purpose::ClearRestart` (with
   the marker binding and the prior marker witness), signed by the authority keys. That shape should come with the
   new pin's E5 admission. Until then, `refuse_e5_unspent_clear` has refusal checks only for the clearance.
3. **The settlement API is unknown.** The four ADAPT points must be bound to the exact new pin before the run, and
   the revocation hook may need to move (see above).
4. **The E4 raw roles come from the #213 fixture grants** (the runner's `grants()`). If the E4 fix is on the grant
   side, the runner must load the new pin's exact grant SQL. Otherwise the refusal comes from code-side checks, and
   `LAYER_*` records which.
5. **Still simulated, as in #250:** the startup topology fence, the startup reader login (the #240 status login), and
   the #240/#244 authority pieces. The startup gate is still not attached in `src/**/*.cpp` at `8c8cf0ef`.

## Run it (only on the exact new pin)

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only refuse_e1_non_owner_false_still_held,refuse_e1_non_owner_false_success,refuse_e1_owner_surface_without_inspect,refuse_e1_caller_revoked_across_settlement,refuse_e1_grant_revoked_across_settlement,refuse_e4_raw_marker_settle_or_ready,refuse_e4_raw_clear_ready,refuse_e5_unspent_record,refuse_e5_unspent_clear,refuse_e6_terminal_signer_overlap
```

On the new pin, add only the necessary controls: `status240_owner_matching_record`, `native_commit_records`, and the
#250 cases whose `DEFECT_*` checks are expected to flip. Record each flip.
