# PB59 #208 exact MySQL session bounds on a disposable MySQL (test-only, owner-approved)

The owner asked for Core #208 to be tested further, and for the remaining recovery test gaps to be covered (#80).
CS01's list (#80 7440169282, #68 7440166192):
- exact #208 session drift and pool-reset tests;
- a real child-attempt refusal test, with mutation detection;
- evidence for the six other guards that survived alone on #206;
- the persisted-journal readback child and the provenance and privilege boundary, when that code exists;
- a separate plan for crash/restart, MySQL 8.4 and restore/failover, without running any of it.

**Pin.** This branch is a child of [Core #208](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/208)
`3a7f22905939f1f4d3fdda0cde54cc49db9f6b9a`, whose parent is #206 `c4cb2d1b`. The #209 harness (`d0bc75b7`) is
merged in. Nothing under `src/` differs from #208. The readback child [Core #210](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/210)
gets its own follow-up.

**Fixture-only evidence.** As on #209, every journal, marker and approval here is fixture-only, and none is an
authentic committed selection. The review and approval sources are harness stand-ins. No production database, grant,
SQL or activation was touched.

## What changed in the harness for #208

- The writer, marker and clearance all take `MySqlCustodySessionSettings{custody schema, Characters schema, account,
  role, metadata wait, row wait}`. The harness passes the exact principal and role and the fixture bounds of 2 s.
- **The writer now needs a role.** `CURRENT_ROLE()` reads `NONE` for an account without one, and #208 refuses `NONE`.
  So the writer's grants moved, unchanged, to a new role `pb59_writer_role`, which is the writer's default role.
- Every writer lease is handed over with both bounds set to 2 s, as #208 requires.
- `grant_txn_session.h` gains an optional pool reset after set-up and keeps the writer's handle, so a case can drift
  the writer's own session. **Only `native_journal_case.cpp` uses the new settings.** The older drivers that include
  this header (`grant_txn_db_case.cpp`, the recovery-marker drivers) are not adapted to #208, and are not run here.
- A drift is applied on the lease's own connection, between its statements:
  - row wait or metadata wait set to 5 s;
  - `SET ROLE NONE`;
  - `sql_mode = ''`;
  - `USE acore_characters`;
  - `mysql_reset_connection` (a pool reset: rolls back and resets every session setting);
  - `mysql_change_user` to `acore_world`.
- **Where each drift fires:**
  - the writer: after every item and the journal are staged, just before commit;
  - the marker: after its INSERT, detected by `INFORMATION_SCHEMA.INNODB_TRX.trx_rows_modified`;
  - the clearance: after all three clearance writes, at `trx_rows_modified >= 5`.
- InnoDB caches `INNODB_TRX` for up to 100 ms, so the harness sleeps 120 ms before each read. That sleep runs on every
  operator check until the drift fires. It is why the drift cases take 4.3 s (marker) and 5.5 s (clearance).

## Results

Run `c208a` at `2058ca06`: **133 cases, 9,410 checks, 0 failed.** Then `c208b` at `8da26bb3`, with the three
role and principal controls added: **136 cases, 9,566 checks, 0 failed**, report sha256 `d82f21a3…`. Evidence is
under `/root/pb59-custody-db-evidence/`.
`release_acceptance` is false.

### Writer: settings that differ at hand-over (refused before any evidence lock)

| Case | Result |
|---|---|
| `grant_row_wait_mismatch_at_start` (3 s) | Refused; 0 items, journal `0\|0`, verified absent |
| `grant_metadata_wait_mismatch_at_start` (3 s) | Refused; the same |
| `grant_role_inactive_at_start` (`SET ROLE NONE`) | Refused; the same |
| `grant_other_role_expected_at_start` (own role active, settings name another real role) | Refused; the same |
| `grant_not_strict_at_start` | Refused; the same |
| `grant_wrong_schema_at_start` (`USE acore_characters`) | Refused; the same |
| `grant_wrong_principal_at_start` (settings name another account) | Refused; the same |
| `grant_pool_reset_before_handoff` | Refused; the same |

### Writer: drift after everything is staged (Unconfirmed, lease closed, rolled back)

`grant_{row_wait,metadata_wait,role,strict,schema}_drift_before_commit`, `grant_pool_reset_before_commit` and
`grant_principal_change_before_commit` all return **Unconfirmed**. In each one:
- the lease is closed;
- 0 items are durable;
- the journal is `0|0`;
- the verified-absent route confirms nothing committed.

The pool reset rolls the transaction back by itself. The other drifts leave the transaction open. In every case the
second `Verify` refuses to commit, and the close rolls the transaction back.

### Marker: drift after the INSERT (Unconfirmed, no marker)

`marker_{row_wait,metadata_wait,role,strict}_drift_before_commit`, `marker_pool_reset_before_commit` and
`marker_operator_drift_before_commit` all return **Unconfirmed**. In each one:
- there are 0 markers;
- the root, owner and keys are still `1|3|1`;
- the inventory is unchanged;
- the lease is closed.

`marker_operator_drift_before_commit` keeps every session setting. Only the operator the source reports changes after
the INSERT. The core's `Current()` reads the operator again right after the INSERT and refuses. #208's commit check on
the stored `_operator` is a second guard behind it (see the mutants).

### Clearance: drift after all three writes (Unconfirmed, then a fresh lease clears)

In `clear_{row_wait,metadata_wait,role,strict}_drift_before_commit` and `clear_pool_reset_before_commit`, the first
attempt returns **Unconfirmed**:
- the root is uncleared;
- the owner and keys are `1|3`;
- the inventory, journal and marker are byte-for-byte unchanged.

A fresh lease with fresh approval D then returns **ClearedDurably**:
- the root has `resolved_by = pb59_restart_clearer@localhost`, resolution 3, and evidence D;
- the owner and keys are `0|0`;
- boot reads `Ready`.

Approvals consumed: A, C and D.

### Marker lease: settings that differ at hand-over (refused before the approval is read)

These cases are refused at `Open`, and the approval is never consumed:
- the #207 and #206 cases: lock wait, role not active, not strict, reconnect on, wrong principal (`acore_world`),
  wrong default schema, lease id, pool reset, in transaction, autocommit off;
- `row_wait_mismatch_refused_at_open`, which replaces #206's `row_lock_on_store_not_attested`. #208 removes the
  zero-bound exception, so a mismatched row wait now refuses in under 1 s, before any lock;
- **new:** `session_other_role_expected` and `session_other_principal_expected`. The operator is connected with its
  own privileged default role, but the settings name the clearance role or the clearer account.

### Child (recovery) attempt negative controls

| Case | Set-up | Result |
|---|---|---|
| `marker_child_attempt_by_writer` | After the grant, the **exact Writer** reserves a recovery attempt under the root (`ReserveRecoveryAttempt`) and inserts its evidence (`InsertRecovery`). The child is attempt 2, kind 2, with members 101, 102 and 103 | Marker **Unconfirmed**; 0 markers; root, owner and keys `1\|3\|1`; approval A consumed |
| `clear_child_attempt_present` | After the marker records, root replays the same child rows. The harness checks them against the fixture `1,2,2,1,1,500,11,12,13,14,16,0,1,1,3\|101,102,103`, the rows the Writer produced | Clearance **Unconfirmed**; root uncleared; owner and keys `1\|3`; approval C consumed |

Both refusals happen after the review is served, so the one-use approval is consumed. This matches decision 4 in #68
7440166192.

## Mutants

`native_journal_mutants.py` can now apply several edits, across several headers, in one mutant. The runner accepts a
repeated `--override`, and `--mutants` selects a subset. Each mutant runs on its own disposable instance, with the
positive cases `native_commit_records` and `clear_after_marker`. A mutant is caught when a check fails and both
positive cases still pass. Final run: `c208m5` at `8da26bb3`.

**38 mutants: 28 caught, and the 10 survivors are all expected.** In no mutant run did a positive case break.

| Mutant | Result |
|---|---|
| `session_{schema,principal,role,metadata_wait,row_wait,strict}_unattested` (each comparison in `Verify`) | all caught: 8 to 32 failed checks each, across the writer start, writer, marker and clearance drift cases and the marker-lease controls |
| `writer_begin_unverified` | caught: all seven writer start cases commit |
| `writer_commit_unverified` | caught: all seven writer drift cases commit (40 checks) |
| `lease_open_unverified` | caught: the marker-lease and clearance-lease mismatch cases |
| `lease_commit_unverified` | caught: the marker and clearance drift cases |
| `marker_commit_operator_unchecked` | survived, expected: the core's `Current()` refuses first |
| `pair_marker_operator_binding` (the commit check and the core's comparison; the operator is still read) | **caught**: the marker records under a drifted operator |
| `session_zero_bounds_valid` (`Valid()` accepts a 0 wait) | survived, expected: MySQL's minimum for both waits is 1, so `Verify` can never match 0 |
| `marker_children_uncounted` | **caught**: `marker_child_attempt_by_writer` records a marker |
| `clear_children_uncounted` | **caught**: `clear_child_attempt_present` clears (#206's coverage gap is closed) |
| the 15 #206 mutants still present on #208 | 11 caught, 4 expected survivors (below) |

### The six guards that survived alone on #206

Each guard that survives alone is caught once its backups are removed too. That shows the backups are real and
named, not luck.

| #206 survivor | Backed up by | Evidence on #208 |
|---|---|---|
| role unattested | the role grants nothing without it | the check is now in `Verify`. `session_role_unattested` is **caught alone**, by the new controls (`grant_other_role_expected_at_start`, `session_other_role_expected`: own privileged role active, settings name another real role) and by every role drift after staging (`SET ROLE NONE` does not undo writes already made, so only `Verify` refuses the commit) |
| principal unattested | the world principal has no custody privileges | `session_principal_unattested` is **caught alone**, by `grant_wrong_principal_at_start` and `session_other_principal_expected`. A principal change mid-transaction (`mysql_change_user`) also resets the session and rolls back, so that case does not depend on the check |
| member position unchecked | strictly increasing GUIDs, then the digest recompute | alone: survives. With GUID order: **still survives**, because swapping positions also changes the order the digest is recomputed over. With GUID order and the digest recompute: **caught** (`members_reordered` records) |
| connection id unchecked at `Begin` | `Healthy()` compares the lease id with the client thread id | the pair is **caught** (`session_lease_id_mismatch` consumes the approval instead of refusing at `Open`) |
| writer commits without journal | four layers | each step survives: alone; with `FailWrite`'s invalidate; plus the `ProtectedGrantWriter` short-circuit; plus `Healthy()`'s `mysql_errno`. Remove the connection's own invalidate on a failed statement as well, and it is **caught**: items commit with journal `1\|1` (member insert fails) or no journal (insert revoked) |
| clearance review operator unchecked | `Execute`, the marker read, the commit and the core's `Current()` | removing all six operator comparisons is **caught** (`clear_review_operator_mismatch` clears) |
| (children uncounted, the coverage gap) | none | both counts are now **caught alone** by the real child controls |

## Open items (not resolved by #208)

These are production blockers, not test failures. CS01 kept them open in #68 7440166192.
1. **A writer-forged journal still clears end to end** (#209 finding 1). The writer principal supplies the plan
   serial. Closing this needs independent, authenticated intent and commit provenance. Codex is designing it.
2. **The clearance role's privileges are not row-scoped** (#209 finding 2). On every clear phase here, a bare
   `DELETE` outside the entry point still removes another root's 3 keys (rolled back). This needs a trusted,
   root-scoped clearance boundary with no direct caller DELETE or UPDATE. It is design review only.
3. **A losing attempt burns its approval.** CS01 accepted this as designed (decision 4). Reconciliation stays
   read-only.
4. **The stored-journal reread** is [Core #210](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/210), tested
   separately.
5. **Style:** `PB59MySqlRestartGrantClearance.h` line 111 is 125 columns on #208. #210 wraps it.
6. **The older drivers are not adapted to #208.** `grant_txn_db_case.cpp` and the recovery-marker drivers include
   `grant_txn_session.h` but do not set `grantSettings`, so they would be refused. They are not run here.

## Plan only: crash/restart, MySQL 8.4, restore/failover

CS01 approved planning only. Nothing below was installed, started or run. Each item needs separate owner approval
for any new installation, replication or administrative action.

1. **mysqld crash and restart mid-transaction.**
   - Same disposable instance and principals as here.
   - `kill -9` mysqld at each of these points: after the writer's journal insert; after the marker INSERT; after each
     of the three clearance writes; and between the COMMIT being sent and its acknowledgement. The kill points reuse
     the `INNODB_TRX` hooks.
   - Restart on the same data directory with `innodb_flush_log_at_trx_commit=1` and `sync_binlog=1`.
   - Assert that each case is either wholly committed or wholly absent. Assert that boot reads `Unresolved` or
     `Ready` accordingly, that a fresh lease with a fresh approval reconciles, and that a client which lost its
     acknowledgement never retries.
   - Variant: the same kills with `innodb_flush_log_at_trx_commit=2`. This is expected to lose committed work, and
     the case documents why production must not use it.
2. **MySQL 8.4 (LTS).**
   - Rerun this suite and the mutants unchanged against a disposable 8.4 server, after approval to install one.
   - Watch for changed `CURRENT_ROLE()` quoting, `INNODB_TRX` caching, removal of `MYSQL_OPT_RECONNECT`, and default
     authentication-plugin changes.
   - Codex's simulated 8.4 NDEBUG profile and header compile are not a server run.
3. **Restore and failover.**
   - Restore a synthetic logical backup taken between the grant commit and the marker. The question to answer: does
     the restore procedure advance `restore_epoch` so that the marker refuses? That depends on the restore runbook,
     not on code tested here.
   - Promote a replica that missed the last clearance. The root must read uncleared and need a fresh approval.
   - Check that the spent-approval store and the custody schema cannot diverge across a failover. This depends on
     Codex's provenance design.
   - Uses only synthetic disposable data. It never uses owner backups or archives.

## Run it

Owner approval is required, and only on a disposable host with no other mysqld:

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
python3 tests/pb59/grant_txn_db/native_journal_mutants.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
```
