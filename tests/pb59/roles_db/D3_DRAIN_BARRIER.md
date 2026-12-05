# PB59 D3: admission and drain barrier controls on a real MySQL (test-only, owner-approved)

R9 showed that revoking the operator's `DELETE` just before COMMIT doesn't stop the commit, because MySQL checks
privileges per statement. CS01 chose D3 (a), with an **enforced administrative admission and drain barrier**
(#80 7423123607). The barrier has five steps:
1. disable new operations;
2. drain or terminate the affected sessions;
3. confirm transaction outcomes, and reconcile any uncertainty while custody is retained;
4. only then revoke or change authority;
5. reattest fresh sessions before reopening.

An account lock or a runbook promise alone is not enough. Codex owns the native session-admission contract. This
file covers the disposable controls and the runbook proposal.

`drain_barrier_case.cpp` runs the exact `OperatorClearance` as `pb59_operator` on a real connection. An
administrative action is taken through a root session at an exact statement of the operator's transaction: the
first `UPDATE` (the clearance record), the first `DELETE` (key release), or `COMMIT`. Before each case,
`run_drain_barrier_d3.py` empties the store and has the exact Writer write root (1,1). Afterwards it reads the
durable outcome as root.

Provisioning, isolation and approval are `run_lock_tables_d1a.py`'s: the plan accounts and grants, plus the D1-A
`LOCK TABLES` grant that the operator's `FOR UPDATE` reads need. The inventory proof is the harness's; the rest is
exact Core. The report sets `release_acceptance: false`.

## Results: 12 cases, 121 checks, 0 failed

| Case | Administrative action | At | Operator sees | Durable outcome |
|---|---|---|---|---|
| control | none | — | ClearedDurably | cleared |
| account_lock_mid_transaction | `ALTER USER … ACCOUNT LOCK` | first UPDATE | ClearedDurably; a new session is refused (3118) | **cleared** |
| revoke_before_release | `REVOKE DELETE` on both key tables | first DELETE | Unconfirmed (1142) | retained |
| revoke_before_commit | the same revoke | COMMIT | ClearedDurably | **cleared** |
| kill_query_is_not_drain | `KILL QUERY` | first UPDATE | ClearedDurably | **cleared** |
| drain_kill_mid_transaction | `KILL CONNECTION` | first UPDATE | Unconfirmed (2013) | retained |
| drain_kill_before_commit | `KILL CONNECTION` | COMMIT | Unconfirmed (2013) | retained |
| client_disconnect_mid_transaction | the client closes | first UPDATE | Unconfirmed | retained |
| commit_ack_lost | COMMIT applied, acknowledgement lost | — | **Unconfirmed** | **cleared** |
| failed_drain_other_account | the writer account tries `KILL CONNECTION` | first UPDATE | ClearedDurably; the kill is refused (1095) | **cleared** |
| same_account_can_kill | a second operator session runs `KILL CONNECTION` | first UPDATE | Unconfirmed (2013) | retained |
| reattest_fresh_session | `REVOKE DELETE`, then re-`GRANT` | before connecting | a fresh session sees the revoke (1142), then the grant | retained |

"Cleared" means the root's `cleared_at` is set and owner 500's keys are released. "Retained" means `cleared_at` is
still NULL and the owner and all 3 items are still held. Each case also checks that the operator account was
unlocked again before the next case.

## Findings for CS01 and Codex

1. **Step 1 alone doesn't stop work in flight.** An account lock refuses new sessions, but a session already in a
   transaction commits. This confirms CS01's point.
2. **Revoking doesn't drain.** A revoke placed before the privileged statement refuses it. A revoke placed after it,
   up to COMMIT, changes nothing. A barrier can't rely on where a transaction happens to be.
3. **`KILL QUERY` is not a drain.** A transaction between statements isn't interrupted. Only `KILL CONNECTION` (or
   the client disconnecting) ends it, and the server then rolls it back with custody retained.
4. **Step 3 must read the durable state.** After a lost COMMIT acknowledgement the operator reports Unconfirmed, but
   the root is cleared. The session's own report can't confirm the outcome.
5. **The drain needs an administrator.** Another account without `CONNECTION_ADMIN` can't end the operator's session
   (1095), and the transaction commits. A failed drain must stop the barrier.
6. **The operator account can end its own sessions without `CONNECTION_ADMIN`.** It is therefore not a trustworthy
   drain authority for itself.
7. **Fresh sessions see grant changes at once.** That makes step 5 enforceable: reattest on a new connection.

## Proposed barrier runbook (for CS01's decision; nothing here is implemented)

Run by an administrator with `CONNECTION_ADMIN`, never by the operator or writer account:
1. **Admission off:** set `ALTER USER <principal> ACCOUNT LOCK` for every principal being changed. New sessions get
   3118.
2. **Drain:** list the principal's sessions in `performance_schema.threads` (or `PROCESSLIST`) and
   `KILL CONNECTION` each one. Repeat until none remain. If any session survives, stop the barrier here: don't
   revoke.
3. **Confirm outcomes:** for every root the drained sessions touched, read `cleared_at` and the active keys directly
   from the database. Never take a session's own report. Whatever is uncertain stays retained and goes to
   reconciliation.
4. **Change authority:** revoke or grant only now.
5. **Reattest and reopen:**
   1. Unlock the account.
   2. On a fresh connection, attest the grants (#151 policy) before any custody work.
   3. Reopen only if the attestation is accepted.

Codex's native session-admission contract would enforce steps 1 to 3 inside Core: refuse new custody work while
admission is off, and report drained sessions as Unconfirmed with custody retained. A pre-commit re-check can be
defence in depth, but per CS01 it can't replace the barrier.

Evidence: `/root/pb59-custody-db-evidence/d3a2` at `f8031d40` (121 checks, 0 failed; report sha256 `2ac8e1f4…`).

## Running

```bash
python3 tests/pb59/roles_db/run_drain_barrier_d3.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```
