# #243 pinned transport identity: DB acceptance (test-only child)

This is a test-only child of Codex #243 (`b9e2cd67`, on #242 `e0d9e538`). It is the follow-up to the #241 defect
that CS01 asked for in #80 7457976636, kept separate from the #240 child (#245). It merges only the #241 harness
(`a129fa9a`). Nothing under `src/` changes, and the #241 pin stays frozen. The runner now copies every PB59 player
header into the build, because #243's transports include more than the six #241 named.

## Real versus simulated

As in #241:
- **Real:** the exact #243 transports and public entry points on disposable MySQL 8.0.46, the operator, clearer and
  fence observer logins, and `events_statements_history_long`, `threads`, `INNODB_TRX` and PROCESSLIST.
- **Simulated:**
  - The session swap: the donor's socket is `dup2`ed onto the lease's descriptor in this process.
  - The donor's `CONNECTION_ID()` claim, which needs `SESSION_VARIABLES_ADMIN` granted to the operator for the case.
  - The primary attestation.

## What changed against #241

Baseline c243p ran the unchanged #241 suite on #243. It had 21 cases, 927 checks and 3 failed checks, all from one
case:

| #241 case | On #243 |
| --- | --- |
| `DEFECT_unfenced_identity_drift_before_commit_reports_recorded` | **Flipped.** The unfenced lease now pins `PS_CURRENT_THREAD_ID()` at BEGIN. The donor ran `Verify`, `CONNECTION_ID()` and `PS_CURRENT_THREAD_ID()`, and no COMMIT, and the record is `Unconfirmed`. The marker stayed uncommitted in the original session and is gone once that session ends. Renamed `fence243_unfenced_identity_drift_before_commit_refused`, with the refusal as its expectation. |
| `fence232_identity_drift_before_begin`, unfenced control | **Unchanged (CHARACTERIZATION).** The swap happens before BEGIN, so the pin is taken from the donor itself, and the donor records `RecordedDurably`. Only the separate fence, bound to the original thread before the swap, refuses it. |
| Every other #228 and #232 fence case, and the 5 #219 DEFECT controls | Unchanged. All pass. |

## New cases

| Case | Result |
| --- | --- |
| `fence243_identity_drift_after_begin_before_insert` | The swap happens after START TRANSACTION, once the review has consumed the approval, before the marker INSERT. **Unfenced:** the record is `Unconfirmed`. The donor ran 1 execution (the `PS_CURRENT_THREAD_ID()` check before the mutation), no BEGIN, no INSERT and no COMMIT. The original session is still in its transaction with 0 rows modified. The approval was spent. **Fenced:** the same. |
| `fence243_entry_point_binding_record_and_clear` | **A refused binding:** `RecordMySqlRestartGrantMarker` with a binding whose execution names another lease returns `Unconfirmed`, closes the lease and leaves approval B unconsumed. **Bound binding:** with `requirePhysicalFence` set, the record is `RecordedDurably`, then `ClearMySqlRestartGrant` with a binding gives `ClearedDurably`. Both executions confirm termination, and the root is cleared with its keys released. |
| `fence243_unfenced_identity_drift_before_commit_refused` | The flipped #241 DEFECT, described above. |

## Findings

1. **#243 closes the #241 defect.** An unfenced lease no longer reports a COMMIT that went to another session. The
   pin taken at BEGIN is checked before each mutation and before COMMIT, and a swapped session is refused at both.
2. **The entry points now take a fence.** A refused binding bars admission before any statement. A bound binding
   records and clears through the public calls (#241 finding 4 is resolved).
3. **Before BEGIN, only the fence helps.** Without a fence, the thread pinned at BEGIN is whatever session the
   handle has then. A swap before BEGIN is pinned as the lease (CHARACTERIZATION, retained).
4. **Late refusals still burn the approval.** A refusal after the review, before the INSERT or before COMMIT,
   leaves the approval spent and the outcome for reconciliation, as #243 states.
5. **Not covered at DB level:** an identity change between COMMIT and the after-COMMIT check. The harness has no
   hook between `mysql_commit` and that check. Codex's simulated C API test covers it.
6. **Simulated topology and swap mechanism.** There was no crash, 8.4 or failover work.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only fence243_unfenced_identity_drift_before_commit_refused,fence243_identity_drift_after_begin_before_insert,fence243_entry_point_binding_record_and_clear
```

RUNS_TABLE
