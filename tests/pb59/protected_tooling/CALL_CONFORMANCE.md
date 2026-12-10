# PB59 prepared CALL conformance (tooling task C)

TEST-ONLY. Approved by CS01 in #80 7592511863, after the flag in #80 7592436006. This is a child of the protected
tooling branch (#266, `7d257382`), which is unchanged. Nothing under `src/` changes. This is **not** Codex's
production adapter. It records how a real MySQL 8.0.46 server and the real libmysqlclient behave when a fixed
procedure is called with `mysql_stmt_prepare` and `mysql_stmt_execute` and the result is drained, so that an adapter
can be checked against observed behaviour.

## Files

| File | Role |
|---|---|
| `call_client.cpp` | Step-driven libmysqlclient client. One JSON line per command. Three consumers: `trace`, `strict`, `naive`. |
| `run_call_conformance.py` | Disposable-server harness: 26 scenarios × 3 consumers, independent oracle evidence, generated sequence table. |
| `call_conformance_mutants.py` | Rebuilds `call_client` with one rule of the strict consumer removed and reruns the fixture. |

## What is evidence and what is interpretation

- **CLIENT_API: native client API evidence.** The return values libmysqlclient gave the `trace` consumer, which
  drains everything and judges nothing:
  - prepare, execute, field count, result metadata (type, flags, length, charset), store, row count, every fetch
    (with `MYSQL_DATA_TRUNCATED` and the per-column error flag), every `mysql_stmt_next_result`;
  - errno, SQLSTATE and `server_status` after each call.
- **REAL_MYSQL: server state read by the root oracle** on separate connections:
  - the marker row each procedure inserts, read back after the run;
  - the worker thread's Performance Schema transaction (`events_transactions_current`: `EVENT_ID`, `STATE`) and its
    InnoDB transaction (state, rows modified) before and after the CALL;
  - the worker thread's top-level statement history (`events_statements_history_long`), which shows what the client
    actually sent after the CALL.
- **HARNESS: interpretation.** The `strict` consumer is the test's reference rule: exactly one result set of one
  `LONGLONG` column and one non-NULL row, then the trailing CALL status, then the end, with
  `SERVER_STATUS_IN_TRANS` set throughout. The first deviation poisons the session: the connection is closed at
  once and the consumer refuses to send anything more. The harness then classifies the outcome:
  - `applied`: COMMIT was acknowledged, the row is present, and the transaction identity did not change inside the
    CALL;
  - `proven_refusal`: no COMMIT was sent and the row is absent;
  - `refusal_not_proven_work_applied`: the consumer refused, but the row is present;
  - `uncertain_resolved_by_readback_*`: COMMIT was sent but not acknowledged, and only the readback can say what
    happened.
- **NEGATIVE: the `naive` control.** It takes the first value of the first row, drains the rest ignoring errors, and
  commits whenever it saw a value. Each scenario states whether the naive control must produce a false success. A
  false success is a claim of success when strict refuses, when the work is not applied, or when a transaction
  boundary fell inside the CALL.
- **RELAY:** lost COMMIT acknowledgements use the unchanged COMMIT relay from #266 (`commit_proxy.py`).

Concurrency is real:
- **Lock wait:** a second root session holds a row lock, and the worker's session has `innodb_lock_wait_timeout = 1`.
- **Deadlock:** a root session with 300 updated rows makes the worker the victim.
- **KILL:** `KILL CONNECTION` is sent once the worker thread is in `User sleep`, or between the drained result and
  COMMIT.

## Results

Run from commit `8a8eff21` (client and harness unchanged since `5c0c0445`) on a disposable stock mysqld 8.0.46.

| Run | Evidence | Exit | Result |
|---|---|---|---|
| Conformance | `tool-c1/call_conformance_report.json` sha256 `e9b324935d2c412ee399ee45599017e9a56e993443d15d4a65df318989939add` | 0 | 392 checks, 0 failed; 26 scenarios × 3 consumers = 78 runs |
| Sequence table | `tool-c1/call_conformance_table.md` sha256 `021327dfedf91ba3ab056720204ba6df7c949643b8c2970f15c5bd52e9ebec57` | | Identical to the two development runs |
| Strict-consumer mutants | `tool-cm1/call_conformance_mutants.json` sha256 `e62251c0fdf67a05dfe2834f5a2dfe75a7caa0b4b0c1971f5467ad146ee8741b` | 0 | 7 of 7 killed (exit 1 with FAIL lines) |

Checks by class:
- **208 REAL_MYSQL:** readback, transaction identity and state, statement history, deadlock rollback, partial work.
- **66 CLIENT_API:** exact errno, metadata type, fetch code, row count, field counts and the `next_result` sequence.
- **90 HARNESS:** strict verdict, stage and reason; COMMIT withheld after poison; outcome class.
- **26 NEGATIVE:** naive false success where expected, and none where not.
- **2 RELAY:** exactly one COMMIT fault fired.

Each mutant removes one strict rule:
- the `SERVER_STATUS_IN_TRANS` check;
- the metadata type check;
- the error check on the `next_result` after the scalar;
- the extra-result-set check;
- the row-count check;
- the NULL and conversion-error check;
- closing the session on poison.

For the last of these, the server's own statement history shows the `Close stmt` and `COMMIT` that a poisoned session
would otherwise send.


## Sequence table (run `tool-c1`)

Native client API evidence (trace column) is libmysqlclient's own return values. `T`/`-` after execute/next is SERVER_STATUS_IN_TRANS. `!` marks a column whose bind error flag was set. The other columns are oracle readback and harness interpretation.

| Scenario | trace: libmysqlclient sequence | oracle after CALL (P_S state, InnoDB rows) | unacked work kept | strict | strict outcome | naive |
|---|---|---|---|---|---|---|
| scalar_status | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | accepted | applied | success |
| null_scalar | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:NULL) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at fetch | proven_refusal | false success |
| null_type | `prepare(0) execute(0)T fields(1) meta(6) store(0) rows(1) fetch(0:NULL) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | false success |
| string_type | `prepare(0) execute(0)T fields(1) meta(253) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | false success |
| decimal_overflow | `prepare(0) execute(0)T fields(1) meta(246) store(0) rows(1) fetch(101:-1!) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | false success |
| string_truncation | `prepare(0) execute(0)T fields(1) meta(253) store(0) rows(1) fetch(101:abcd!) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | false success |
| two_columns | `prepare(0) execute(0)T fields(2) meta(8,8) store(0) rows(1) fetch(0:7,8) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | false success |
| zero_rows | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(0) fetch(100:) next(0)T fields(0) affected(0) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at rows | proven_refusal | no_value |
| two_rows | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(2) fetch(0:7) fetch(0:8) fetch(100:) next(0)T fields(0) affected(2) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at rows | proven_refusal | false success |
| extra_result_set | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(1) meta(8) store(0) rows(1) fetch(0:8) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at status | proven_refusal | false success |
| no_result_set | `prepare(0) execute(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | poisoned at metadata | proven_refusal | no_value |
| signal_before_select | `prepare(0) execute(1)[1644/45000]T` | ACTIVE, RUNNING/1 | no | poisoned at execute | proven_refusal | refused |
| signal_after_select | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(1)[1644/45000]T` | ACTIVE, RUNNING/1 | no | poisoned at status | proven_refusal | false success |
| missing_routine | `prepare(1)[1305/42000]` | ACTIVE, None/None | no | poisoned at prepare | proven_refusal | refused |
| no_execute_privilege | `prepare(1)[1370/42000]` | ACTIVE, None/None | no | poisoned at prepare | proven_refusal | refused |
| lock_wait_after_select | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(1)[1205/HY000]T` | ACTIVE, RUNNING/1 | no | poisoned at status | proven_refusal | false success |
| deadlock_after_select | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(1)[1213/40001]T` | ROLLED BACK, None/None | no | poisoned at status | proven_refusal | false success |
| kill_before_result | `prepare(0) execute(1)[2013/HY000]T` | None, None/None | no | poisoned at execute | proven_refusal | refused |
| kill_during_drain | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(1)[2013/HY000]T` | None, None/None | no | poisoned at status | proven_refusal | success |
| kill_after_drain | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | accepted | uncertain_resolved_by_readback_not_applied | success |
| lost_ack_applied | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | accepted | uncertain_resolved_by_readback_applied | success |
| lost_ack_not_applied | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, RUNNING/1 | no | accepted | uncertain_resolved_by_readback_not_applied | success |
| internal_commit | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)- fields(0) affected(1) next(-1)-` | COMMITTED, None/None | yes | poisoned at transaction | refusal_not_proven_work_applied | false success |
| internal_commit_restart | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, None/None | yes | accepted | success_but_applied_boundary=True | false success |
| implicit_ddl | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)- fields(0) affected(1) next(-1)-` | COMMITTED, None/None | yes | poisoned at transaction | refusal_not_proven_work_applied | false success |
| implicit_start_transaction | `prepare(0) execute(0)T fields(1) meta(8) store(0) rows(1) fetch(0:7) fetch(100:) next(0)T fields(0) affected(1) next(-1)T` | ACTIVE, None/None | yes | accepted | success_but_applied_boundary=True | false success |

## Findings for the integration adapter

These are observations on MySQL 8.0.46 with its libmysqlclient, not requirements I am setting. Codex decides how the
adapter uses them.

1. **A refusal by the client is not proof that nothing was applied.**
   - A procedure that commits internally (`COMMIT`, or DDL such as `ALTER TABLE`) leaves the row committed, although
     the client never sent COMMIT and the strict consumer refused.
   - Only an independent readback, or a transaction identity pinned before and checked after, can tell.
2. **The client API cannot see every internal transaction boundary.**
   - When the procedure commits and starts a new transaction (`COMMIT; START TRANSACTION` or a bare
     `START TRANSACTION`), every libmysqlclient return and `SERVER_STATUS_IN_TRANS` look exactly like the valid call.
   - The strict consumer accepts it, and the work is already committed before COMMIT.
   - Only the Performance Schema transaction `EVENT_ID` changing inside the CALL reveals it. This supports Codex's
     plan to pin the active transaction event in the fixed calls (#81 7553047783).
3. **Errors after the scalar leave partial work in an open transaction.**
   - Covered cases: a `SIGNAL` after the `SELECT`, or a lock-wait timeout (1205) after it.
   - `mysql_stmt_next_result` returns 1 with the error, the session stays usable, `SERVER_STATUS_IN_TRANS` is still
     set, and the marker row is pending in the open transaction.
   - A consumer that ignores the error and commits (the naive control) commits the partial work. A deadlock (1213)
     instead rolls back the whole transaction (Performance Schema `ROLLED BACK`), and a COMMIT that follows succeeds
     on an empty transaction.
4. **The first fetch can succeed with the wrong value.**
   - A `VARCHAR` `'7'` fetched into a `LONGLONG` buffer returns 0 and the value 7, with no error.
   - A `DECIMAL` that overflows returns `MYSQL_DATA_TRUNCATED` (101) with the error flag set.
   - Type checks therefore belong on the result metadata, before the fetch.
5. **`SELECT NULL` has metadata type 6 (`MYSQL_TYPE_NULL`).** `CAST(NULL AS SIGNED)` has type 8 and fetches with
   `is_null` set.
6. **A procedure with no result set** still answers execute with field count 0, then `mysql_stmt_next_result`
   returns -1.
7. **Connection loss:**
   - before the result, `mysql_stmt_execute` returns 2013;
   - during the drain, `mysql_stmt_next_result` returns 2013;
   - after the drain and before COMMIT, COMMIT fails with 2013 and the server has rolled back;
   - with the relay, an applied COMMIT whose acknowledgement is lost and a COMMIT that never arrived both give the
     client the same error. Only the readback separates them.

## Remaining limitations

- **One venue.** MySQL 8.0.46 with its own libmysqlclient only. MySQL 8.4 and other client versions are not run.
- **One result mode.** Only buffered results (`mysql_stmt_store_result`) are covered. Unbuffered row-by-row fetch,
  server-side cursors (`STMT_ATTR_CURSOR_TYPE`) and warnings (`mysql_warning_count`) are not recorded.
- **No bound parameters.** The CALL text carries its tag as a literal, so the parameter count is 0. `OUT` and `INOUT`
  parameters (the extra `SERVER_PS_OUT_PARAMS` result set) and query attributes on `COM_STMT_EXECUTE` are not covered.
- **Connection loss** comes from `KILL CONNECTION` and from the COMMIT relay only. Read or write timeouts and network
  partitions are not produced.
- **Deadlocks.** The victim is chosen by InnoDB's weighting. The harness checks that the worker was the victim and
  fails the case otherwise.
- **The strict consumer is test logic.** Its outcome classes depend on the root oracle (readback and Performance
  Schema). A production adapter cannot see that oracle unless it pins the transaction identity itself, which is
  finding 2.
- **The "nothing sent after poison" proof** relies on the Performance Schema long statement history, which is enabled
  on the disposable server. The check requires the CALL's own events to be present, so an empty history cannot pass.
  A `Quit` event is allowed and may arrive late.
- **The InnoDB transaction view** (`information_schema.INNODB_TRX`) is cached for up to 100 ms, so each read waits
  250 ms first.
