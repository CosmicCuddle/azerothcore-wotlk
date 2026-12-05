# #228 physical fence: DB acceptance (test-only child)

This is a test-only child of Codex #228 (`a327038b`, which builds on #227 `f4d18aa9`). It was requested in CS01
#80 7446631156 and Codex #81 7446611740. It merges the #219 controls (`a4e7a21e`) so that the raw-path DEFECT
cases run alongside it. Nothing under `src/` changes. The #220, #225 and #226 pins stay frozen and are not part of
this branch.

## Real versus simulated

| Real (MySQL 8.0.46, disposable) | Simulated |
| --- | --- |
| `MySqlRecoveryFence::Bind` and `ConfirmTerminated`, and `BindPhysicalFence` on the exact native marker transport | The primary attestation handed to the fence: server UUID and timeline |
| The operator's dedicated login. A dedicated observer login holding only `SELECT ON performance_schema.threads` (no PROCESS) | "Another primary", "another incarnation" and "another timeline". There is one server, so these are claims the real server is asked to match, not other servers |
| `performance_schema.threads`, PROCESSLIST, `KILL`, `REVOKE`/`GRANT`, `pseudo_thread_id`, the fault proxy | — |

No authority, topology fence or execution disposition is involved. The fence's answers are what the server says.

## Cases (run c228a: 15 cases, 690 checks, 0 failed)

The 10 fence cases ran together with the 5 #219 DEFECT controls. Every raw-path DEFECT still passes.

| Case | Result |
| --- | --- |
| `fence_pre_begin_bind_record_after_close_absent` | **Before BEGIN:** an unbound fence does not confirm. The bind succeeds. A live bound worker is not reported terminated, and a second bind is refused. **Record:** the native record after the bind is `RecordedDurably`. **After close:** termination is confirmed. A different executor, UUID or timeline is not confirmed, and the bound claim still confirms. Observed: the observer sees other users' threads with only `SELECT` on `threads`. |
| `fence_observer_without_threads_select` | The observer's read of `threads` gets 1142, so the bind is refused. **Not wired:** the refused bind does not stop the native record (`RecordedDurably`). The unbound fence never confirms. |
| `fence_lookup_revoked_after_bind` | The bind succeeds, then the `SELECT` is revoked and the worker closes. Termination is not confirmed, and the fence closes the observer (0 observer sessions). Even after the re-grant, the lost observer never confirms. |
| `fence_observer_lost` | The observer is killed after the bind and the worker closes. Termination is not confirmed. A replacement observer cannot confirm the execution, because it never bound it. |
| `fence_wrong_primary_timeline_same_connection_id` | These are all refused, with the real worker and observer connection IDs: another UUID (the "matching numeric connection ID on a different primary" case); a bind claim that differs from the attested primary; an execution timeline different from the primary's; and a malformed UUID. A fence bound under another attested timeline does not confirm under the original lineage, but does confirm under its own. |
| `fence_execution_identity_reused_or_spoofed` | **Wrong ID:** an execution that names the observer's connection, or another live operator session, is refused. A positive control binds. **Impostor:** a root session sets `pseudo_thread_id` to the victim's ID, and its `CONNECTION_ID()` then reports the victim (1174, real 1175). Its bind is refused while the victim is live and after the victim has ended. **Ended victim:** the impostor's claim does not keep the ended victim "live" (termination is confirmed). The ended execution ID is refused by a fresh fence, by the fence on a new worker, and by the native lease. Connection IDs increased, and no real reuse could be produced. |
| `fence_lookup_session_states` | The bind is refused with any of: observer `autocommit=0`, observer in a transaction, observer reconnect on, worker in a transaction, or worker already begun. |
| `fence_commit_applied_ack_lost_terminated` | Proxy events: `commit_seen`, `commit_reply_swallowed`. The record is `Unconfirmed` and the marker is **present**. Termination is confirmed. |
| `fence_commit_not_applied_terminated` | Proxy events: `commit_seen`, `commit_dropped_before_server`. The record is `Unconfirmed` and the marker is **absent**. Termination is confirmed. |
| `fence_client_closed_server_still_running` | After the bind, the client sends `SELECT SLEEP(3)` and closes. The server thread is still `Query|SELECT SLEEP(3)`, so termination is **not** confirmed. Once the thread ends, termination is confirmed. |

Smoke run c228s covers `native_commit_records`, `writer_forged_journal_clears`, `clear_marker_approval_changed` and
`clear_ack_lost_applied`: 4 cases, 352 checks, 0 failed. This covers #228's changes to the connection and marker
transport.

## Findings

1. **The positive anchor holds on a real server.** An observer with only `SELECT` on `threads` sees the worker's
   row. Every refusal leaves the execution pending: a missing grant, a revoked grant, a killed observer, or a bad
   session state.
2. **Physical termination is independent of the commit outcome.** In both proxy faults the worker's thread ends and
   the fence confirms termination. One commit applied and the other did not. Termination never settles the outcome.
3. **"Client closed" is not "terminated".** The fence correctly reports a closed client whose server thread is
   still running as not terminated.
4. **`CONNECTION_ID()` alone can be spoofed** by any session with `SESSION_VARIABLES_ADMIN` (or `SYSTEM_VARIABLES_ADMIN`
   or `SUPER`). The fence is not fooled, because it ties `PS_CURRENT_THREAD_ID()` to `threads.PROCESSLIST_ID`. However,
   `MySqlCustodyConnection::Begin` and `Commit` still check identity with `SELECT CONNECTION_ID()` only. The operator
   roles hold none of those privileges (count 0). This matters only if a lease login ever gets one.
5. **Nothing is wired yet.** A refused bind does not stop the native lease from opening and recording. Codex states
   "no grant or runtime wiring was added". Until the lease requires a successful bind before BEGIN, the fence is
   advisory.
6. **The topology claims are simulated.** Wrong primary, incarnation and timeline are covered only as attestations
   the single real server fails to match. A second server, a restart or a failover were out of scope (no
   crash, 8.4 or failover escalation).
7. **Every #219 raw-path DEFECT still passes.**

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only fence_pre_begin_bind_record_after_close_absent,fence_observer_without_threads_select,fence_lookup_revoked_after_bind,fence_observer_lost,fence_wrong_primary_timeline_same_connection_id,fence_execution_identity_reused_or_spoofed,fence_lookup_session_states,fence_commit_applied_ack_lost_terminated,fence_commit_not_applied_terminated,fence_client_closed_server_still_running
```

| Run | Report sha256 | Head | Sources |
| --- | --- | --- | --- |
| c228a | `49e80864ef5f7fb146061d6524e34db1b53d2a08963095e9b3d6ea8d3221d637` | `3b0f516c` | Case source blob `9af8aa72`; fence header blob `e01e0cd7` |
| c228s | `8a9fc886722763c6904746d8398500b6884de63e65a89829ab2cb2175d0c40b4` | | |
