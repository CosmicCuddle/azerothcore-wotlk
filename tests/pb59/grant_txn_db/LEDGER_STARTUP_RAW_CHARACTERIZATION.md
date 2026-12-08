# #244 characterization: ledger and startup, raw-path laundering, settlement, terminal key roles (test-only)

This is a test-only characterization child of Codex #244 at exactly `8c8cf0ef`, with the #248 harness `6694e835`,
assigned in CS01 #80 7515494858. It characterizes the current sources as they are. Nothing under `src/` changes, and
no pinned source, #244, #248 or an earlier child is altered. Release stays blocked on E2, E5, the startup attachment
and the raw-role bypasses. This child gives evidence for those; it does not accept them.

## Labels

Every new check carries one of these labels:

| Label | Meaning |
| --- | --- |
| `ACCEPTED_*` | Behaviour the current design intends: fail-closed or exact. It should still hold on the new implementation. |
| `DEFECT_E1_*` | Settlement (`DurableApprovalLedger::Reconcile`) accepts any in-process status source. There is no settlement-specific authority (E1/E2). |
| `DEFECT_E4_*` | A raw role login launders custody or the ledger into a settled or Ready state. |
| `DEFECT_E5_*` | An executed approval has no durable ledger spend coupled to it, and startup still reaches Ready. |
| `DEFECT_E6_*` | The retained terminal key is accepted with the same issuer identity or public key as another evidence role. |
| `GAP_*` | Fail-closed today, but there is no path out of the state. |

**A `DEFECT_*` check passes when the current code shows the defect.** It is expected to flip on the new
implementation, and those cases must then be rewritten as acceptance tests. Nothing here is accepted behaviour.

## Real versus simulated

| Real | Simulated (HARNESS) |
| --- | --- |
| Disposable MySQL 8.0.46, the fenced worker's native marker record, the exact fenced `ClearMySqlRestartGrant` with `MySqlRestartFenceBinding` (#243), and the #213 raw operator and clearer logins | **The startup topology fence:** `CurrentStartupFence` returns the status fence (`0x7E…`, token 7), or nothing for the fence-lost check |
| The exact `InspectGatewayStartup` over `MySqlGatewayStartupSession` (the real `MySqlCustodyObserver`: grant audit, identity, `READ ONLY` snapshot, the three boot queries) and `LedgerBootAuthority` | **The startup reader login:** the #240 status login (SELECT on the 10 custody tables through its default role) stands in for the startup reader. Its grant audit is #240's real privilege-table query |
| `DurableApprovalLedger` on a real SQLite file (instance 61): `TrySpend`, `Reconcile`, `Read` and `ReadExecutionDisposition` | **Ledger tampering:** direct SQLite writes to the ledger file (a trigger, an orphan resolution, an unrelated pending spend) |
| The exact `MySqlRecoveryStatusOwner` in live and retained mode, `DurableRecoveryStatusSource`, `RecoveryStatusReader` and `AuthenticateRecoveryStatusAttempt` | **The forged status source** of `settle244_forged_status_source`, plus every #240/#244 simulation: the caller, the evidence store, the attester and its keys, the record store and the clock |

There is one server, and nothing restarted or failed over. There were no production grants, and no crash, 8.4 or
failover work.

## Cases

| Case | Exercises | Result (c244b-u) |
| --- | --- | --- |
| `startup244_reconciled_record_then_fenced_clear` | E3, E1, E5 | Each step's startup result is checked:<br>- An empty ledger with a held root gives `Unresolved`.<br>- After spend and record (pending), `Unresolved`.<br>- With the startup fence absent, `Unconfirmed`, with no audit.<br>- **`DEFECT_E1`:** the owner-backed composition (below) commits `MatchingDurableSuccess` without the owner's `Inspect`. The owner then refuses `Inspect`. The root is still held, so startup gives `Unresolved`.<br>- After the exact fenced clear, `Ready`.<br>- **`DEFECT_E5`:** approval C is consumed in custody (`1`) but has no ledger spend (`0`). The ledger holds one spend with outcome 2 (`1\|2`).<br>- Ledger tampering keeps startup from `Ready`: a trigger gives `Unconfirmed`, and an orphan resolution or an unrelated pending spend gives `Unresolved`. Another instance ID gives an unknown disposition. Once the ledger is restored, `Ready`. |
| `startup244_fenced_clear_before_reconcile` | E3 | The spend is recorded, then fenced-cleared before any reconcile. Startup gives `Unresolved` (ledger pending). A reconcile after the clear is `Refused`, because status sees no held root. **`GAP`:** the spend can never be settled, so startup stays `Unresolved` with no path to `Ready`. |
| `startup244_unspent_record_and_clear` | E5 | **`DEFECT_E5`:** the fenced record and the fenced clear both run with no ledger spend. D and C are consumed in custody, the ledger is empty (`0\|-`), and startup gives `Ready`. |
| `launder244_operator_raw_marker_settles_unrecorded_spend` | E4 L2 | The worker spends, then terminates without recording.<br>- **`DEFECT_E4`:** the operator's own login inserts the exact marker a record of D would write. Owner-backed reconcile commits it, and the ledger reads `ExactSuccess` (5) for an execution that never recorded. D is never consumed.<br>- With the root held, startup gives `Unresolved`.<br>- **`DEFECT_E4`:** the exact fenced clear accepts the raw marker (`ClearedDurably`), and startup gives `Ready`. |
| `launder244_raw_clear_after_still_held` | E4 L3 | The worker spends and terminates without recording. Owner-backed reconcile honestly commits `StillHeld` (4), and startup gives `Unresolved`. **`DEFECT_E4`:** the clearer's own login clears and releases root 1 with no request and no approval consumed, and startup gives `Ready`. |
| `launder244_raw_clear_before_reconcile` | E4 L1 | The marker is recorded, then raw-cleared. **`ACCEPTED`:** reconcile is `Refused` and the ledger stays pending, so startup gives `Unresolved`. This is fail-closed, with the same `GAP` as above: the spend is never settleable. |
| `settle244_forged_status_source` | E1 | The marker is recorded durably. A status source that is not the owner authenticates the real signed evidence, then claims termination and returns a held, marker-free snapshot without opening MySQL.<br>- **`DEFECT_E1`:** `Reconcile` commits, and the ledger reads `ExactStillHeld` (4), contradicting the recorded marker.<br>- **`DEFECT_E1`:** the false outcome is final. The true owner-backed reconcile gives `AlreadyRecorded` with no read, while the owner's `Inspect` still sees `MatchingDurableSuccess`.<br>- **`DEFECT_E1`:** after the exact fenced clear, startup gives `Ready` on the false outcome. |
| `settle244_retained_owner_backed_reconcile` | E1, retained mode | The original observer is killed after attesting.<br>- **`ACCEPTED`:** no witness gives `Refused`, and a wrong caller gives `Refused`. The ledger stays pending.<br>- **`DEFECT_E1`:** the owner-backed composition in retained mode commits `ExactSuccess`, with 2 witness reads and 1 audit.<br>- A repeat gives `AlreadyRecorded`, and settlement makes no read. |
| `role244_terminal_key_roles` | E6 | The witness is bound from the real `ObserveTermination` before the observer is killed.<br>- **`DEFECT_E6`:** retained mode accepts (`MatchingDurableSuccess`) a terminal key that is the spend key, the review key, the intent key, the materialization-witness key or the marker key, each under the spend issuer's identity.<br>- **`DEFECT_E6`:** the harness's own terminal key shares the spend issuer identity, and the owner does not refuse it.<br>- **`ACCEPTED`:** a terminal key under an independent issuer identity is accepted. The spender's real spend signature replayed as the witness signature is refused before the audit (the encodings are domain-separated). |

**The owner-backed composition** is defined as:

```cpp
DurableRecoveryStatusSource source(owner, ledger, fence, Purpose::RecordRestartMarker, reviewKey, keys);
RecoveryStatusReader reader(source);
ledger.Reconcile(spend, issuer, reader);
```

It builds settlement from the owner's public status surface (`CurrentStatusFence`, `ReadAuthorizedStatusEvidence`,
`ConfirmStatusExecutionTerminated` and `ReadPrimaryStatusSnapshot`). `MySqlRecoveryStatusOwner::Inspect` is never
called, so its `_used` flag is not set. Its `_session.Abandon()` is not called either; the session closes when the
read-only snapshot finishes. Every call ended with no status session left.

## Findings

1. **E3 (accepted when attached):** the real startup gate is fail-closed against the real ledger:
   - a held root gives `Unresolved`;
   - a pending spend gives `Unresolved`;
   - a lost fence gives `Unconfirmed`;
   - a ledger trigger, an orphan resolution or an unrelated pending spend each block `Ready`.

   It reaches `Ready` only when custody is clear and every ledger spend has outcome 1 or 2.
2. **E3 gap:** once custody clears before reconcile (by the fenced clear or a raw clear), a pending spend can never be
   settled. `Classify` for `RecordRestartMarker` requires the root still held, so startup is stuck at `Unresolved`.
   Recovery from that state needs a new, defined procedure.
3. **E1 (defect):** `DurableApprovalLedger::Reconcile` accepts any `GatewayStatusSource`. It works without the
   owner's single-use `Inspect` (in both modes), and with a source that is not the owner at all and never touches
   MySQL. A false `StillHeld` outcome is final, and it counts as reconciled for startup.
4. **E4 (defect):**
   - The operator's raw marker is settled as success, and the exact fenced clear accepts it, reaching `Ready`
     without D ever being consumed.
   - The clearer's raw clear after an honest `StillHeld` reaches `Ready` without any approval.
   - The raw clear before reconcile is fail-closed (finding 2).
5. **E5 (defect):** nothing couples a ledger spend to an execution. A record and a clear with no spend at all reach
   `Ready`, and an executed clear approval is never in the ledger.
6. **E6 (defect against the selected requirement):** the retained owner accepts any pinned terminal key that verifies
   the witness, including every other evidence role's key under the spend issuer identity. Cross-record signature
   replay is refused by domain separation, and an independent issuer works. Nothing yet requires a distinct terminal
   key or issuer authority. This characterizes current acceptance only; the old pin is not changed.

## Unresolved proof gaps

- **The startup gate is not attached.** `InspectGatewayStartup` and `MakeGatewayDatabaseLoader` have no caller in
  any `src/**/*.cpp` at `8c8cf0ef`. E3 is proved at the header level on a real DB, not in the worldserver.
- **E2 and E5 await new source.** No settlement-specific authority and no admission/spend coupling exist to test.
  The `DEFECT_E1`/`DEFECT_E5` checks here are the cases a fix must flip.
- **The startup reader identity is simulated.** The #240 status login stands in for it, and the topology fence is
  simulated.
- **The raw-role bypasses are those of the #213 fixture grants.** The production grant set was not used.
- **The GAP state (finding 2)** has no defined recovery procedure to test.
- **No crash, 8.4 or failover work.** That remains planning only.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only startup244_reconciled_record_then_fenced_clear,startup244_fenced_clear_before_reconcile,startup244_unspent_record_and_clear,launder244_operator_raw_marker_settles_unrecorded_spend,launder244_raw_clear_after_still_held,launder244_raw_clear_before_reconcile,settle244_forged_status_source,settle244_retained_owner_backed_reconcile,role244_terminal_key_roles,status244_retained_witness_after_observer_loss,status240_owner_matching_record,fence243_entry_point_binding_record_and_clear,native_commit_records
```

| Run | Result | Report sha256 | Head |
| --- | --- | --- | --- |
| c244b-t | First pass, 9 new cases: 526 checks, 4 failed. Two harness errors: the AlreadyRecorded "reads nothing" checks counted the helper's follow-up `Inspect`. The other two failures are those cases' exit status. Every `DEFECT_*` and `ACCEPTED_*` expectation held | `67dad5d289afcecebddf73b8d6ef799d52e14492e172539efaa6eb94d630ea73` | `9d8a622c` |
| c244b-u | **13 cases, 737 checks, 0 failed**: the 9 new cases (527 checks, 61 of them `DEFECT_*`) plus 4 controls, `status244_retained_witness_after_observer_loss`, `status240_owner_matching_record`, `fence243_entry_point_binding_record_and_clear` and `native_commit_records` | `18eec6c91ce247d911f811a81e2222a0de5db9d9b9ca9c8f0d039fb3e8d81790` | `69edfb0f` |

**Pins:**
- `src/` at the run heads is identical to `8c8cf0ef`. The harness base is `6694e835` (#248).
- Exact source blobs: startup gate `a38e6737`, MySQL startup session `2c2ff66c`, custody boot `6543a42b`, custody
  observer `12855db5`, database admission `cc5dfd27` (not called), reconciliation `e91e92c9`, durable status
  `2594cb3d`, approval ledger `acf3bb61`, status owner `752331bf`, signed terminal recovery `1e90ebdc`,
  authenticated status `4d2755e3`, fenced clearance `3ba3c7f7`.
- Fixtures: `PB59Ed25519Fixture.h` `bcead15e`, `test_approval_ledger.py` `a1326ca5` (instance 61, format 2).
- Case source blob: `2587fad8` (c244b-u).
