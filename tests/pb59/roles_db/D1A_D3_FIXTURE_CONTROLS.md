# PB59 D1-A bounded admission and D3 drain protocol: fixture controls (test-only, owner-approved)

CS01 approved design and isolated testing only (#68 7438496262). This file covers:

- **D1-A:** a fail-closed, bounded session `lock_wait_timeout`, set and attested on every custody connection.
  It uses 2 s as a fixture-only value; no production value has been chosen.
- **D3:** an external fence, an independent administrator, and a drain that checks identity before each kill.
  The durable state is then reconciled exactly, and grants are attested afresh under a closed application gate
  before reopening.

Both are HARNESS prototypes. They wrap the exact Core `Writer`, `InspectBeforeUpdates` and `OperatorClearance`,
and nothing in Core changes. Codex owns the native contract, and these fixtures don't duplicate it. They run on a
disposable MySQL 8.0.46 that is socket-only and deleted afterwards. Passwords are random, live only in the
environment, and are never written out. No live SQL, grants, administrative termination, merge or deploy.
Each report sets `release_acceptance: false`.

Approval: `owner-approved:#80-7422774902`.

| Run | Head | Cases | Checks | Failed | report.json sha256 |
|---|---|---|---|---|---|
| D1-A `d1ab2` | `0316a1af` | 15 | 54 | 0 | `1d51c09a6735f04148314f53a9ac1a321ba01ef6fdfd71afd27df07de3e650df` |
| D3 `d3p1` | `eeaafcf2` | 13 + restart half | 147 | 0 | `659fb7a740c0f2144044db4133f83651dde0742f66b12becfd2ec1948cb763eb` |

`0316a1af` changed only the D1-A driver and runner, so every D3 source blob in `d3p1` is the same at `0316a1af`.

## D1-A: bounded session (`bounded_admission_case.cpp`, `run_bounded_admission_d1a.py`)

`BoundedSession` sets `SESSION lock_wait_timeout` and `innodb_lock_wait_timeout` once after connecting. Before
every transaction (`BeginAttested`, `BeginReadOnlyAttested`) it reads both back on the same physical connection,
and refuses without touching custody if either differs. `PB59_BOUND=0` is the unbounded control.

| Case | Control | Result |
|---|---|---|
| bounded_session_positive | No contention | Writer InsertedDurably. 2 attestations (one per transaction), 0 refused. Boot Unresolved |
| mdl_writer_flow_bounded | Metadata lock (root `LOCK TABLES … WRITE`) during the writer | 1205 after 2.01 s; nothing durable; a fresh connection succeeds after release |
| mdl_boot_bounded | The same, during the boot scan | Unconfirmed, 1205 after 2.01 s; nothing durable; a fresh connection gives Ready |
| mdl_unbounded_control | The same, with no bound | Still waiting at 4.0 s, completes after release. **Without the bound, MDL waits use the 31536000 s default** |
| row_lock_writer_bounded | Row lock on the store row | 1205 after 2.01 s; nothing durable |
| row_lock_mid_insert_forward | Row lock taken after AllocateGeneration committed | InsertForward Unconfirmed (1205). No partial root (`1\|0\|0\|0`): generation 1 is consumed, and a fresh writer gets 2 and completes |
| row_lock_timeout_is_statement_rollback | `innodb_rollback_on_timeout=OFF` | 1205 rolls back **only the statement**. An earlier statement in the same transaction was committed by the caller. So a 1205 is never a whole-transaction rollback |
| sequential_waits_not_a_deadline | Two row locks on a scratch table, released at 1.5 s and 3.0 s: two waits of about 1.5 s, each below the bound | Both succeed; total 3.00 s. **The bound is per wait, not per operation** |
| queued_writers_bounded | Two writers queued behind one MDL holder | Both 1205 within 2.01 s, measured from each actor's start. Nothing durable; retry after release succeeds |
| pending_write_lock_bounded_boot | A `LOCK TABLES … WRITE` queued behind an open `FOR SHARE` reader, ahead of the boot scan | Boot Unconfirmed, 1205 after 2.01 s |
| ordinary_admission_read_bounded | The writer's exact store read (`FOR SHARE NOWAIT`) behind the MDL | 1205 after 2.01 s. `NOWAIT` covers row locks only; the metadata wait is bounded by the session |
| attestation_fails_mismatch | Session set to 3 s; 2 s expected | Refused at 0.00 s, before any wait. Reported `3\|3`; no server error; nothing durable |
| attestation_fails_reset | `COM_RESET_CONNECTION` after setting | Refused at 0.00 s. Reported `31536000\|50`: **a pool reset silently restores the defaults**, and only the attestation catches it |
| reused_connection | One connection, two boot scans | Both Ready; 2 attestations, 0 refused. The bound survives COMMIT |
| reused_connection_after_pool_reset | Reset between the two uses | Second use refused (Unconfirmed, no server error); 1 refused |

What the D1-A fixtures show:

- On 1205 the exact Core paths already stop, report Refused or Unconfirmed, and don't retry.
- The harness then reconciles, and only a **fresh** connection is used afterwards.
- The bound is per statement wait. A deadline over a whole operation would need its own timer.
- Session state isn't durable across a pool reset. Attesting before each transaction is what keeps the bound
  fail-closed.
- **Not covered:** lost acknowledgement under D1-A. A COMMIT that is applied but whose acknowledgement is lost
  isn't a lock wait. It is covered on the D3 side (`in_flight_commit_applied_ack_lost`).

## D3: drain protocol (`drain_protocol_case.cpp`, `run_drain_protocol_d3.py`)

The protocol is a harness prototype. An independent administrator runs it as a separate root session:

1. Fence: set the application gate `pb59_test_gate` to 0, then `ALTER USER … ACCOUNT LOCK`.
2. Enumerate the operator's sessions from PROCESSLIST.
3. Re-verify each session's user, host and id immediately before `KILL`. A 1094 (session already gone) counts as
   gone, not as an error.
4. Post-check: the enumeration must now be empty. Any failure or new session keeps the gate closed and the account
   locked.
5. Reconcile the exact durable state:
   - `retained`: `0|-|-|-|1|3`;
   - `cleared`: `1|operator-1|1|AB×32|0|0`;
   - anything else is `ambiguous:…`.
6. Reopen only with the gate closed, no sessions, and a non-ambiguous state. Then:
   1. unlock the account;
   2. open a fresh session and compare the grant snapshot against the baseline;
   3. open the gate.

   On any failure, lock the account again.

The bystander world, writer and admin sessions must survive.

| Case | Control | Result |
|---|---|---|
| protocol_drains_in_flight | Operator mid-clearance; full protocol | In-flight session killed (2013, Unconfirmed); bystanders untouched; reconciled **retained**. New session 3118 and admission refused while fenced; reopened after attestation; a fresh clearance completes |
| reconnect_between_enumeration_and_kill_fenced | Operator reconnects after enumeration | Reconnect refused (3118); 1 killed; retained |
| reconnect_unfenced_detected | Same, with the account lock skipped | Reconnect succeeds. The post-check finds the new session: drain **fails** (`sessions remain or appeared: 1`), and the gate stays closed. Retained |
| target_gone_before_kill | Session ends between enumeration and kill | 0 killed, 1 gone (1094); retained |
| failed_drain_stays_closed | Killer lacks privilege (1095) | Drain fails and the gate stays closed; the account stays locked. Meanwhile the operator commits (ClearedDurably), and reconcile reads **cleared** exactly. The drain didn't stop it, which is why reconcile is mandatory |
| in_flight_commit_not_applied | Killed before COMMIT | Operator Unconfirmed (2013); reconciled retained |
| in_flight_commit_applied_ack_lost | COMMIT applied, acknowledgement lost | Operator Unconfirmed with no error; reconciled **cleared**. A disconnect is not a rollback |
| ambiguous_state_held | Durable state tampered (an active_item deleted) | `ambiguous:0\|-\|-\|-\|1\|2`. Reopen refused; gate closed; account locked again |
| stale_pool_lease | Pooled connection opened before the fence | The account lock does **not** stop it. The drain kills it (2013 on next use); retained |
| concurrent_admissions_while_closed | Two new sessions while fenced; admission after unlock | Both 3118. After the unlock for attestation, admission is still refused by the closed gate, then admitted after reopen |
| attestation_mismatch_stays_closed | Extra grant added before reopen | Reopen refused (`grant attestation mismatch`); gate closed; account locked again. After the grant is restored, reopen succeeds |
| restart_closed / restart_after | mysqld restarted on the same datadir while fenced | After restart, the gate is still closed and admission refused; the fence survives (3118). Retained; reopen after attestation |

What the D3 fixtures show:

- Neither the account lock nor the gate drains anything on its own. `stale_pool_lease` and
  `reconnect_unfenced_detected` show both halves of the fence are needed, and that a post-enumeration check catches
  what the fence misses.
- A failed or interrupted drain leaves the durable outcome undetermined, either way: in
  `failed_drain_stays_closed` the operator committed anyway. Reopening is therefore gated on an exact reconcile.

## CS01's preflight (open, not tested here)

CS01 recorded the #195 trigger-warning limitation as an open deployment preflight:

- validate that no unreviewed triggers exist;
- require strict session SQL mode;
- require exact readback.

These fixtures don't test it. The same attestation point used for the bound could also check `@@SESSION.sql_mode`,
and a closed-gate reopen could also check `information_schema.TRIGGERS` on the custody schema. That's for CS01 and
Codex to decide.

## Running

```bash
python3 tests/pb59/roles_db/run_bounded_admission_d1a.py --root <evidence>/d1ab2 --approval owner-approved:#80-7422774902 --allow-root-daemon
```

```bash
python3 tests/pb59/roles_db/run_drain_protocol_d3.py --root <evidence>/d3p1 --approval owner-approved:#80-7422774902 --allow-root-daemon
```
