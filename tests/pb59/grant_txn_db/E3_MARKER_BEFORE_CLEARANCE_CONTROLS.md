# E3 marker settlement before clearance: focused controls and disposable DB acceptance on Core #255

These controls were prepared for CS01 #80 7547483865, before the E3 pin existed. They are a test-only child of #254
(`c58070be`, on Core #253 `3e67b968`). They follow Codex's E3 plan (#81 7518998284), which CS01 approved in
#81 7547406444.

Codex then published the exact E3 pin, **Core #255 `18f0e59cdf8682621be03d0bc28a2d2de1136d2c`**, for independent
acceptance (#80 7547803334). This branch merges that pin and binds the controls to it, with the expectations unchanged.
The only change to the inputs is that the clearance source now serves the retained marker bundle by prior approval
(`AdmissionSource::markers`). The pin also gained two controls: `marker_bundle_not_retained` and
`marker_bundle_wrong_signer`.

## Result on the exact pin

Run **`e255b`**:
- 9 cases, **834 checks, 0 failed**: 192 REFUSE, 185 POSITIVE, 82 LAYER, 24 FORGED, 10 HARNESS.
- Harness head `27fe36c1`, Core #255 `18f0e59c`.
- Command: `run_native_journal_acceptance.py --approval owner-approved:#80-7422774902 --allow-root-daemon --only <the nine e3_ cases>`.
- Evidence: `/root/pb59-custody-db-evidence/e255b`.
- `report.json` sha256 `e78fff9652aea5a76ed162e66e32bbfcf4179ea26f9e5366b5dedec3d00bb061`.
- Header blobs: ledger `dabb4c47`, marker transport `f08eaf47`, clearance transport `a9ad4534`, gateway `e699c85a`,
  owner `086d548f`, settlement authority `0256214a`.

The first run, **`e255a`** (harness `03fc0918`), had 867 checks with 4 failed. All four were harness defects, fixed in
`27fe36c1`:
- A forged clearance-purpose receipt was not encodable, because a `ClearRestart` spend needs its marker.
- The uncertain-spend sweep stopped at 24 attestation reads. A clearance reads the attestation 269 times.
- The other two failures were the record phases' exit status for those two cases.

What the run showed:
- **Every non-success prior disposition refuses before the worker opens.** Pending, missing, conflicting, held,
  unknown, unknown after success, and an unspent prior approval each return `Unconfirmed`. In each case:
  - the clearance's approval is unspent;
  - there is no `START TRANSACTION` on the clearer's session (only the fence's one bind probe);
  - custody, the root, the marker and the ledger are byte-identical.
- **Every mismatched receipt refuses the same way.** That covers another root, timeline, operator, review digest or
  purpose, a receipt with no retained bundle, a bundle signed by the wrong key, and a prior with another timeline or
  journal.
- **Exact success clears.** The worker opens (`START TRANSACTION`, 47 prepared executions), the clearance settles,
  and startup reaches `Ready`.
- **Concurrent same approval:** exactly one clears, there is one spend, and the chain reaches `Ready`.
- **Concurrent distinct approvals:** exactly one clears in both runs. See finding F1 for the loser.
- **Ledger lock:** while the ledger is locked, the clearance is refused, unspent and unopened. After the lock is
  released, it clears and reaches `Ready`.
- **Process restart after the marker:** startup is `Unresolved` and the clearance is refused. A settlement without
  the original observation is refused before any status statement, and the incident stays unresolved.
- **In-process restarts between each stage:** the gate stays closed (`Unresolved`) until the last settlement, a
  replayed clearance changes nothing, and the chain ends `Ready`.
- **Uncertain clearance spend:** limits 2 to 202 each left the clearance's spend committed with MySQL not cleared.
  - Limits 2 and 3 fail before `START TRANSACTION`.
  - Limits 4 to 202 fail inside the transaction and are rolled back.
  - Each time, custody and the marker stayed held, startup was `Unresolved`, the replay changed nothing, and the
    spend settled as `ExactStillHeld` (4).
  - At limit 303 (269 reads) the clearance cleared and reached `Ready`.
- **Historical clear-before-reconcile:** the marker settled after release is refused in both fence and retained modes.
  The receipt stays pending (1), the evidence is preserved, and startup stays `Unresolved`.

**Finding F1 (liveness, fails safe).** Two clearance approvals for the same marker can both spend.
- In `e255a` the loser's spend committed (spent 1), its MySQL transaction began, and it returned `Unconfirmed`
  without clearing.
- Its settlement was then `Refused`: custody had been released by the winner, so neither still-held nor success is
  observable.
- Startup stayed `Unresolved` with `PendingOrUnknown`, and nothing in the native path resolves it.
- In `e255b` the loser was refused before spending (SQLite busy), and the chain reached `Ready`.

So the outcome depends on timing. One clearance spend per prior marker receipt, enforced in the same ledger
transaction, or an explicit resolution for a superseded sibling, would close this. That is a design choice for
Codex and CS01, not a test change.

Not exercised:
- A clearance whose MySQL commit lands but is reported unconfirmed (the sweep's sampled limits skipped from 202 to
  303).
- The `attests` count in `LAYER_*` is recorded only when a limit is set.

## What was checked offline before the pin (no database)

| Check | Result |
| --- | --- |
| Compiles against #253 `3e67b968` (admission mode, `-Wall -Wextra -Werror`, syntax only) | Clean |
| Compiles against #244 `8c8cf0ef` headers (legacy mode) | Clean |
| Legacy preprocessed output compared with #251 | Same, apart from the `--list` and case-name filter |

## The E3 contract under test

- Only an exact durable `ExactSuccess` (5) for the prior marker's receipt admits a clearance. The receipt is resolved
  by the prior approval and must match the marker's root, timeline, operator, review digest and journal identity.
- That comparison and the clearance's one-use spend are one ledger write transaction.
- Missing, pending, held, conflicting and unknown dispositions leave the clearance's approval unspent and the MySQL
  worker unopened. "Unopened" means there is no `BEGIN` and no prepared execution on the clearer's session
  (performance_schema statement history). Every positive control checks that the worker did open, so the check is
  not vacuous.
- A clearance that ran before the marker was reconciled is not proof. Settling the marker after custody was released
  records nothing, and the incident stays unresolved.

## Labels

| Label | Meaning |
| --- | --- |
| `REFUSE_E3_*` | The refusal the E3 pin must give. |
| `POSITIVE_E3_*` | The sanctioned path, which must still succeed in the same case. |
| `LAYER_*` | Emitted only. It records the entry point's status, evidence reads, attestations and the clearer's statements. |
| `FORGED_*` / `HARNESS_*` | A fixture step: a ledger state written directly into the runner's disposable SQLite ledger, or a lock the harness holds. |

A refusal that clears the root after all stops the case (`*_case_stopped_root_cleared`), because every later control
would then run on a released root.

## Cases

| Case | Refusals | Positive control |
| --- | --- | --- |
| `e3_prior_marker_disposition_refusals_then_exact_success` | The marker's receipt in each state: pending (1), missing (0, FORGED), conflicting (2, FORGED), still held (4, FORGED), unknown (3, FORGED). After the real settlement: the prior names an unspent approval, and the resolution is made unknown (FORGED). Each FORGED state is restored straight after its control. | The marker settles to `ExactSuccess`, then a clearance clears, settles and reaches `Ready`. |
| `e3_prior_receipt_mismatch_refusals_then_exact_success` | The prior approval names a FORGED `ExactSuccess` receipt for another root, timeline, operator, review digest, or a clearance purpose. Each forged receipt has a retained bundle carrying the same altered spend, re-signed. Also refused: a success receipt with no retained bundle, the marker's own bundle with its spend signed by the review key, and the marker's own receipt with the prior's timeline changed or its journal (selection digest) changed. | The marker's own receipt clears, settles and reaches `Ready`. |
| `e3_concurrent_clearances_one_marker` | Two clearances, each with its own approval, are admitted at once. Only the entry-point calls run on worker threads. The loser does not clear, and the marker's receipt is unchanged. | Exactly one clears, the root clears once, and the winner settles. The loser's spend, its settlement and the final startup state are emitted. |
| `e3_concurrent_same_clearance_approval` | The same clearance approval is admitted twice at once. There is one spend. | Exactly one clears, its spend is the winner's, and it settles to `Ready`. |
| `e3_ledger_write_locked_at_clearance_spend` | While another writer holds `BEGIN IMMEDIATE` on the ledger, the clearance must refuse: unspent, and the worker unopened. | Once the lock is released, a clearance clears and reaches `Ready`. |
| `e3_process_restart_after_marker_before_settlement` | Two operating-system processes: the record phase records the marker and exits. In the clear phase (a new process), startup is not `Ready` and a clearance is refused. A settlement without the original termination observation does not commit, the receipt stays pending, and the incident stays unresolved. | (none: the incident must stay unresolved) |
| `e3_restart_between_each_stage_to_ready` | An in-process restart after the marker, after the marker's settlement, after the clearance and after its settlement. Startup is not `Ready` after each of the first three. A clearance is refused while the marker is pending, and a replayed clearance changes nothing. | Each stage resumes on fresh objects (the retained-mode settlement uses the termination observation retained before the restart) and ends `Ready`. |
| `e3_uncertain_clearance_spend_then_restart` | The lease attestation is withdrawn after N reads (HARNESS): N = 1 to 8, then 12, 18, 27, … up to 454, stopping at the first N that clears. Wherever the clearance's spend commits and its MySQL transaction does not: custody, the root and the marker are still held, startup is not `Ready`, and the replay changes nothing. | Each uncertain spend settles as `ExactStillHeld` (4). The first N that clears settles and reaches `Ready`. A commit that lands but is unconfirmed is settled as success. |
| `e3_historical_clear_before_reconcile_not_inferred` | The history is built from a FORGED success that admits a clearance and is then removed. The marker's own settlement after release, in both fence mode and retained mode with a fresh observation, must not record success. The receipt stays pending, the evidence is preserved, and startup is not `Ready`. | (none: no inferred proof) |

## Real versus simulated

| | |
| --- | --- |
| **REAL** | As for the #253 cases: MySQL 8.0 logins, grants and statement history; the exact entry points; `MySqlRecoveryFence`; `MySqlRecoveryStatusOwner::Settle` with a `RecoverySettlementAuthority`; `DurableApprovalLedger` on the runner's SQLite file; the startup gate; Ed25519. Also a second operating-system process, for the process-restart case. |
| **SIMULATED** | As for #253. In addition:<br>- the FORGED ledger states the native path cannot produce on demand;<br>- the in-process restart, which drops every object and session of the stage before and starts fresh ones while MySQL and the ledger file stay;<br>- the lease attestation withdrawn after N reads;<br>- the record's lease connection id, passed to the second process in a file beside the ledger (not secret). |

## Re-running

On this branch, which contains the exact E3 pin:

```
run_native_journal_acceptance.py --approval owner-approved:#80-7422774902 --allow-root-daemon \
  --root /root/pb59-custody-db-evidence/<short> --only <the nine e3_ case names>
```

Leave the expectations unchanged.

## Not covered

- E4 role and privilege design.
- Cross-process settlement.
- A crash after the SQLite commit and before the acknowledgement.
- Serializing external role revocation.
- A real mysqld or host crash.
- Offline repair of a historical incident, which is a separate owner review.
