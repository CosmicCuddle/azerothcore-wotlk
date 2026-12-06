# #232 fence enforcement: DB acceptance (test-only child)

This is a test-only child of Codex #232 (`be66d652`, child of #231 `a15cb1fb`), assigned in CS01 #80 7457273006.
It merges the #230 harness (`736b1722`, #228 plus the #219 controls). Nothing under `src/` changes. #230 stays
pinned to #228; its results are in `PHYSICAL_FENCE_DB_ACCEPTANCE.md`.

## Real versus simulated

| Real (MySQL 8.0.46, disposable) | Simulated |
| --- | --- |
| The exact #232 transports: `requirePhysicalFence`, `BindPhysicalFence`, and `Begin`/`Commit` re-reading `PS_CURRENT_THREAD_ID()` | The **session swap**. The test `dup2`s a donor session's socket onto the lease's descriptor in this process. This stands in for anything that changes the physical server session behind an unchanged client handle |
| The operator, clearer and observer logins; the public entry points `RecordMySqlRestartGrantMarker` and `ClearMySqlRestartGrant` | The donor's `CONNECTION_ID()` claim. It is possible only because the case grants the operator `SESSION_VARIABLES_ADMIN`; the operator roles do not hold it. The grant is revoked at the end of the case |
| `performance_schema.events_statements_history_long`, `threads`, `INNODB_TRX`, PROCESSLIST | The primary attestation (UUID and timeline), as in #230 |

The donor is a second login as the operator, with the same role, schema and timeouts, so `Verify` passes on it. The lease's
original session stays open behind a saved descriptor, so the HARNESS source's PROCESSLIST attestation keeps passing.
Only the transport's own checks stand between the donor and the lease.

Prepared statements leave no SQL text in performance_schema. The evidence is therefore the count and order of
statement events on the donor.

## Cases (run c232a: 21 cases, 927 checks, 0 failed)

The run contains the 6 new cases, the 10 #230 fence cases and the 5 #219 DEFECT controls. All #219 DEFECTs still pass.

| Case | Result |
| --- | --- |
| `fence232_gateway_absent_bind_refused` | The fence is required but never bound. The public marker and clearance entry points both return `Unconfirmed`, and the lease ran no statement but Quit. The transport refuses the same way. Approvals A, B and C are unconsumed. |
| `fence232_failed_bind_gates_admission` | The observer has no `threads` SELECT. The bind is refused and a second bind attempt is refused. The record is `Unconfirmed` whether the fence is required or not. A bind whose execution names another lease is refused, and gates the record. No approval is consumed. |
| `fence232_gateway_bound_record_and_clear` | The fence is required and bound. The marker is `RecordedDurably`, then the clearance on its own fenced clearer lease is `ClearedDurably`. Both executions confirm termination after close, and the root is cleared with its keys released. |
| `fence232_identity_drift_before_begin` | **Fenced:** the bind succeeds, then the donor (real ID 1292, claiming 1290) is swapped in. The record is `Unconfirmed`. The donor ran exactly two executions (`CONNECTION_ID()`, then `PS_CURRENT_THREAD_ID()`) and no BEGIN. Approval A is unconsumed. **Unfenced control:** the same swap without a fence. The donor runs START TRANSACTION and COMMIT, and the marker is `RecordedDurably`, written by the donor session (CHARACTERIZATION). |
| `fence232_identity_drift_before_commit` | The swap happens after the original session inserted its marker. That session still holds 1 uncommitted row. The record is `Unconfirmed`. The donor ran three executions (`Verify`, `CONNECTION_ID()`, `PS_CURRENT_THREAD_ID()`) and no COMMIT. When the original session ends, the marker is gone. Approval A was spent. |
| `DEFECT_unfenced_identity_drift_before_commit_reports_recorded` | The same swap without a fence. The donor ran `Verify`, `CONNECTION_ID()` and **COMMIT**, and the transport reports `RecordedDurably`. The marker was never committed: it stays uncommitted in the original session and disappears when that session ends. |
| `fence_observer_without_threads_select` (#230) | **Flipped:** the refused bind now gates the record (`Unconfirmed`, approval unconsumed). At #228 the record was `RecordedDurably`. |

Smoke run c232s covers `native_commit_records`, `writer_forged_journal_clears`, `clear_marker_approval_changed` and
`clear_ack_lost_applied`: 4 cases, 352 checks, 0 failed.

## Findings

1. **#232 closes the #230 wiring gap for fenced leases.** A required fence that is absent, or a bind that was
   attempted and failed, refuses before any statement or approval spend. This holds through the public marker and
   clearance entry points too.
2. **Physical identity is rechecked at BEGIN and at COMMIT.** A session claiming the lease's `CONNECTION_ID()` is
   refused at the `PS_CURRENT_THREAD_ID()` check. Before BEGIN nothing is spent. Before COMMIT the approval is
   already spent and nothing commits.
3. **Without the fence, the `CONNECTION_ID()`-only check accepts a swapped session (DEFECT, retained).** Before COMMIT
   it acknowledges a commit that never happened: `RecordedDurably` with no marker. Before BEGIN it does the whole
   record on the donor. Preconditions: the client handle's physical session must change, and the donor must hold
   `SESSION_VARIABLES_ADMIN`. Fencing is opt-in (`requirePhysicalFence` defaults to `false`), so any lease left
   unfenced keeps this exposure.
4. **The entry points take no fence.** `RecordMySqlRestartGrantMarker` and `ClearMySqlRestartGrant` build the
   transport internally. With `requirePhysicalFence` they can only refuse, so a fenced lease is reachable only by
   building the transport directly. Nothing in `src/` calls `BindPhysicalFence` yet.
5. **The approval is spent before COMMIT.** A refusal at COMMIT therefore burns it, as with every
   late refusal.
6. **The topology claims and the swap mechanism are simulated.** There was no second server, restart or failover.
   Neither crash, 8.4 nor failover work was attempted.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only fence232_gateway_absent_bind_refused,fence232_failed_bind_gates_admission,fence232_gateway_bound_record_and_clear,fence232_identity_drift_before_begin,fence232_identity_drift_before_commit,DEFECT_unfenced_identity_drift_before_commit_reports_recorded
```

c232a ran every `fence*` and `DEFECT_*` case.

| Run | Report sha256 | Head | Sources |
| --- | --- | --- | --- |
| c232a | `56e04c5fd01778e434b8b6e7579f4464f1f559ea50b539c7587ff0ac9a139094` | `2cbc14c2` | Case source blob `ded2cb85`. Connection header `c4a22b30`, fence `ac2d8ebf`, marker transport `1cf345a1` (= #232) |
| c232s | `47f06094920949525d74b98da22b6c948c2a709910d8b84e5c71843d2ceead5f` | | |
