# Fixed marker executor on a real MySQL 8.0.46 (inert fixture)

TEST-ONLY evidence for CS01's Core #277. The routines the executor reaches are inert fixtures in disposable schemas.
This is not the production marker procedure, not an issuer or authority fence, not the #279 two-stage design and not
native acceptance. Nothing under `src/` changes on this branch.

## What is under test

All files come from `6944ea9163a96ca85b40e294618bb0acefc666b0` (Core #277). Each blob is checked before and after
extraction on every build:

| File | Blob |
|---|---|
| `PB59MySqlCustodyConnection.h` (native owner and executor) | `3754d74f0b85ef8f030442e2c489bec526d8eda6` |
| `PB59PreparedCallCompletion.h` | `b991f6350fc7c7b12dcd63fc33c104438a2932db` |
| `PB59PreparedCallTransactionIdentity.h` | `2931cc06003b7b772f5198659ca71d4fc606cfa5` |
| `PB59PreparedCallScalar.h` | `b78c41fc6779f34656ba0ac50067f65ff3e21067` |
| `MySQLWorkaround.h` | `04bfad2072f0468f235ddc0023475d827e90f602` |

**Build.** GCC 13.3, `-std=c++20 -Wall -Wextra -Werror -O1`, plain and with `-fsanitize=address,undefined`, against
the real MySQL 8.0.46 libmysqlclient (`MYSQL_VERSION_ID` 80046, so binding uses `mysql_stmt_bind_param`).

**Access to the private executor.** `nex_client.cpp` uses the same test-only explicit specialization of the friend
template `RecoveryProof::MySqlCustodyObserver<Authority, CurrentFence>` as #278. It only forwards to
`CaptureProtectedCallIdentity`, `ExecuteProtectedMarkerCall` and `CommitProtectedMutation`. No source is edited, no
friend is added and the production `MySqlRecoveryFence` is not redefined. Unlike #278, the test does not prepare
or execute any CALL itself: the executor prepares its own fixed SQL, binds its own 32-byte permit and completes its
own statement.

**Authority.** A test callback that counts its calls and refuses on a chosen call number. It stands in for the
future authority check and proves nothing about a real fence.

## Inert fixture

Each variant is its own schema holding `pb59_lock_restart_marker(p VARBINARY(32))` and
`pb59_record_restart_marker(p VARBINARY(32))`, the two names and the typed parameter the executor calls. A shared
schema `pb59_nex` holds a one-row `root` table (generation 7) and an `effect` table keyed by permit and kind. The
owner's default database selects the variant.

| Variant | Lock routine | Record routine |
|---|---|---|
| `nex_good` | logs `lock`, `SELECT generation FROM root ... FOR UPDATE` | logs `record`, `SELECT 1` |
| `nex_final2` / `nex_final0` | as good | logs `record`, `SELECT 2` / `SELECT 0` |
| `nex_signal` | logs `lock`, then `SIGNAL 45000` | as good |
| `nex_twoparam` | as good, with a second `q INT` parameter | same |
| `nex_commit_inside` | as good | logs `record`, `COMMIT; START TRANSACTION; SELECT 1` |
| `nex_noexec` | as good, but the owner has `SELECT` and not `EXECUTE` | same |
| `nex_missing` | absent | absent |

Every routine first signals unless the permit is exactly 32 bytes, so a short or missing bind fails visibly. The
owner account has `SELECT ON performance_schema.*`, `INSERT ON pb59_nex.effect` and `EXECUTE` (or `SELECT`) on each
variant schema, and nothing else. None of this is a production routine, grant or custody table.

## Four separate answers per case

- **Owner:** each executor return (`ExecuteProtectedMarkerCall` scalar or refusal, `CommitProtectedMutation`,
  ordinary `Commit()`/`ExecuteMutation`), how often the authority callback ran, and `Current()`/`Borrow()` after each
  step.
- **Continuity:** the owner thread's chain in `events_transactions_history_long`, which survives the owner closing.
  In the guarded case, `performance_schema.data_locks` also shows the root row's exclusive lock held between the lock
  and the record call.
- **Commit and CALL events:** top-level `statement/sql/commit` events and `statement/com/Execute` events with nested
  `statement/sp/*` children (an executed CALL) on the owner's thread, and the server error of each execute.
- **Row effect:** the `effect` rows for the case's permit, read by the root after the owner's session ended.

Every case also checks that the owner is closed after any refusal or any commit, is closed at the end, and leaves no
prepared statement on the server.

## Results

Both builds gave the same result in every scenario, with no sanitizer report. A value is the executor's scalar; `/n`
is the number of authority calls in that step.

| Scenario | Owner steps | Transactions | COMMIT | CALL | Server error | Effect |
|---|---|---|---|---|---|---|
| guarded_commit | lock 7/2, root X lock, record 1/2, protected true/1 | committed | 1 | 2 | - | lock, record |
| ordinary_commit_after_mutation | lock 7/2, record 1/2, `Commit()` **false** | rolled back | 0 | 2 | - | none |
| ordinary_mutation_after_capture | `ExecuteMutation` **false**, protected false/0 | rolled back | 0 | 0 | - | none |
| ordinary_mutation_control | `ExecuteMutation` true, `Commit()` true | committed | 1 | 0 | - | ordinary |
| wrong_generation (8 vs 7) | lock refused/1 | rolled back | 0 | 1 | - | none |
| zero_generation | capture false, lock refused/0 | rolled back | 0 | 0 | - | none |
| mutation_before_lock | record refused/0 | rolled back | 0 | 0 | - | none |
| lock_twice | lock 7/2, lock refused/0 | rolled back | 0 | 1 | - | none |
| mutation_twice | lock 7/2, record 1/2, record refused/0 | rolled back | 0 | 2 | - | none |
| commit_before_mutation | lock 7/2, protected commit false/0 | rolled back | 0 | 1 | - | none |
| final_scalar_two | lock 7/2, record refused/1 | rolled back | 0 | 2 | - | none |
| final_scalar_zero | lock 7/2, record refused/1 | rolled back | 0 | 2 | - | none |
| prepare_missing_routine | lock refused/1 | rolled back | 0 | 0 | 1305 at prepare | none |
| prepare_no_execute | lock refused/1 | rolled back | 0 | 0 | 1370 at prepare | none |
| parameter_count_mismatch | lock refused/1 | rolled back | 0 | 0 | parameter count | none |
| execute_signal | lock refused/1 | rolled back | 0 | 1 | 1644 at execute | none |
| execute_lock_wait_on_root_row | lock refused/1 | rolled back | 0 | 1 | 1205 at execute | none |
| zero_permit | lock refused/0 | rolled back | 0 | 0 | - | none |
| authority_refuses_preflight | lock refused/1 | rolled back | 0 | 0 | - | none |
| authority_refuses_completion | lock refused/2 | rolled back | 0 | 1 | - | none |
| authority_refuses_commit | lock 7/2, record 1/2, protected false/1 | rolled back | 0 | 2 | - | none |
| record_commits_inside | lock 7/2, record refused/1 | pinned commit, next rollback | 0 | 2 | - | **lock, record** |

In every case after a refusal, the owner sent no COMMIT of its own and later steps (including a protected commit)
were refused without calling the authority.

## Findings

1. **The executor reaches both fixed routines with the 32-byte permit and accepts only the expected scalars.** The lock
   call returned the captured generation and left the root row's exclusive lock held on the owner's transaction before
   the record call; the record call returned 1. Generation 8 against 7, a final 2 and a final 0 are each refused after
   one authority call: the scalar check runs before the completion's reattest, so the second callback never runs.
2. **Order is enforced without touching the server.** Record before lock, a second lock, a second record and a
   protected commit before the record are refused with no authority call and no extra CALL. A zero generation fails
   at capture, and an all-zero permit is refused before preflight.
3. **Real prepare and execute refusals close the owner before any protected commit.** A missing routine (1305), no
   `EXECUTE` privilege (1370) and a two-parameter routine are refused at prepare, after the preflight authority call
   and with no CALL executed. A `SIGNAL` (1644) and a lock wait on the root row (1205, with
   `innodb_rollback_on_timeout=OFF`) are refused at execute. In each, the transaction rolled back on close; for the
   execute refusals, the inert row the routine wrote before failing is absent.
4. **Guarded and ordinary paths stay apart.** Only `CommitProtectedMutation` after a completed record commits.
   Ordinary `Commit()` after the record, and `ExecuteMutation` after capture, are refused and close the owner; without
   capture, the ordinary path commits normally.
5. **Authority refusal at each point is final.** Refusing at preflight stops the CALL; at completion the CALL ran but
   its effect rolled back; at the protected commit no COMMIT is sent and everything rolls back.
6. **A routine that commits inside is refused but not undone.** With `COMMIT; START TRANSACTION` in the record
   routine, the executor refuses and closes the owner, but both inert rows are already committed. As in #278 finding
   3, the refusal is not proof of absence; the routine definition has to be trusted or attested separately.

## Executor mutants

`nex_mutants.py` builds a scratch copy of the pinned owner header with one check removed and runs the plain build. A
mutant counts as killed only when the run exits 1 with FAIL lines. Each pattern is checked to occur exactly once.

| Mutant | Check removed | Killed by |
|---|---|---|
| `no_generation_check` | lock scalar equals captured generation | wrong_generation: 7 accepted for 8 |
| `no_final_scalar_check` | record scalar equals 1 | final_scalar_two: 2 accepted, protected commit true |
| `no_lock_order_check` | lock only after capture | lock_twice: second CALL executed |
| `no_mutation_order_check` | record only after lock | mutation_before_lock: record 1, protected commit true |
| `no_commit_phase_check` | protected commit only after record | commit_before_mutation: COMMIT sent, lock row kept |
| `no_commit_authority_check` | authority call in protected commit | authority_refuses_commit: committed, no callback |
| `no_permit_check` | refuse an all-zero permit | zero_permit: CALL executed, lock returns 7 |
| `no_ordinary_mutation_guard` | `ExecuteMutation` refused after capture | ordinary_mutation_after_capture: accepted |
| `no_ordinary_commit_guard` | `Commit()` refused after protected start | ordinary_commit_after_mutation: committed |

All 9 are killed, each by a real server observation or an owner return that the unchanged executor does not give.
The commit-authority mutant first failed to compile in `nex-fm1` (its parameter became unused under `-Werror`);
`1687f818` keeps the parameter referenced, and `nex-fm2` is the complete rerun with all nine.

## Final runs

From harness and client at `36a50c54`, with the pinned files extracted from `6944ea91` and hash-checked.

| Run | Exit | Result | Evidence sha256 |
|---|---|---|---|
| `nex-f1`, plain and ASan/UBSan | 0 | 843 checks / 0 failed, 44 runs | report `93816a20…7b9f` |
| `nex-fm2`, executor mutants (from `1687f818`) | 0 | 9 / 9 killed | log `6f020256…993c` |

`nex-f1` ran 22 scenarios on each build. Checks by class: OWNER 526, REAL 229, HARNESS 88. Neither build printed a
sanitizer report.

## Limitations

- One server and client version (8.0.46), GCC only.
- The routines are inert fixtures that match the executor's two names and typed parameter. The production marker
  procedures, their definitions and their grants are not tested here.
- The authority callback is a test stub. No issuer, authority fence or definition attestation is involved, and this
  check says nothing about the #279 two-stage design.
- A lost COMMIT acknowledgement after `CommitProtectedMutation` is not repeated here; #268 covers that on the server.
- The owner's Performance Schema visibility and effect-table grant are test choices, not production grants.
- No worldserver build, no CI, no production roles, schema or dependencies.
