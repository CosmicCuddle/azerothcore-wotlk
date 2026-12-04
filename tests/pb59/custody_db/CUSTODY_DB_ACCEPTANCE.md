# PB59 custody store: database-backed acceptance (test-only)

This runs the exact Core `PB59CustodyWriter.h` Writer and `PB59CustodyBoot.h` boot scan, unchanged, against a real
MySQL 8.0.46 server, using the exact `pb59_custody_v1.sql.in` schema. The offline fixtures use mocked sessions. This
run shows what the server itself does with the same statement texts: constraints, duplicate keys, locks, killed
connections, crashes and restarts.

It is a **developer acceptance fixture**. It has these limits:
- it is not a native store provider, and has no server caller;
- it is not wired into worldserver;
- it does not activate anything;
- it is not release acceptance.

Every report sets `release_acceptance: false`.

## Isolation

`run_custody_db_acceptance.py` refuses unless all of these hold:
- an explicit `--approval owner-approved:<reference>` is given;
- `/usr/sbin/mysqld` is exactly `8.0.46-0ubuntu0.24.04.5`;
- no other `mysqld` is running on the host;
- `--root` does not exist yet;
- the socket path fits `sun_path`.

Once those pass, the runner does the following:
1. **New datadir.** It initializes a new datadir under `--root`, with `--no-defaults`.
2. **Socket-only server.** It starts mysqld with:
   - `--skip-networking`;
   - `--mysqlx=OFF`;
   - a private `secure-file-priv` directory;
   - `innodb_flush_log_at_trx_commit=1`.
3. **Cases.** Each case runs in its own new database, with synthetic rows only.
4. **Crash cases.** For these, the runner SIGKILLs mysqld and restarts it on the same datadir.
5. **Teardown.** It shuts the server down and deletes the datadir, unless `--keep` is passed.

The runner reads no option file and opens no TCP port. It never connects to any other server.

mysqld runs as the invoking user. Running it as root needs `--allow-root-daemon`, and that is only for a throwaway
container.

## Test-only session

`mysql_marker_session.h` satisfies `MarkerSession` and `StartupSession` over one libmysqlclient connection:
- **Statements.** Every statement is a server-side prepared statement with typed parameters. The restore epoch is
  bound as 16 bytes.
- **`ReadInteger`.** It accepts exactly one row, with exactly one non-NULL integer column.
- **`BeginAttested`.** It requires all of the following:
  - the same connection on both the client and the server, meaning `mysql_thread_id` equals `CONNECTION_ID()`;
  - the exact server version;
  - `@@GLOBAL.innodb_flush_log_at_trx_commit = 1`;
  - the five custody tables on InnoDB.
- **`CommitDurably`.** It re-checks the connection before COMMIT.
- **`Abandon`.** It closes the connection, with no ROLLBACK, retry or reconnect.

These are the minimum checks a native provider must also perform. They are not a complete provider attestation: the
server identity, grants, binary log, replication and failover are not covered.

## Run

```bash
python3 tests/pb59/custody_db/run_custody_db_acceptance.py --root <new dir> \
  --approval "owner-approved:<reference>" [--allow-root-daemon] [--keep] [--case <name> ...]
python3 tests/pb59/custody_db/custody_db_mutants.py --root <new dir> --approval "owner-approved:<reference>" \
  [--allow-root-daemon]
```

The runner writes `<root>/report.json`, which contains:
- the git blob of each input;
- the server settings;
- every check, with its case, phase and detail;
- the restart evidence counted from the mysqld error log.

`custody_db_mutants.py` applies seven exact source and schema mutations, one per run, each on its own new instance.
It requires every mutant to make the run fail.

## Cases

Each outcome is one of three kinds:
- **success:** a durable write, with a receipt;
- **fail-closed:** nothing is written, or custody stays held, and no receipt is issued;
- **unconfirmed:** the Writer reports no write, but the server may hold one.

| Case | What it shows on the real server | Outcome |
|---|---|---|
| `schema_applies` | The template applies. 7 enforced CHECKs, 5 FKs and 5 InnoDB tables. Kind 3, an attempt outside the store, and a recovery across generations are each rejected by the server (3819, 1452, 3819). | n/a |
| `empty_store_boot` | The boot scan is Ready on an empty store, and after an allocation that holds no custody. It is Unconfirmed without accepted grants, on refused grants, and with two store scopes. Allocation is single-use per Writer. | n/a |
| `forward_persists` | The exact attempt, ordered members, active items and owner rows are present. The receipt is consumed once. The boot scan is then Unresolved, and the next Writer's allocation is refused. | success |
| `duplicate_owner` | A second forward for the same owner gets 1062 and rolls back fully. **The Writer is closed afterwards.** | fail-closed |
| `duplicate_item` | A forward that names an item held by another root gets 1062. Its whole transaction rolls back, including items inserted before the duplicate. | fail-closed |
| `recovery_exact` | The recovery row, members and receipt are exact, and no active rows are added. A second recovery for the same root gets 1062. | success, then fail-closed |
| `recovery_subset` | A recovery naming a subset of the root's items is accepted. | success |
| `recovery_new_item` | A recovery naming root items plus an item outside the root (the mixed grant) writes nothing, and the new item is never held. | fail-closed |
| `recovery_new_only` | A recovery naming only an item outside the root writes nothing. | fail-closed |
| `recovery_wrong_identity` | A recovery with another owner incarnation writes nothing. | fail-closed |
| `stale_writer_fenced` | After a second Writer allocates generation 2, the generation-1 Writer's forward writes nothing. Generation 2 succeeds. | fail-closed, then success |
| `allocation_blocked` | With a durable root held, a new Writer cannot allocate, and the generation does not advance. | fail-closed |
| `lock_contention` | With the store row locked, the forward gets 1205 and writes nothing. | fail-closed |
| `connection_killed` | `KILL CONNECTION` lands after the attempt row is inserted. The client sees 2013, there is no reconnect, the attempt row is rolled back and the boot scan is Ready. | fail-closed |
| `lost_acknowledgement` | COMMIT succeeded but its acknowledgement is treated as lost. There is no receipt, yet the marker is durable, and the boot scan is Unresolved. | unconfirmed (held) |
| `capacity` | 256 distinct owners are held. The 257th forward writes nothing. | fail-closed |
| `durability_attestation` | Allocation is refused when the server flush setting is 2, and for another server version. Nothing is written. | fail-closed |
| `crash_before_commit` | mysqld is SIGKILLed before the forward COMMIT. After restart, only the generation persists and the boot scan is Ready. | fail-closed |
| `crash_after_commit` | mysqld is SIGKILLed after the forward COMMIT. After restart, the exact rows and member order survive, the boot scan is Unresolved and the Writer is refused. | success, held |
| `crash_during_recovery` | mysqld is SIGKILLed before the recovery COMMIT. After restart, the root is kept, there is no recovery row and the boot scan is Unresolved. | fail-closed |

## What this does not show

- A native provider, startup wiring, the item save transaction, or the binding between a recovery receipt and the
  character save.
- Physical durability under power loss. SIGKILL is a process crash; it does not test fsync.
- Grants, the endpoint and the restore epoch procedure, which are covered by the separate grant isolation work.
- Clearance or reconciliation. There is no such operation in this contract, so no case can show custody being
  released after a successful command.

## Operator clearance (Core #179 `PB59CustodyClearance.h`)

These cases are compiled when `PB59CustodyClearance.h` is present. They run the exact `OperatorClearance` adapter
and its statements, through `MySqlClearanceSession`.

That session is a separate type for a reason: Core's `InspectBeforeUpdates` calls `ReadInteger(sql, {})`. One
session type that offered both the `Parameter` and `ClearanceParameter` overloads would make that call ambiguous and
fail to compile. A native provider needs separate startup and clearance session types, or distinct names.

**Harness only.** The session does not authenticate an operator principal and does not prove writer exclusion.
`VerifyWholeInventory` returns the fixture's verdict. The account and role cases (a sole operator principal, and
ordinary roles excluded) are **not** run; they need separate approval.

| Case | Real-server result | Outcome |
|---|---|---|
| `clear_unchanged_lifecycle` | Clearance writes the audit, releases the owner and item keys, and keeps the history and members. The boot scan goes from Unresolved to Ready. The next Writer allocates generation 2, and **the same bot with the same items is held again**. `VerifyWholeInventory` runs exactly once, inside the transaction. | success |
| `clear_recovered` | A root with its recovery child is cleared with resolution 2. The child is kept, the keys are released and the boot scan is Ready. | success |
| `clear_refusals` | Nothing is cleared and nothing is released, and the boot scan stays Unresolved, in each of these: an "unchanged" claim while a recovery child exists; another restore epoch; another operation ticket; reordered members; inventory not verified. The adapter is one-shot. | fail-closed |
| `clear_missing_key` | With one active item key removed, nothing is cleared and the remaining keys are kept. | fail-closed |
| `clear_killed_midway` | `KILL` after the audit UPDATE and the item DELETE, before the owner DELETE, rolls all three back. | fail-closed |
| `clear_lost_acknowledgement` | The adapter reports Unconfirmed, but the clearance is durable and a re-scan shows Ready. A replay of the cleared root is Unconfirmed, and the audit isn't rewritten. | unconfirmed (re-scan resolves it) |
| `clear_excludes_writer` | While the clearance transaction is open, a second connection's `LockStore` gets 1205. | serialization |
| `clear_crash_before_commit` / `clear_crash_after_commit` | After SIGKILL and restart, the root is uncleared with keys intact (boot Unresolved) in the first case, and cleared (boot Ready) in the second. | fail-closed / success |

The mutation controls add four clearance mutants, all caught (11/11 in total):
- skipping inventory verification;
- ignoring the store epoch;
- ignoring member order;
- ignoring the recovery child.
