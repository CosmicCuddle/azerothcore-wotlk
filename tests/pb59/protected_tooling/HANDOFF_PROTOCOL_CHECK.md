# Handoff protocol for the #279 sketch on a real MySQL 8.0.46

TEST-ONLY correction for the hazard #284 found in CS01's Core #279 inert two-stage sketch, as CS01 set it in
#80 7598737161. `Protocol` in `run_hp_check.py` is the test's own reference driver. It is not a routine, an issuer, a
fence or a native implementation, and the sketch (`16dfd713`, `schema.design.sql.in` blob `8281280b`) is loaded
verbatim and never edited. #285 and every other pin are unchanged.

## The rule

1. The worker holds its reservation and store row locks and its acknowledgement row.
2. The issuer inserts its final authorization and commits. An acknowledgement exists only if both the insert and the
   `COMMIT` returned success. An error, a closed or killed connection, or an insert still open when the worker's bound
   expires gives no acknowledgement.
3. Without an acknowledgement for its exact permit, the worker rolls back without reading the authorization table.
4. With one, the worker makes exactly one current locking read: the full linkage predicate from #284 (every shared
   identity column equal to the reservation's, unconsumed, unexpired), `FOR UPDATE`.
5. An error (uncertain), or any answer other than one row (missing, mismatched or consumed), rolls the worker back at
   once. There is no polling, waiting or second read while the store lock is held.
6. On one row, the worker consumes the authorization with a conditional update that must change exactly one row,
   inserts the inert receipt and commits.

## How it is checked

The runner reuses the #284 harness unchanged: pinned files blob-checked, sketch text checked, sketch loaded verbatim,
synthetic worker and issuer accounts, and a root oracle that matches lock ownership by InnoDB transaction id. This
runner sets `innodb_lock_wait_timeout` to 6 s and turns on `events_statements_history_long`.

Every protocol case checks, separately:

- **Protocol:** the driver's outcome, and whether the issuer produced an acknowledgement.
- **Reads:** the number of the worker's locking reads of the authorization table, counted by the root from the
  server's statement history for the worker's thread.
- **Release:** after the outcome, the worker owns no lock and no InnoDB transaction, and a second worker can take the
  store row with `FOR UPDATE NOWAIT`.
- **Rows:** receipt, acknowledgement and consumption, read by the root.

## Cases

| Case | Issuer side | Outcome | Reads |
|---|---|---|---|
| protocol_commit | insert and commit acknowledged | committed | 1 |
| protocol_issuer_uncommitted_no_ack | insert still open | terminated, no ack | 0 |
| protocol_issuer_rolled_back_no_ack | insert rolled back | terminated, no ack | 0 |
| protocol_issuer_killed_uncertain | connection killed before `COMMIT` | terminated, no ack | 0 |
| protocol_ack_row_missing | acknowledgement, but no row | terminated, missing | 1 |
| protocol_mismatched_authorization | acknowledged row with generation 8 | terminated, missing | 1 |
| protocol_already_consumed | acknowledged row already consumed | terminated, missing | 1 |
| protocol_read_uncertain | acknowledged row held `FOR SHARE` by a third session | terminated, uncertain (1205) | 1 |

Further checks in those cases:

- **Commit:** the issuer's insert and commit did not wait, and exactly one receipt, acknowledgement and consumption
  were committed.
- **No acknowledgement:** after the worker terminated, the open issuer insert committed without waiting, and after a
  rolled-back insert a fresh authorization insert went through at once. In #284's rolled-back-issuer case, the same
  insert waited on the worker.
- **Killed issuer:** the issuer's transaction rolled back and the authorization is absent.
- **Row missing:** an issuer insert for the same permit, sent after the worker's one empty read and before its
  termination, was seen waiting on the worker (`X,INSERT_INTENTION` against the supremum of `PRIMARY`) and completed
  once the worker had terminated.
- **Mismatch:** nothing consumed or written, and the mismatched row keeps the reservation's unique slot, so a
  corrected authorization for that reservation is refused with 1062.
- **Uncertain read:** the read waited up to the lock-wait timeout and failed with 1205. With
  `innodb_rollback_on_timeout=OFF` only the statement was rolled back, so the worker's explicit rollback is what
  released its locks.

**Controls kept from #284** (the rule broken on purpose):

- `control_premature_locking_read`: a locking read before the issuer's insert holds the supremum of `reservation_id`.
  The issuer's own insert and an unrelated one wait on it and complete after the worker's rollback.
- `control_rolled_back_issuer`: a locking read that waited on an issuer insert, which then rolled back, leaves the
  same lock. A fresh insert waits on it and completes after the worker's rollback.

## Findings

1. **The rule avoids the #284 hazard in every case tried.** The worker never makes its locking read before an
   acknowledged commit, so the issuer's own insert can never queue behind it. Where the one read finds nothing, the
   immediate rollback releases the gap lock that read took, and a waiting insert completes.
2. **Looking up by `permit_id` does not avoid the lock.** The linkage read finds the row through the primary key. On
   a missing row it left `X` on the supremum of `PRIMARY`, and an insert waited on it. #284 listed this variant as
   not run; it is now observed. Only the rule, not the index used, prevents the blocking.
3. **Rollback is required after an uncertain read.** After a lock-wait timeout the worker still holds its store and
   reservation locks, because MySQL rolls back only the statement. The fault `no_terminate_uncertain` shows them
   retained.
4. **A mismatched acknowledged authorization blocks its reservation for good.** It occupies the unique
   `reservation_id` slot, and nothing in the sketch lets the issuer replace it. A new reservation is needed.

## Driver faults

`hp_mutants.py` reruns the suite once per fault. A fault counts as killed only when the run exits 1 with FAIL lines.

| Fault | Driver change | Killed by |
|---|---|---|
| `premature_read` | reads before the acknowledgement | commit case: issuer insert waits 6 s, 1205, no acknowledgement |
| `read_without_ack` | reads without an acknowledgement | no-ack cases: 1 read instead of 0 (1205 on the open insert) |
| `retry_missing` | re-reads up to three times | missing, mismatch and consumed cases: 3 reads |
| `no_terminate_missing` | stays open after a missing answer | gap lock kept; the waiting insert times out with 1205 |
| `no_terminate_uncertain` | stays open after 1205 | locks and transaction kept; store `NOWAIT` refused with 3572 |
| `no_linkage` | reads by reservation id only | mismatch case: generation-8 authorization consumed and receipt committed |

All 6 are killed by the oracle or the driver's own outcome, not by a harness error.

## Unresolved separate design gates (not accepted by this run)

These stay open. Nothing here accepts or proves them:

- **Format-version binding.** Neither the reservation nor the final authorization carries `format_version`, so the
  linkage predicate cannot compare it.
- **Complete linkage.** The predicate here covers the columns the two rows share. It does not bind the proof digest,
  selection, review, operator, seal allocator or the acknowledgement row to independently verified evidence. The
  future final routine's own linkage check is untested.
- **Irreversible consumption.** `consumed` stays a mutable flag: a rolled-back attempt leaves the authorization
  reusable, and the worker account can clear it after a commit.
- **Physical-event binding.** The thread identity columns hold synthetic values here, and the worker's actual active
  event is not compared with them.

## Final runs

From the harness at `69f8e34a`, with the pinned files read from `16dfd713` and hash-checked.

| Run | Exit | Result | Evidence sha256 |
|---|---|---|---|
| `hp-f1` | 0 | 190 checks / 0 failed, 10 cases | report `037a0bc6…0938` |
| `hp-fm1`, driver faults | 0 | 6 / 6 killed | log `93afb431…8782` |

Checks by class: SESSION 85, ORACLE 82, PROTOCOL 11, HARNESS 12.

## Limitations

- One server version (8.0.46).
- The acknowledgement is an in-process value inside the test. How a real issuer acknowledges a committed insert to
  the worker, and how the worker authenticates it, is not designed or tested here.
- The issuer is a synthetic session. No real independent authority, fence or verifier proof.
- The worker's wait for an acknowledgement is bounded by the test, not measured against a real deadline.
- Grants are test choices, not proposed production grants.
- No real custody or character tables, production routines or grants, dependencies, worldserver build or CI.
