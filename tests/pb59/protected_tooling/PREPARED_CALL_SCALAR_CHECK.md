# PreparedCallScalarStorage on a real MySQL 8.0.46

TEST-ONLY evidence for CS01's Core #267. This is not a production adapter, not acceptance of a native integration
and not a runtime fence. Nothing under `src/` changes on this branch.

## What is under test

| Item | Value |
|---|---|
| Commit | `e149b3c8fc11a1baf149fa95ff29ac977c0d8d20` (Core #267) |
| `PB59PreparedCallScalar.h` | blob `b78c41fc6779f34656ba0ac50067f65ff3e21067` |
| `MySQLWorkaround.h` (its only project include) | blob `04bfad2072f0468f235ddc0023475d827e90f602` |
| Server and client | MySQL 8.0.46 (Ubuntu) with its libmysqlclient, disposable and private (`disposable_mysql.py`) |
| Builds | GCC 13.3, `-std=c++20 -Wall -Wextra -Werror -O1`: plain, and with `-fsanitize=address,undefined` |

`run_pcs_check.py` extracts both files from the commit with `git show`, checks each blob hash before and after
extraction, and builds against the extracted copies. The header is never copied into this branch or edited.

## How it is exercised

`pcs_client.cpp` is a test owner around the unchanged class. It prepares and executes the CALL itself and hands
the connection, statement and connection id to `Read()`. The class does all result consumption; it is unbuffered
because `Read()` never calls `mysql_stmt_store_result`.

Each case reports three separate answers:

- **Wire shape:** what `Read()` returned.
- **Continuity:** the root oracle's view of the owner's transaction before and after `Read()`: Performance Schema
  `EVENT_ID` and `STATE`, and the InnoDB transaction. These come from a separate root connection, not the owner.
- **Effect:** the marker row readback after the owner sent COMMIT (accepted) or closed without COMMIT (refused).

**Buffer lifetime.** The storage is placement-constructed alone in its own `mmap` pages. Right after `Read()`
returns, the pages are made `PROT_NONE`. Only then does the owner COMMIT, close the statement and close the
connection. A write or read of the bound buffer in that window faults. The control case
`control_fetch_extra` fetches a pending row after a refusal with the pages protected, and it must fault: it does,
so the detector works.

**No statement after a refusal.** The Performance Schema statement history of the owner's thread must show nothing
after the CALL's `Execute` except `Close stmt` and `Quit`. The control `control_app_after_refusal` sends a
`SELECT 1` after a refusal and must be caught: it is.

The server-side prepared statement count for the owner's thread is read after the statement close and after the
disconnect (`performance_schema.prepared_statements_instances`).

## Results

Final runs are listed at the end. Every case ran on both builds with identical results and no sanitizer report.

| Scenario | `Read()` | Continuity | Effect | Notes |
|---|---|---|---|---|
| unsigned_42 | 42 | same | applied | metadata type 8, flags 32929 (UNSIGNED) |
| unsigned_max | 18446744073709551615 | same | applied | exact `UINT64_MAX` |
| unsigned_zero | 0 | same | applied | |
| single_use | 42, then refused | same | applied | the second `Read()` on the drained statement refuses |
| reuse_after_reexecute | 42, then refused | same | none | statement executed again; second `Read()` refuses |
| signed_bigint | refused | same | absent | type 8 without UNSIGNED_FLAG |
| null_unsigned | refused | same | absent | |
| null_type | refused | same | absent | type 6 |
| string_type | refused | same | absent | type 253 |
| decimal_type | refused | same | absent | type 246 |
| truncation_warning | refused | same | absent | `CAST('42x' AS UNSIGNED)`: valid type, warning count 1 |
| warning_after_select | refused | same | absent | warning raised after the SELECT is seen at drain |
| two_columns | refused | same | absent | |
| zero_rows | refused | same | absent | statement close refused 2014, see finding 3 |
| two_rows | refused | same | absent | |
| three_rows_pending | refused | same | absent | close flushes the pending row without touching the protected buffer |
| extra_result_set | refused | same | absent | |
| no_result_set | refused | same | absent | |
| signal_before_select | refused (1644) | same | absent | |
| signal_after_select | refused (1644) | same | absent | |
| lock_wait_after_select | refused (1205) | same, partial work pending | absent | |
| deadlock_after_select | refused (1213) | ROLLED BACK | absent | |
| kill_before_result | refused (2013) | connection gone | absent | failed-connection closure, no fault |
| kill_during_drain | refused (2013) | connection gone | absent | failed-connection closure, no fault |
| autocommit_no_transaction | refused | committed | **applied** | finding 2 |
| read_only_transaction | refused | same | absent | status 24579 includes IN_TRANS_READONLY |
| internal_commit | refused | COMMITTED | **applied** | findings 2 and 3 |
| internal_commit_restart | **42** | **new EVENT_ID** | applied | finding 1 |
| implicit_start_transaction | **42** | **new EVENT_ID** | applied | finding 1 |
| wrong_connection_id | refused | same | absent | |

In every case the storage pages were protected from right after `Read()` until both handles were closed, with no
fault, on both builds.

## Findings

1. **A valid wire shape does not prove continuity.** When the procedure commits and starts a new transaction before
   the SELECT (`COMMIT; START TRANSACTION;` or an implicit-commit `START TRANSACTION`), `Read()` returns 42. The
   status flags are the same as for a clean call; only the oracle's `EVENT_ID` changes, and the marker was already
   committed before the owner's COMMIT. This matches the header's own comment that `EVENT_ID` continuity belongs to
   the owner. The owner must therefore check transaction identity independently before treating a value as proof.
2. **A refusal does not prove absence.** Under autocommit, and with an internal COMMIT inside the procedure,
   `Read()` refuses correctly, yet the marker is already committed. A refusal tells the owner not to proceed; it is
   not evidence that nothing happened. Recovery needs an independent readback.
3. **Statement close is not always sent after a refusal.** In `zero_rows` and `internal_commit` the refusal leaves
   the rest of the CALL response unread (`SERVER_MORE_RESULTS_EXISTS`). `mysql_stmt_close` then returns 1 with
   `CR_COMMANDS_OUT_OF_SYNC` (2014), COM_STMT_CLOSE is never sent, and the server keeps the prepared statement until
   the connection closes. `mysql_close` does not send COM_QUIT either; the socket is just dropped. The server
   released the statement and rolled back the transaction on disconnect. This is safe only if the owner closes the
   connection after every refusal, which the header's ownership comment implies but does not say. In
   `extra_result_set` libmysqlclient flushed the extra set and closed normally.
4. **Buffer lifetime held.** On every path tested, including both failed-connection cases and the pending-row
   flush in `three_rows_pending`, libmysqlclient did not touch the bound buffer after `Read()` returned. The
   control shows that a real fetch into it would have faulted.
5. **No application statement after a refusal.** In every refused case the owner thread's history shows only
   `Close stmt` and `Quit` (or nothing) after the CALL.

## Helper mutants

`pcs_mutants.py` builds scratch copies of the pinned header with one check removed and runs the plain build. A
mutant counts as killed only when the run exits 1 with FAIL lines.

| Mutant (check removed) | Result | Killed by |
|---|---|---|
| `no_unsigned_check` | killed | signed_bigint returns 42 and is committed |
| `no_in_trans_check` | killed | autocommit_no_transaction and internal_commit return 42 |
| `no_readonly_check` | killed | read_only_transaction returns 42 |
| `no_warning_check` | killed | truncation_warning returns 42 and is committed |
| `no_connection_id_check` | killed | wrong_connection_id returns 42 and is committed |
| `no_second_fetch_check` | killed | two_rows and three_rows_pending return 42 |
| `no_null_check` | killed | null_unsigned returns 0 and is committed |
| `reusable` (single-use guard) | killed | reuse_after_reexecute: the second `Read()` returns 42 |
| `no_extra_set_check` | survived, equivalent | see below |

8 of 8 counted mutants are killed. `no_extra_set_check` is reported but not counted. A CALL response always ends
with the CALL's own status packet, so after an extra result set the following `mysql_stmt_next_result` cannot
return -1 and the later check refuses the response anyway. No CALL response can tell the two versions apart.

## Final runs

Both from harness and client at `72405842`, with the pinned files extracted from `e149b3c8` and hash-checked.

| Run | Exit | Result | Evidence sha256 |
|---|---|---|---|
| `pcs-f1`, plain and ASan/UBSan | 0 | 801 checks / 0 failed, 64 runs | report `8c42574a…b8`, table `06f43643…64` |
| `pcs-fm1`, mutants (plain build) | 0 | 8 / 8 counted killed, 1 equivalent | log `f2725fe5…8e` |

`pcs-f1` ran 32 scenarios on each build. Checks by class: REAL_MYSQL 423, CLIENT_API 120, LIFETIME 120,
HELPER 68, HARNESS 66, CONTROL 4. The two builds gave the same result in every scenario, and neither printed a
sanitizer report.

## Limitations

- One server version (8.0.46) and one client library. MySQL 8.4 is a separate decision.
- GCC only. Clang was not used here.
- The test owner is mine, not the native owner. It shows how the class behaves when given a correctly prepared
  and executed statement; it says nothing about how Codex's integration will prepare, own or close its handles.
- Lifetime is checked by page protection from after `Read()` to closure. Accesses inside `Read()` are not
  separately checked beyond ASan/UBSan.
- Lost COMMIT acknowledgements are not repeated here; they concern the owner's COMMIT, not this class, and are
  covered by the C conformance run on Core #268.
- No worldserver build, no CI, no production roles, schema or dependencies.
