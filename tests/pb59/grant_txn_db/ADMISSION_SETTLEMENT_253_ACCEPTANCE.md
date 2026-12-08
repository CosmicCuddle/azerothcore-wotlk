# PB59 Core #253 admission and settlement: disposable DB acceptance of the #251 refusal controls

CS01 #80 7516150605: "prepare the existing E1/E4/E5/E6 negative controls for expected refusal on future exact pin
... Wait for exact new source before running database acceptance; report any fixture blocker." Codex #80 7517634295
and 7518369323 name the exact source: Core #253 at `3e67b9689e492cdcfcab9762387b07e9c2df05f0`. Its parent is #252
at `4054f6a677d2687d063b0ac757b07f626cad8680` (E1/E2 settlement), and #252's parent is #249 `5ea9d4ad` (E6). E4
stays pending its own pin and is not run here.

This is test-only acceptance on a disposable MySQL. It is not release acceptance: no merge, deploy, live DB, CI,
production grant or feature activation.

## Pins

| What | Value |
|---|---|
| Source under test | #253 `3e67b968`, merged into this branch. `git diff 3e67b968 HEAD -- src` is empty. |
| Harness | This branch, starting from #251 `44d9bd96`. The run's report records `head` `ee823648`. |
| Evidence | `/root/pb59-custody-db-evidence/c253c/report.json`, sha256 `9bd1dd0b63f138d8c6df305efad9e57c12abbe2bcb65d3edd4224eab714b6064` |
| Result | **9 cases, 637 checks, 0 failed** (232 `REFUSE_*`, 53 `POSITIVE_*`, 62 `LAYER_*`) |
| Approval | `owner-approved:#80-7422774902`. One mysqld, run as root with `--allow-root-daemon`. Passwords are random, passed by env and stdin, and not recorded. |

Source blobs recorded in the report:

| Header | Blob |
|---|---|
| RecoverySettlementAuthority | `0256214a` |
| MySqlRecoveryStatusOwner | `086d548f` |
| DurableApprovalLedger | `9cdfec94` |
| MySqlRestartGrantMarker | `a4b3cfc3` |
| MySqlRestartGrantClearance | `1f3eaa5a` |
| RecoveryProofPolicy | `ee20f694` |
| SignedRecoveryEvidence | `d95dc01f` |
| DurableRecoveryStatus | `583d248f` |
| MySqlRecoveryFence | `cda0c61b` |
| GatewayStartup | `a38e6737` |
| test_approval_ledger.py | `324836a6` |
| Ed25519Fixture | `bcead15e` |

Earlier runs:
- `c253a`: 637/0 on `3b83e415`.
- `c253b`: 637/0 on `f92aea3c`.

Both had the same outcomes. They are superseded for two reasons:
- `c253a` labelled the status-role REVOKE attempts that the grant audit caught as "fired-unobserved" instead of
  "observed". This was a classification fix only; every attempt's result was the same.
- Neither report recorded the settlement authority header's blob.

## How the harness runs both pins

`native_journal_case.cpp` checks `__has_include("PB59RecoverySettlementAuthority.h")`.

- **Built against #253 (`PB59_ADMISSION 1`):** the 8c8cf0ef-API code is compiled out. This covers the old marker and
  clearance sources, `FencedWorker`, `StatusRun`, `Reconcile`/`SettleThroughOwner`, and the #240–#251 cases.
  `--list` offers only the nine `admit253_*` cases.
- **Built against 8c8cf0ef:** the file preprocesses to #251's harness token for token. The only differences are a
  trailing enum comma and two `if (0 && …)`/`if (!0 || …)` guards in `main`. All 201 frozen cases build and list as
  before.

The frozen pins (#248/#250/#251) and their expectations are unchanged. No old suite was rerun.

Running it:

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root <new dir> --approval owner-approved:#80-7422774902 --allow-root-daemon
```

## Cases

Every case first records through the exact entry point, which spends the approval itself.

### E1, compile time (`static_assert`)

Each assertion holds on #253:

- `DurableApprovalLedger::Reconcile` cannot be called with a non-owner `RecoveryStatusReader`.
- `DurableApprovalLedger::CommitSettlement` is not public.
- `DurableStatusOwner<MySqlRecoveryStatusOwner<…>>` is false: the owner's status surface is private.

Each concept is also asserted true for a type that does expose the call, so these refusals are not vacuous.

### E5, compile time

Neither `MySqlRestartGrantMarkerTransport` nor `MySqlRestartGrantClearanceTransport` is constructible outside its
entry point. There is no exposing control type for these two checks.

### `admit253_e5_record_refusals_then_spent_record` (91 checks)

Ten record refusals run through `RecordMySqlRestartGrantMarker`. Each is checked to:
- return not-recorded (all `Unconfirmed`);
- leave the ledger, custody, journal, marker, root and keys byte-identical;
- leave the approval unspent;
- close its lease.

The ten refusals:
- no retained evidence;
- evidence for another execution;
- evidence for another root;
- spend signed by the marker key;
- review signed by the spend key;
- another operator;
- ExecutionTime before `spentAt`;
- ExecutionTime at `expiresAt`;
- a ClearRestart request (refused before any evidence read);
- another ledger instance (refused at `TrySpend`, after the fence bound).

**POSITIVE:** the unused approval with retained evidence for this execution returns `RecordedDurably`. The spend is
committed and pending (`1`), the lease is closed, and the execution is confirmed terminated.

**Replay:** the spent approval on a fresh execution is refused, and the first spend stays pending. Startup is
`Unresolved`.

### `admit253_e1_settle_refusals_then_owner_settles` (132 checks)

Eighteen `Settle` refusals. Each is checked to:
- be refused (another ledger instance returns `Unconfirmed`; all others return `Refused`);
- leave the spend pending;
- refuse a second `Settle` on the same owner;
- close the status connection.

Settlement grant refusals:
- another caller session;
- another approval;
- another purpose;
- another fence token;
- another spend digest;
- expired;
- not yet valid;
- `validFrom` zero;
- revoked before use.

Owner and source refusals:
- no settlement caller;
- another settlement principal;
- status caller unauthorized;
- topology fence lost;
- settled as another purpose;
- spend on another timeline;
- another ledger instance;
- retained evidence for another execution's spend;
- no retained evidence.

`LAYER_*` records where each refusal happened. The grant refusals happen at `Acquire`, with no evidence read and
0 statements.

**POSITIVE:** the owner's live-mode `Settle` returns `Committed`. The ledger reads `5` (ExactSuccess), and the
same owner refuses a second call. A new owner gets `AlreadyRecorded`. Startup with the root still held is
`Unresolved`.

### Revocation loops (37–44 checks each)

For N = 1, 2, …, a revocation lands after the Nth check. The loop stops at the first commit.

Checked:
- No attempt in which a later check saw the revocation commits.
- Every refused attempt leaves the spend pending (`1`).
- The commit that ends the loop is one where no check saw the revocation, and the ledger then reads `5`.

| Case | Revocation | Trail |
|---|---|---|
| `admit253_e1_caller_revoked_across_settlement` | status caller loses authorization after authorization N | 1–12 refused (observed), 13 committed: the 13th authorization is the commit's last check |
| `admit253_e1_status_grant_revoked_across_settlement` | real `REVOKE SELECT` on the marker table from the status role | 1–6 refused: the owner's grant audit saw `9\|9\|0\|0\|1`; 7 committed after the audit read `10\|10\|0\|0\|1`, with no denied read |
| `admit253_e1_settlement_caller_changed_across_settlement` | `CurrentSettlementCaller` returns another session after read N−1 | 1–6 refused, 7 committed: never fired, 6 reads |
| `admit253_e1_settlement_grant_expired_across_settlement` | the grant clock passes `validUntil` after read N−1 | 1–5 refused, 6 committed: never fired, 5 reads |
| `admit253_e1_settlement_grant_revoked_across_settlement` | `RecoverySettlementAuthority::Revoke()` on another thread at authorization N, waited on for 200 ms | 1–10: the revoke completed and the attempt was refused; 11: the revoke **blocked behind the admitted commit's lease**, the commit stood, and afterwards `Acquire` of the same target failed |

### `admit253_e6_terminal_signer_overlap_before_settle` (112 checks)

The original observer is killed first.

Twelve terminal keys are refused by `Settle` in retained mode before any read: 0 authorizations, evidence, terminal,
audit, settlement-caller and clock reads, and 0 statements. The spend stays pending. The keys:
- each of the six role keys under the shared issuer;
- the frozen #248/#250 `TerminalKey` (a distinct key, but the shared issuer 0x71);
- the same key at version 2;
- the spend and review public keys under issuer 0x73;
- key version 0;
- a zero issuer.

**POSITIVE:** `FutureTerminalKey` (issuer 0x72) settles from retained evidence. The result is `Committed` and the
ledger reads `5`.

### `admit253_e5_clear_refusals_then_spent_clear_to_ready` (108 checks)

This case first records, then settles that record (`5`).

Ten clearance refusals run through `ClearMySqlRestartGrant`. Each is checked to return not-cleared, change nothing
and leave approval C unspent. The refusals:
- no retained evidence;
- no marker witness;
- marker witness signed by the spend key;
- prior marker with another marker approval;
- prior acknowledged under C;
- evidence for another execution;
- the marker principal as operator;
- ExecutionTime at expiry;
- another ledger instance;
- the record bundle on the clear entry point.

**POSITIVE:** the clearance with C spent returns `ClearedDurably`. The root is cleared by `pb59_restart_clearer`,
the custody keys are released, and C is pending.

**Replay:** C again is refused.

Startup with C unsettled is `Unresolved` (`PendingOrUnknown`). `Settle` of C returns `Committed` (`5`). Startup is
then **`Ready`** (`AllReconciled`).

## #251 control mapping

| #251 control | On #253 |
|---|---|
| `refuse_e1_non_owner_false_still_held`, `refuse_e1_non_owner_false_success` | Compile time: no `Reconcile` with a non-owner reader, and `CommitSettlement` is private |
| `refuse_e1_owner_surface_without_inspect` | Compile time: `DurableStatusOwner` is false for the owner. Retained mode goes through `Settle` (E6 case). |
| `refuse_e1_caller_revoked_across_settlement` | `admit253_e1_caller_revoked_across_settlement` |
| `refuse_e1_grant_revoked_across_settlement` | `admit253_e1_status_grant_revoked_across_settlement`, plus #252's own settlement grant: `…_settlement_grant_expired_…` and `…_settlement_grant_revoked_…` |
| `refuse_e5_unspent_record` | `admit253_e5_record_refusals_then_spent_record`. The entry point now spends, so "unspent" becomes "no valid retained spend for this execution". |
| `refuse_e5_unspent_clear` | `admit253_e5_clear_refusals_then_spent_clear_to_ready`, with the positive spent clearance |
| `refuse_e6_terminal_signer_overlap` | `admit253_e6_terminal_signer_overlap_before_settle`, through `Settle` |
| `refuse_e4_raw_marker_settle_or_ready`, `refuse_e4_raw_clear_ready` | **Pending E4's own pin** (Codex #80 7518369323) |

## Fixture blockers from #251

1. **Shared-issuer `TerminalKey`.** Refused on #253 as expected (`REFUSE_E6_distinct_key_shared_issuer`). Positives
   use `FutureTerminalKey`.
2. **No ClearRestart spend fixture.** Resolved here. `ClearEvidence` builds C's bundle with these pieces:
   - the marker recorded under D;
   - the clearer's review R_C;
   - the spend for the exact clear execution;
   - the same materialization;
   - `AcknowledgedMarker{marker, approval A, timeline}`;
   - a marker witness signed by the marker key.
3. **Settlement API unknown.** Resolved: `Settle` with `RecoverySettlementAuthority`.
4. **E4 relies on the #213 fixture grants.** Still open; E4 waits for its pin.
5. **Simulated pieces.** See below.

No new fixture blocker.

## Real and simulated

**Real:**
- MySQL 8.0 with the operator's, clearer's, fence observer's and status observer's logins and their grants; REVOKE;
  KILL; `performance_schema`;
- the exact `RecordMySqlRestartGrantMarker` and `ClearMySqlRestartGrant`;
- `MySqlRecoveryFence`;
- `MySqlRecoveryStatusOwner::Settle` and `RecoverySettlementAuthority`;
- `DurableApprovalLedger` on the runner's SQLite file, initialized by Codex's `initialize_approval_ledger`;
- the startup gate;
- Ed25519 over OpenSSL.

**Simulated (HARNESS):**
- the retained-evidence store and execution clock behind the record and clear source;
- the lease attestation (PROCESSLIST) and the operator identity;
- the status caller and topology fence (as in #240/#244);
- the settlement caller's principal and session;
- the settlement grant's provisioning and clock;
- the terminal attester;
- the signing keys (public deterministic fixture seeds).

No row, approval or evidence in these databases is an authentic committed selection.

## Not covered

- E4, which waits for its own pin.
- Concurrent settlements from several processes.
- A crash between the SQLite commit and `Settle` returning.
- Hosted CI.

Revocation during a commit is covered only for `Revoke()` within one process (above). The crash, 8.4 and failover
work stays planning only.
