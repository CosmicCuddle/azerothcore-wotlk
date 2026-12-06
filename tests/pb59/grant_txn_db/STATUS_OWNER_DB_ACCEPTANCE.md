# #240 status owner: DB acceptance (test-only child)

This is a test-only child of Codex #240 (`8c81b942`), assigned in CS01 #80 7457976636. It merges the #241 harness
(`a129fa9a`: #232 enforcement, #230 fence cases and #219 controls), so the raw-path DEFECT controls run with it.
Nothing under `src/` changes. The #241 pin is not part of this branch's head and stays frozen; the #243 follow-up is
separate.

## Real versus simulated

| Real | Simulated (HARNESS) |
| --- | --- |
| Disposable MySQL 8.0.46: the fenced worker's native marker record, the fence observer login (only `SELECT` on `performance_schema.threads`), a separate status observer login whose only privileges are `SELECT` on the 10 custody tables through its default role `pb59_status_ro`, plus `KILL`, `REVOKE` and `SET ROLE NONE` | **Caller authorization** (`AuthorizeRecoveryStatus`): a flag, which a case can clear at the evidence read or at the grant audit |
| The exact `MySqlRecoveryStatusOwner`, `DurableRecoveryStatusSource`, `RecoveryStatusReader`, `MySqlCustodyObserver`, native restart snapshot and `MySqlRecoveryFence` | **Retained-evidence store** (`ReadRetainedRecoveryStatus`): returns the bundle the case built, or nothing |
| `DurableApprovalLedger` on a real SQLite file. The runner creates a fresh file per case with Codex's `initialize_approval_ledger` (instance 61) | **Topology fence** (`CurrentStatusFence`) and the attested primary timeline (`0x7E…`, token 7). There is one server; nothing was restarted or failed over |
| Ed25519 over OpenSSL for the review, spent approval, intent and witness signatures | **Signing keys**: public deterministic fixture seeds (18–23), as in Codex's unit tests |
| The grant audit (`CheckReadOnlyGrantAndSchema`) is a real query, run as root, of `TABLE_PRIVILEGES`, `SCHEMA_PRIVILEGES`, `USER_PRIVILEGES` and `mysql.default_roles` | The native marker's approval source (`pb59_test_restart_approval`), as in every earlier native case |

The evidence describes the attempt the case really ran:
- `spent.lease` is the worker's bound execution, and the marker was recorded under approval `D`.
- `D` is the SHA-256 of the exact `EncodeRestartReview` bytes. The encoding leaves out the digest, so it is computed
  once with a placeholder.
- The materialization repeats the journal the setup phase wrote (sealed and selected `{777, 778}`, plan serial 28).

Every `Inspect` uses a new owner with a new status connection. After each call the case checks:
- the second `Inspect` on the same owner is refused;
- no session of the status login remains;
- the status thread's statements and server errors, from `events_statements_history_long`.

## Cases

| Case | Result |
| --- | --- |
| `status240_owner_matching_record` | The fenced marker records under `D`, then the worker's termination is confirmed. `Inspect` returns `MatchingDurableSuccess` after 1 evidence read and 1 grant audit (`10\|10\|0\|0\|1`). The status thread ran a `REPEATABLE READ`, `START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY`, prepared reads and `ROLLBACK`: no COMMIT and no server errors. Custody rows are byte-identical before and after. The ledger receipt stays `ExactPendingSpend`, so status reconciles nothing. |
| `status240_ack_lost_applied_outcome_vs_termination` | The fault proxy swallows the COMMIT reply. The record is `Unconfirmed`, the marker is present and termination is confirmed. `Inspect` returns `MatchingDurableSuccess`. |
| `status240_ack_lost_not_applied_outcome_vs_termination` | The proxy drops the COMMIT before the server. The record is `Unconfirmed`, the marker is absent and termination is confirmed. `Inspect` returns `StillHeld`. |
| `status240_wrong_or_revoked_caller` | Each refusal below gives `ConflictingOrUnknown`. **Wrong caller:** 0 evidence reads, 0 audits and no status statement. **Revoked at the evidence read:** 1 read, 0 audits and no status statement. **Revoked at the snapshot:** the full read-only snapshot runs (48 statements), then the result is discarded. **Topology fence lost at the audit:** no status statement. **Real `REVOKE` of `SELECT` on `pb59_custody_restart_marker` after the audit accepted:** the observer's engine check now sees 9 custody tables, so it stops right after `START TRANSACTION`, before any custody read. The same login sees 9 tables and gets 1142 reading the marker. **Next audit:** it sees `9\|9\|0\|0\|1` and refuses before any statement. **`SET ROLE NONE` on the status session:** the identity check fails after 1 execution. The positive control, after the re-grant, returns `MatchingDurableSuccess`. |
| `status240_ledger_receipt_mismatch` | Each refusal below gives `ConflictingOrUnknown`, with no audit and no status statement: **No receipt** (ledger `Absent`). **The spend changed in one field (`expiresAt`) and re-signed by the spender** (the ledger reads it as `ConflictingSpend`). **A tampered spent-approval signature.** **A review key other than the pinned one.** **A ledger handle with another instance ID.** **A trigger added to the SQLite ledger.** The positive control returns `MatchingDurableSuccess`. |
| `status240_observer_loss_closure_sharing` | Each refusal below gives `ConflictingOrUnknown`. **Status observer killed before the call:** after the audit, its identity read fails. **Status settings claiming the fence observer's connection ID:** refused at the terminal check, with no audit. **Status settings claiming the worker's connection ID:** refused before the audit. The positive control returns `MatchingDurableSuccess`. **Fence observer killed:** termination can no longer be confirmed, so refused with no audit. |
| `status240_missing_evidence_live_or_unbound_worker` | No marker is recorded. Each refusal below gives `ConflictingOrUnknown`: **no evidence**, **no intent**, **no witness**, **the bound worker still live** (no audit, no statement), and **a fence that never bound the execution**. After the worker closes without recording, termination is confirmed and `Inspect` returns `StillHeld`. Approval `D` is unused. |

## Findings

1. **The composition holds on a real server.**
   - Only a real fenced execution with confirmed termination, an exact SQLite receipt, Ed25519-valid evidence, an
     authorized caller and an audited read-only login reaches the snapshot.
   - The answer comes from custody rows, not from termination. Both proxy outcomes terminate. The applied COMMIT
     reads `MatchingDurableSuccess` and the dropped one reads `StillHeld`.
2. **Refusals happen before the snapshot, except two.** Wrong or late-revoked callers, ledger mismatches, bad
   signatures, missing evidence, a live worker, a lost or shared observer and an unbound fence are all refused before
   any status statement. There are two exceptions:
   - A caller revoked during the snapshot runs the whole read-only snapshot, and its result is then discarded.
   - A table grant revoked after the audit opens the read-only transaction and stops at the engine check.

   Nothing is written in either case.
3. **Status is observational.** Custody rows are unchanged and the ledger receipt stays pending. Each call closes
   its status connection, and every owner refuses a second `Inspect`.
4. **The grant audit is the authority's job.** The owner trusts `CheckReadOnlyGrantAndSchema`. When the privileges
   drift after the audit, the server stops the read. `information_schema` hides the revoked table, so the engine
   check counts 9 and refuses, and a direct read gets 1142. The identity check stops a session whose role
   was changed.
5. **Simulated:** caller authorization, the retained-evidence store, the topology fence and the timeline, and the
   signing keys. There was no production grant, crash, 8.4 or failover work.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only status240_owner_matching_record,status240_ack_lost_applied_outcome_vs_termination,status240_ack_lost_not_applied_outcome_vs_termination,status240_wrong_or_revoked_caller,status240_ledger_receipt_mismatch,status240_observer_loss_closure_sharing,status240_missing_evidence_live_or_unbound_worker
```

c240a ran every `fence*`, `fence232_*`, `DEFECT_*` and `status240_*` case.

| Run | Result | Report sha256 | Head |
| --- | --- | --- | --- |
| c240t | The 7 status cases: 445 checks, 0 failed (first pass) | | `19c8a7c3` |
| c240a | 28 cases, 1402 checks, **2 failed**: the 1142 expectation after a table `REVOKE` was wrong (the engine check refuses first) and that case's exit status | `c364357eef3f2a92f8b7be16695b238ecf73d5b12ee0d338f38db4ce003890a8` | `43ec4e1b` |
| c240b | 28 cases, 1404 checks, 0 failed | `98caf748b1db4be6a16b425f8f321c6ac9546e84c9711dd233c2b9ef50717c86` | `6023a902` |
| c240s | Smoke: `native_commit_records`, `writer_forged_journal_clears`, `clear_marker_approval_changed`, `clear_ack_lost_applied`. 4 cases, 352 checks, 0 failed | `531dd36ab45780b1df39a8fbce6ccf87ab72d2235101b8bdbab3fbaeaa2a945b` | `6023a902` |

`src/` at `6023a902` is identical to `8c81b942`. Case source blob `ea924f17`. Exact blobs: status owner
`fc30c33c`, durable status `bc1939ca`, status session `6335d2a4`, custody observer `12855db5`, approval ledger
`acf3bb61`.
