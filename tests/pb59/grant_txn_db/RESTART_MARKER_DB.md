# PB59: #200 restart marker on a real MySQL (test-only, owner-approved)

**Scope.** These tests run Codex's exact `PB59::Custody::RestartGrantMarker<Transport>::Record` from draft Core #200
(`0e218080`) on a disposable, socket-only MySQL 8.0.46, as CS01 asked (#80 7438512013, #81 7438283344): on the exact
child, in a separate process after a restart. The owner's approval of disposable account and role tests (#80
7422774902) covers them. Nothing touches a real database. The report sets `release_acceptance: false`.

**What is exact:** `Record` and everything it includes (`PB59WholeInventoryClearance.h` from #197, the sealed-grant
read, `LockGrantOriginals`), the custody `Writer` that writes the root and seal, the #190/#195 grant transaction that
materializes the items, the MySQL whole-inventory collector, and the boot scan.

**What is the harness's (not Core):**
- **The selected-set journal.** #200 proposes that the grant writer insert `pb59_custody_grant_write_set` and its
  members in the same transaction as the inventory rows. That writer doesn't exist yet. So setup writes the journal
  after #190 commits, and only where the grant commit was applied, as the atomic writer would. The encoding (typed
  columns) and digest (SHA-256 over a canonical field encoding) are this harness's.
- **The DDL** for the three proposed tables (`restart_marker_tables.test.sql`). #200 supplies none; the columns follow
  the design table.
- **The approval source:** a fixture review, plus a one-use approval row that the loader consumes on its own
  connection before the review is served.
- **The transport.** It reports `CURRENT_USER()` of the attested lease as the recovery operator.

**The operator is a real restricted principal.** The record phase connects as `pb59_restart_operator`, with a random
password held only in memory and in the child's environment. It has exactly what the design names:
- `SELECT` on the custody tables and the collector's tables;
- `LOCK TABLES` on the schema, which `FOR UPDATE` needs;
- `INSERT` on `pb59_custody_restart_marker`, and nothing else.

Each case checks that this principal is denied (1142) all of the following:
- clearing the root, or releasing the owner or the items;
- writing the journal;
- updating or deleting a marker;
- writing inventory;
- consuming an approval.

## Results: 37 cases, 991 checks, 0 failed

**After every case:**
- the root, its owner and its 3 original keys are still held;
- inventory is unchanged;
- the boot scan still reports `Unresolved`.

Where a marker is recorded, its row binds the restore epoch, the seal allocator, the journal's selection digest and
the lease principal. The exact #197 clearance still can't clear the root afterwards (`Refused`): **a marker carries no
release authority.**

| Case | Expected | Actual |
|---|---|---|
| Applied #190 commit, journal selects both, review exact | RecordedDurably | RecordedDurably |
| Grant acknowledgement lost, commit applied | RecordedDurably | RecordedDurably |
| Intentional subset: journal selects 777, 778 absent | RecordedDurably | RecordedDurably |
| Grant COMMIT never applied, no journal | Unconfirmed; verified-absent clearance still clears | Unconfirmed; **ClearedDurably** |
| Applied, but no journal | Unconfirmed | Unconfirmed |
| Journal: corrupt digest, count mismatch, wrong epoch, non-candidate item, `count = 2`, other owner | Unconfirmed | Unconfirmed (each) |
| Review: other selection digest, other candidates, other root, `VerifiedUnchanged`, operator is not the lease principal | Unconfirmed | Unconfirmed (each) |
| Zero approval digest | Refused | Refused |
| Selected both, then 778 or both deleted | Unconfirmed | Unconfirmed |
| Selected 777 only, 778 durable and in the review | Unconfirmed | Unconfirmed |
| Selected row changed after commit; the review matches the changed row, the journal doesn't | Unconfirmed | Unconfirmed |
| Selected row changed; rows moved to another owner; original equipment changed | Unconfirmed | Unconfirmed |
| Selected item in `mail_items`; selected item gift-wrapped | Unconfirmed | Unconfirmed |
| Root already has an in-uptime recovery child | Unconfirmed | Unconfirmed |
| Approval already consumed | Unconfirmed | Unconfirmed |
| `Record` twice on one adapter | RecordedDurably, then Refused | RecordedDurably, then Refused |
| Fresh session and fresh approval after a success | Unconfirmed, one marker | Unconfirmed, one marker |
| **Two leases race** (two approvals) | one marker | first RecordedDurably; the second **waits 1.5 s on the store lock**, then Unconfirmed |
| Operator identity changes mid-transaction | Unconfirmed | Unconfirmed |
| Lease killed before the inventory read | Unconfirmed | Unconfirmed |
| **Marker acknowledgement lost, commit applied** | Unconfirmed, marker durable once; a fresh session can't add one | as expected |
| **Marker COMMIT never applied** | Unconfirmed, nothing durable; a fresh session with a fresh approval records | as expected |
| Operator lacks `INSERT` on the marker table | Unconfirmed, nothing durable | as expected |
| **Forged journal after a not-applied grant** (see finding 1) | — | **RecordedDurably** |

Each `Unconfirmed` above consumed its approval: a retry needs a fresh one, as the design says.

**Mutants** (`restart_marker_mutants.py`; each runs its target cases plus the positive case on a new instance):
11 mutants: 9 caught, and 2 survive because another check backs them up.

| Mutant | Result |
|---|---|
| One-shot `_attempted` removed | caught: a second `Record` on the adapter is no longer Refused |
| Recovery-child check removed | caught: records over an existing child |
| Seal-candidate comparison removed | caught |
| Selection-digest comparison removed | caught |
| Byte-for-byte selected-row comparison removed | caught: records when only the journal disagrees |
| Unselected-candidate absence check removed | caught |
| Root binding check removed | caught |
| COMMIT result ignored | caught: both lost-acknowledgement cases |
| Operator continuity check removed | caught: both operator cases |
| Existing-marker check removed | **survives**: the marker's primary key refuses the duplicate `INSERT` |
| `VerifiedRecovered` check removed | **survives**: #197's `VerifyRows` accepts `InInventory` only under `VerifiedRecovered` |

The two survivors were not listed in advance in the first run (`rmk200m`), so it reported "unexpected". The list now
names both.

## Findings for CS01 and Codex

1. **The journal is the whole proof, so its integrity is the whole guard.** In the forged case:
   - nothing was applied;
   - an intervening writer then created 778 with #190's exact values;
   - a journal selecting only 778 was inserted.

   `Record` accepts this. To the adapter it is indistinguishable from an intentional subset, which the design allows.
   The contract therefore depends on who can write `pb59_custody_grant_write_set`/`_member`, and in which
   transaction. Proposed for the design:
   - only the grant writer principal gets `INSERT` there, with no `UPDATE` or `DELETE`;
   - the operator has no write access there (verified here: 1142);
   - the journal row should bind something only the materializing transaction holds, such as the grant lease
     identity and plan serial, so that a separate later insert by the same principal is detectable.

   Clearance, when it consumes markers, inherits the same dependency.
2. **The operator's grant set is sufficient and refuses everything else.** `LOCK TABLES` on the schema is needed for
   the `FOR UPDATE` reads (as D1-A found). It brings the same `LOCK TABLES` availability risk, so the D1-A
   bounded-admission control (`lock_wait_timeout`) applies to this lease too.
3. **Lost acknowledgements reconcile as designed.** After a lost marker acknowledgement, only a fresh session with a
   fresh approval can establish the outcome. If the commit applied, the marker exists exactly once and a second can't
   be added. If it didn't apply, the fresh attempt records.
4. **The race is serialized by the store lock.** A second lease waits on `LockStore` until the first commits, then
   finds the marker. The wait is unbounded today (row lock: `innodb_lock_wait_timeout`, default 50 s).
5. **Two checks are redundant on a real DB.** The existing-marker check is backed up by the primary key, and the
   resolution check by #197's `InInventory` rule. Each layer is still worth keeping, but neither is the only guard.

Evidence: `/root/pb59-custody-db-evidence/rmk200a`, 37 cases, 991 checks, 0 failed, report sha256 `389443ce…`;
mutants: `rmk200m`. Every input blob is recorded in the report.

## Running

```bash
python3 tests/pb59/grant_txn_db/run_restart_marker_acceptance.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```

```bash
python3 tests/pb59/grant_txn_db/restart_marker_mutants.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```
