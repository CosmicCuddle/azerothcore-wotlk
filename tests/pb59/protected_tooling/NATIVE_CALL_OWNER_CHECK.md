# Native CALL owner on a real MySQL 8.0.46

TEST-ONLY evidence for CS01's Core #274. This is not a protected executor, not a protected commit, not native
owner acceptance and not a runtime fence. Nothing under `src/` changes on this branch.

## What is under test

All files come from `821679475695bbeb5180eb83cf1447f98bd1b4a0` (Core #274). Each blob is checked before and after
extraction on every build:

| File | Blob |
|---|---|
| `PB59MySqlCustodyConnection.h` (native owner) | `63cd16c887d8bbbf50b436ea26bce3af926cc249` |
| `PB59PreparedCallCompletion.h` (#270) | `6c99ce020600978e1c6d8f8240df9f78187eae40` |
| `PB59PreparedCallTransactionIdentity.h` (#271) | `2931cc06003b7b772f5198659ca71d4fc606cfa5` |
| `PB59PreparedCallScalar.h` (#267) | `b78c41fc6779f34656ba0ac50067f65ff3e21067` |
| `MySQLWorkaround.h` | `04bfad2072f0468f235ddc0023475d827e90f602` |

**Build.** GCC 13.3, `-std=c++20 -Wall -Wextra -Werror -O1`, plain and with `-fsanitize=address,undefined`, against
the real MySQL 8.0.46 libmysqlclient. No shim: `MYSQL_VERSION_ID` is 80046, so `Execute` takes the
`mysql_stmt_bind_param` branch.

**Access to the private methods.** `nco_client.cpp` contains a test-only explicit specialization of the existing
friend template `RecoveryProof::MySqlCustodyObserver<Authority, CurrentFence>` for a test-only authority type. It
only forwards to `CaptureProtectedCallIdentity` and `CompleteProtectedCall`. No source is edited, no friend is added,
and the production `MySqlRecoveryFence` is not redefined.

**Driving the CALL.** The protected executor does not exist yet. The test owner prepares and executes the fixed
CALL itself on `Borrow()` and hands the statement to `CompleteProtectedCall`. Everything else is the native code:
`Begin`/`BeginRestartRecovery`, the physical thread pin, the real event-observation SQL, completion, refusal
closure, `Insert` and `Commit`.

## Four separate answers per case

- **Owner:** what the native owner returned (capture, completion value, `Commit()`), how often the authority callback
  ran, and `Current()`/`Borrow()` after each step. The callback only runs after the scalar was accepted, the
  statement closed and the first event check passed.
- **Continuity:** the root oracle's Performance Schema transaction events for the owner's thread.
  `events_transactions_history_long` keeps the session's whole chain after the owner closes its connection.
- **Commit attempt:** top-level `statement/sql/commit` events on the owner's thread.
- **Row effect:** root readback of the marker after the owner's session ended.

After the CALL, the owner's thread may show only its own verification reads (prepared statements with no nested
statement and no affected rows), statement closes and `Quit`. The authority drift cases also show the callback's
own COMMIT or ROLLBACK and START TRANSACTION.

## Results

Both builds gave the same result in every scenario, with no sanitizer report.

| Scenario | capture | completion | callback | `Commit()` | transactions | COMMIT sent | effect |
|---|---|---|---|---|---|---|---|
| ordinary_commit_restart_lease | - | - | - | true | committed | 1 | applied |
| ordinary_commit_plain_lease | - | - | - | true | committed | 1 | applied |
| protected_accept_then_commit | true | 42 | 1 | **false** | rolled back | 0 | absent |
| capture_then_ordinary_commit | true | - | - | **false** | rolled back | 0 | absent |
| call_without_capture | - | refused | 0 | false | rolled back | 0 | absent |
| capture_without_physical_thread | false | - | - | false | rolled back | 0 | absent |
| changed_event_commit_restart | true | refused | 0 | false | pinned committed, next rolled back | 0 | **applied** |
| changed_event_implicit_start | true | refused | 0 | false | pinned committed, next rolled back | 0 | **applied** |
| authority_refuses | true | refused | 1 | false | rolled back | 0 | absent |
| authority_drift_commit | true | refused | 1 | false | pinned committed, next rolled back | 1 | **applied** |
| authority_drift_rollback | true | refused | 1 | false | both rolled back | 0 | absent |
| refused_zero_rows_close_fails | true | refused | 0 | false | rolled back | 0 | absent |
| refused_internal_commit_close_fails | true | refused | 0 | false | pinned committed | 0 | **applied** |
| refused_signed_scalar | true | refused | 0 | false | rolled back | 0 | absent |
| killed_during_drain | true | refused | 0 | false | rolled back | 0 | absent |
| visibility_no_ps_grant | false (1142) | - | - | false | rolled back | 0 | absent |
| visibility_consumer_off | false | - | - | false | rolled back | 0 | absent |
| visibility_instrument_off | false | - | - | false | rolled back | 0 | absent |
| visibility_thread_not_instrumented | false | - | - | false | rolled back | 0 | absent |
| visibility_consumer_off_after_capture | true | refused | 0 | false | rolled back | 0 | absent |

In every protected and refused case the owner was closed (`Current()` and `Borrow()` false) from the refusing step
on, sent no COMMIT of its own, and left no prepared statement on the server.

## Findings

1. **The event-observation SQL works as written on 8.0.46 with the default Performance Schema setup**, given
   `SELECT` on `performance_schema.*`. On this server, by default, `transaction` is enabled and so are
   `global_instrumentation`, `thread_instrumentation` and `events_transactions_current`. Without the grant, the
   capture read is refused at prepare with 1142 and the owner closes. The owner's role will need that visibility,
   which is a deployment decision and not part of this check.
2. **Capture fails closed on each visibility gap tried**: consumer off, instrument off, thread not instrumented, and
   no grant. Turning the consumer off after capture makes the completion refuse before the authority callback.
3. **A same-thread transaction change inside the CALL is caught.** With `COMMIT; START TRANSACTION` or an
   implicit-commit `START TRANSACTION` in the procedure, the completion refuses before the authority callback runs.
   This is the case the #267 helper alone accepts (#273 finding 1). The marker is still committed by the
   procedure, so the refusal is not proof of absence.
4. **Authority drift is caught by the second event check.** If the callback commits or rolls back and restarts
   the transaction, the completion refuses and the owner closes. With a COMMIT inside the callback the marker stays
   committed. The callback runs on the owner's own connection, so it must not be able to do that; this check only
   shows that the owner notices when it does.
5. **Refused responses close the connection.** This includes the two cases where `mysql_stmt_close` fails with
   2014 (#273 finding 3) and a connection killed while draining. No COMMIT follows. The server rolled back the
   pinned transaction and released the statement on disconnect, except where the procedure had already committed.
6. **Ordinary `Commit()` is refused after protected capture**, both after capture alone (an ordinary `Insert` made
   before capture is rolled back) and after an accepted completion. It sends no COMMIT and closes the connection. The
   ordinary `Commit()` without capture commits normally, on both lease kinds.

## Owner mutants

`nco_mutants.py` builds scratch copies of one pinned header with one check removed and runs the plain build. A
mutant counts as killed only when the run exits 1 with FAIL lines.

| Mutant | Header | Result | Killed by |
|---|---|---|---|
| `no_commit_guard` | owner | killed | protected_accept_then_commit: `Commit()` true, COMMIT sent, marker committed |
| `no_first_event_check` | owner | killed | the changed-event cases, call_without_capture and consumer-off-after-capture: callback runs |
| `no_second_event_check` | owner | killed | both authority drift cases: completion returns 42 and the owner stays open |
| `no_authority_check` | owner | killed | authority_refuses: completion returns 42 |
| `sql_no_instrumented_thread` | identity | killed | visibility_thread_not_instrumented: capture succeeds |
| `sql_no_instrument_enabled` | identity | killed | visibility_instrument_off: capture succeeds |
| `sql_no_consumers` | identity | killed | visibility_consumer_off and consumer-off-after-capture: capture and completion succeed |
| `sql_no_active_state` | identity | survived | not distinguishable by this suite |

All 4 behavioural mutants are killed. Three of the four observation-SQL clauses tried are load-bearing on 8.0.46.
Without the consumer, instrument or instrumented-thread condition, `events_transactions_current` still returns the
owner's stale `ACTIVE` row and capture succeeds. That is real server behaviour these clauses exist to stop.
`END_EVENT_ID IS NULL AND STATE = 'ACTIVE'` survives: every observation here happens while the owner's transaction is
active, so no case can tell it apart. It is not shown to be redundant.

## Final runs

From harness and client at `6a6383f4`, with the pinned files extracted from `82167947` and hash-checked.

| Run | Exit | Result | Evidence sha256 |
|---|---|---|---|
| `nco-f1`, plain and ASan/UBSan | 0 | 481 checks / 0 failed, 40 runs | report `73e489d2…72f8`, table `8800cc96…96e` |
| `nco-fm2`, owner mutants (plain build) | 0 | 4 / 4 behavioural killed; SQL clauses 3 killed, 1 survived | log `93cbbb15…bc1a` |

`nco-f1` ran 20 scenarios on each build. Checks by class: OWNER 224, REAL_MYSQL 217, HARNESS 40. Both builds gave
the same result in every scenario, and neither printed a sanitizer report. The report is byte-identical to the
development run of the same code (`ncodev2`). A first final mutant run, `nco-fm1`, was cut short when the
container's disk filled, and was discarded. The space went to old disposable data directories, which were deleted;
`nco-fm2` is the complete rerun.

## Limitations

- One server and client version (8.0.46), GCC only.
- The CALL is prepared and executed by my test owner, because the fixed protected executor does not exist. How the
  native executor will prepare and own the statement is untested.
- The authority callback here is a test stub. No real authority fence or definition attestation is involved.
- An accepted scalar followed by a failed statement close cannot be produced on a real server without fault
  injection; CS01's scripted fixture covers it.
- The owner's Performance Schema visibility is granted as `SELECT ON performance_schema.*` for the test. The exact
  production grant is not decided here.
- No worldserver build, no CI, no production roles, schema or dependencies.
