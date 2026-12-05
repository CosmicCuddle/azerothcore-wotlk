# PB59 D1-A: explicit LOCK TABLES contention on a real MySQL (test-only, owner-approved)

CS01 chose D1-A for the initial review candidate (#80 7423123607). MySQL needs `LOCK TABLES` on the dedicated
custody schema (or table `UPDATE`/`DELETE`) before the designated writer and operator can run `FOR UPDATE` reads. So
those two principals get exactly that privilege, and the #151 policy allows exactly that exception. The same
privilege lets either account hold an explicit table lock. CS01 asked for that availability risk to be tested:
contention, bounded admission, release on disconnect, and operational recovery.

`run_lock_tables_d1a.py` provisions a disposable, socket-only MySQL 8.0.46 server as `run_roles_db_acceptance.py`
does, using the plan accounts and grants plus exactly the D1-A grant (R7's inactive role is left out). One `mysql`
client holds `LOCK TABLES pb59_custody_store READ` or `WRITE`. `lock_tables_case.cpp` runs the exact custody
`Writer` (`AllocateGeneration`, `InsertForward`) or the exact boot scan as the blocked side. Raw probes cover
statements the drivers don't run. Passwords are random and live only in process memory and the children's
environment. The report sets `release_acceptance: false`.

## Results: 62 checks, 0 failed

**Who can lock, and what a lock grants:**
- The world account can't lock custody tables (1044).
- The writer and operator can lock custody tables, but not character tables (1044).
- A `WRITE` lock adds no write power: the operator's `UPDATE` of the store is still denied (1142).
- The operator can't read `performance_schema.metadata_locks` (1142), so it can't see who holds a lock.

**What a held lock blocks:**

| Holder | Lock | Blocked side | Waits? | After release |
|---|---|---|---|---|
| operator | WRITE | exact Writer | yes, on a metadata lock (`PENDING`) | completes in about 10 ms: generation 1, root `InsertedDurably` |
| writer | READ | exact Writer | yes | completes |
| writer | WRITE | exact boot scan | yes | `Ready` |
| writer | READ | exact boot scan | no: it completes while the lock is held | — |
| operator | WRITE | ordinary writer's exact store read, `FOR SHARE NOWAIT` | **yes: `NOWAIT` doesn't apply to table locks** | completes |
| (pending) | WRITE, still waiting on an open reader | exact boot scan | **yes: it queues behind the waiting lock** | `Ready` |

**Release:** the blocked Writer completes within 2 s of each release path:
- `UNLOCK TABLES`;
- a clean client disconnect without unlocking;
- a client crash (`SIGKILL`);
- an administrator's `KILL CONNECTION`.

**Bounds:**
- MySQL's default `lock_wait_timeout` is 31,536,000 s (one year), and no PB59 session sets a lower one. Without a
  bound, a held lock stalls the Writer, the boot scan and the ordinary writer's store read indefinitely.
- `innodb_lock_wait_timeout = 1` doesn't bound the wait; it applies to row locks only.
- `lock_wait_timeout = 2` does. The exact Writer then fails `AllocateGeneration` after 2.01 s with 1205, and nothing
  becomes durable (store generation, attempts and active owners are unchanged). Once the lock is released, a retry
  succeeds.

**Visibility:** an administrator finds the holder through `performance_schema.metadata_locks` joined with
`performance_schema.threads`. The test returned exactly the holder's connection id and user.

## Findings for CS01 and Codex

1. **The stall is unbounded today.** A writer or operator session that holds `LOCK TABLES` stops custody writes, the
   boot scan (so a worldserver start), and the ordinary inventory writer's store read, for up to a year. `NOWAIT`
   doesn't help.
2. **A waiting lock already blocks readers.** A `LOCK TABLES ... WRITE` that is still waiting queues new readers
   behind it. One stuck reader plus one lock request can therefore stall the boot scan, even though nothing holds
   the table exclusively yet.
3. **Release is reliable.** Every way the holder's connection ends releases the lock at once, with no partial
   custody state.
4. **Bounded admission works at the session level.** A session `lock_wait_timeout` turns the stall into a clean,
   retryable failure.

## Proposed controls (for CS01's decision; nothing here is implemented)

- **Bounded admission (Codex, native):** every PB59 custody session (writer, operator, boot, ordinary writer) sets
  `SET SESSION lock_wait_timeout = <small bound>` after it connects. It treats 1205 as Unconfirmed or Refused,
  retains custody, and never retries inside the same transaction. A global setting would also bound unrelated
  sessions, so it is not proposed.
- **Nothing in Core issues `LOCK TABLES`.** The privilege exists only because `FOR UPDATE` requires it. A held custody
  table lock is therefore always anomalous. An attestation or monitoring check can alert on any `GRANTED` table lock
  on the custody schema.
- **Runbook: recovering from a stall (administrator, not the operator):**
  1. Find the holder through `performance_schema.metadata_locks` and `threads`.
  2. Confirm it is a custody principal.
  3. `KILL CONNECTION` it.
  4. Re-run the boot scan.
  5. Any writer that timed out reported 1205 with nothing durable, so it retries normally. Custody stays retained
     throughout.
- **Keep investigating D1-B separately**, as CS01 directed. It would remove the `LOCK TABLES` grant entirely.

Evidence: `/root/pb59-custody-db-evidence/d1a3` at `887a3d51` (62 checks, 0 failed; report sha256 `9b6c042c…`); every
input blob is recorded in the report. The runner was re-run after its provisioning moved into shared functions:
`d1a4` at `f8031d40`, 62 checks, 0 failed (`224017ed…`).

## Running

```bash
python3 tests/pb59/roles_db/run_lock_tables_d1a.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```
