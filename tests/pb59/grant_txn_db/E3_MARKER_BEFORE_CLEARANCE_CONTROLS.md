# E3 marker settlement before clearance: focused controls (prepared, not run)

These controls were prepared for CS01 #80 7547483865. They are a test-only child of #254 (`c58070be`), which runs on
Core #253 `3e67b968`. They state what the exact E3 pin must do, following Codex's E3 plan (#81 7518998284), which
CS01 approved in #81 7547406444.

**They have not been run against a database, and will not be until the exact E3 source pin exists.** #253 has no E3:
its clearance admission does not read the prior marker's ledger disposition. On #253 the `REFUSE_E3_*` labels would
therefore describe the gap instead of passing.

Constraints kept:
- #253, #254 and the predecessor pins are untouched, and the nine `admit253_*` cases are unchanged.
- No earlier suite was repeated.
- There is no competing source implementation, and nothing under `src/` changes.
- E4 (the writer role) is separate and is not here.

## What was checked offline (no database)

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
| `e3_prior_receipt_mismatch_refusals_then_exact_success` | The prior approval names a FORGED `ExactSuccess` receipt for another root, timeline, operator, review digest, or a clearance purpose. Also, the marker's own receipt with the prior's timeline changed, and with the prior's journal (selection digest) changed. | The marker's own receipt clears, settles and reaches `Ready`. |
| `e3_concurrent_clearances_one_marker` | Two clearances, each with its own approval, are admitted at once. Only the entry-point calls run on worker threads. The loser does not clear, and the marker's receipt is unchanged. | Exactly one clears, the root clears once, and the winner settles. The loser's spend, its settlement and the final startup state are emitted. |
| `e3_concurrent_same_clearance_approval` | The same clearance approval is admitted twice at once. There is one spend. | Exactly one clears, its spend is the winner's, and it settles to `Ready`. |
| `e3_ledger_write_locked_at_clearance_spend` | While another writer holds `BEGIN IMMEDIATE` on the ledger, the clearance must refuse: unspent, and the worker unopened. | Once the lock is released, a clearance clears and reaches `Ready`. |
| `e3_process_restart_after_marker_before_settlement` | Two operating-system processes: the record phase records the marker and exits. In the clear phase (a new process), startup is not `Ready` and a clearance is refused. A settlement without the original termination observation does not commit, the receipt stays pending, and the incident stays unresolved. | (none: the incident must stay unresolved) |
| `e3_restart_between_each_stage_to_ready` | An in-process restart after the marker, after the marker's settlement, after the clearance and after its settlement. Startup is not `Ready` after each of the first three. A clearance is refused while the marker is pending, and a replayed clearance changes nothing. | Each stage resumes on fresh objects (the retained-mode settlement uses the termination observation retained before the restart) and ends `Ready`. |
| `e3_uncertain_clearance_spend_then_restart` | The lease attestation is withdrawn after N reads (HARNESS), for N = 1 to 24. Wherever the clearance's spend commits and its MySQL transaction does not: custody, the root and the marker are still held, startup is not `Ready`, and the replay changes nothing. | Each uncertain spend settles as `ExactStillHeld` (4). The first N that clears settles and reaches `Ready`. A commit that lands but is unconfirmed is settled as success. |
| `e3_historical_clear_before_reconcile_not_inferred` | The history is built from a FORGED success that admits a clearance and is then removed. The marker's own settlement after release, in both fence mode and retained mode with a fresh observation, must not record success. The receipt stays pending, the evidence is preserved, and startup is not `Ready`. | (none: no inferred proof) |

## Real versus simulated

| | |
| --- | --- |
| **REAL** | As for the #253 cases: MySQL 8.0 logins, grants and statement history; the exact entry points; `MySqlRecoveryFence`; `MySqlRecoveryStatusOwner::Settle` with a `RecoverySettlementAuthority`; `DurableApprovalLedger` on the runner's SQLite file; the startup gate; Ed25519. Also a second operating-system process, for the process-restart case. |
| **SIMULATED** | As for #253. In addition:<br>- the FORGED ledger states the native path cannot produce on demand;<br>- the in-process restart, which drops every object and session of the stage before and starts fresh ones while MySQL and the ledger file stay;<br>- the lease attestation withdrawn after N reads;<br>- the record's lease connection id, passed to the second process in a file beside the ledger (not secret). |

## Running on the E3 pin

Merge the exact E3 pin into this branch and adapt only the entry-point calls if their surface changed, then run:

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
