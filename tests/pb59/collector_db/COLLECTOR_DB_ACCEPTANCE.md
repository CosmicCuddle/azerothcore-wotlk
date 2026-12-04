# PB59 locked whole-inventory collector on a real MySQL (test-only)

`run_collector_db_acceptance.py` builds Core #182's exact `ReadLockedMySqlInventory`, with
`PB59MySqlWholeInventoryCollector.h`, `PB59WholeInventoryCollector.h` and the readback headers unchanged, against the
real libmysqlclient. It runs on a disposable, socket-only MySQL `8.0.46-0ubuntu0.24.04.5`.

**What is exact.**
- The base character schemas are this checkout's: `character_inventory`, `item_instance`, `character_gifts`,
  `mail_items`, `auctionhouse`, `guild_bank_item`, `item_refund_instance`, `item_soulbound_trade_data`,
  `item_loot_storage`, `character_aura` and `recovery_item`.
- The stable Core `c748fe78` migration `2026_11_03_00.sql` (which adds `recovery_item.ItemGuid`) is read from git and
  applied.

**What is harness-only.**
- The rows are synthetic.
- The session only checks the exact connection token. It has no writer-exclusion witness and no schema attestation.
- The operator transaction is a plain `START TRANSACTION` at the stated isolation level.
- The lock counts come from `performance_schema.data_locks`, read while the transaction is open.

Every report sets `release_acceptance: false`.

## Results: 50 checks, 0 failed

| Case | Real-server result |
|---|---|
| Owner scan of 70 items | All 70 links are read across two keyset pages, in numeric order (2, 10, 100 first), with 70 instances and the gift row. Owner item 1000, which another character uses as a bag, is reported as a reference. |
| Requested extra keys | The foreign link reaches the comparison with its real owner. The orphan instances are read. The references from `recovery_item.ItemGuid`, mail and aura (on the unlinked key) are all reported. The absent key has no rows. |
| Missing `recovery_item.ItemGuid` (pre-migration schema) | Refused. |
| Wrong connection token | Refused. |
| More than 4096 owner links | Refused. |
| Lock held on the owner's own inventory row | Refused immediately (`NOWAIT`), in under 2 s, at both isolation levels. |

## Finding: unindexed reference scans with `FOR SHARE NOWAIT`

Several reference lookups have no usable index, so InnoDB scans the whole table and takes a lock on every row it
visits:

| Table | Predicate | Index |
|---|---|---|
| `recovery_item` | `ItemGuid IN (...)` | none: the stable migration adds the column without a key |
| `item_loot_storage` | `containerGUID IN (...)` | the table has no key at all |
| `character_aura` | `itemGuid IN (...)` | `itemGuid` is the third primary-key column |
| `character_inventory` | `bag IN (...) AND guid <> ?` | covering secondary index only |

What that does on the real server:

1. **REPEATABLE READ scans lock every row in some tables.** One owner scan of 70 items took 345
   `character_inventory` record locks, which covers the whole table including an unrelated character's 200 rows. It
   also took 52 `recovery_item` locks, which is every row plus the supremum.

   Under READ COMMITTED the same scan held 141 and 0 respectively, because InnoDB releases the locks on rows that
   don't match.
2. **A lock on an unrelated character's row refuses clearance, at both isolation levels.** This happens for:
   - any `recovery_item` row;
   - any `item_loot_storage` row;
   - any `character_aura` row, when the key has no matching aura.

   With the world online, any player's recovery, loot-storage or aura write in flight therefore refuses clearance.
   Under REPEATABLE READ, clearance also blocks every such writer realm-wide until it commits.
3. **Whether it fails depends on row order.** With a matching aura, `LIMIT 1` stopped the scan before it reached the
   locked row. Inventory bag scans read the covering secondary index, so they didn't conflict with a clustered-row
   lock. The outcome therefore depends on data order, not on the request.

**Options for Codex and CS01:**
- run clearance only with all world writers stopped (the writer exclusion the contract already requires), and record
  that as an explicit operational precondition;
- add indexes through a reviewed Core SQL update, for `recovery_item.ItemGuid`, `item_loot_storage.containerGUID`,
  `character_aura.itemGuid` and `character_inventory.bag`;
- read references without locking, inside the attested snapshot, under writer exclusion.

## Not shown

- Native authentication.
- Sealed grant capture.
- Clearance commit through #181's adapter, and the comparison verdict.
- Accounts and roles: see the plan below.
- MariaDB.

# Least-privilege account and role acceptance plan (PLAN ONLY, nothing run)

CS01 #80 7412516867: **do not create accounts or roles, or run permission-changing tests, until the owner
explicitly approves.**

When approved, everything runs on a new disposable, socket-only instance with `partial_revokes=OFF` and
`activate_all_roles_on_login=OFF`, using synthetic rows and the exact custody statements. Custody tables live in
`acore_pb59_custody` and character tables in `acore_characters`, which matches the paired-restore contract of
Core #161.

## Accounts and exact grants

| Account (`'name'@'localhost'`, auth_socket or a disposable password) | Grants |
|---|---|
| `pb59_writer` | `SELECT, UPDATE (last_generation)` on `acore_pb59_custody.pb59_custody_store`; `SELECT, INSERT` on `pb59_custody_attempt`, `pb59_custody_member`, `pb59_custody_active_owner` and `pb59_custody_active_item`. Nothing on `acore_characters`. |
| `pb59_operator` | `SELECT` on all five custody tables; `UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest)` on `pb59_custody_attempt`; `DELETE` on `pb59_custody_active_owner` and `pb59_custody_active_item`; `SELECT` on the eleven character tables the collector reads. Whether `FOR SHARE` also needs `UPDATE`, `DELETE` or `LOCK TABLES` on 8.0.46 is case R8. |
| `acore_world` (the ordinary server role) | The usual `acore_characters` privileges; **nothing** on `acore_pb59_custody`. |
| `pb59_broad` (negative control) | `ALL ON acore_pb59_custody.*`. |

## Cases (expected results)

| # | Case | Expected |
|---|---|---|
| R1 | W1 forward, recovery and boot flows as `pb59_writer` | Same results as the root run. |
| R2 | `pb59_writer` tries `UPDATE ... SET cleared_at`, `DELETE FROM pb59_custody_active_*`, `DROP` or `ALTER` | 1143 or 1142. Rows unchanged. |
| R3 | #179 clearance as `pb59_operator` | `ClearedDurably`. Boot scan Ready. |
| R4 | `pb59_operator` tries `INSERT` into an attempt, or `UPDATE last_generation` | 1142 or 1143. |
| R5 | `acore_world` tries SELECT, INSERT, UPDATE or DELETE on any custody table | 1142. |
| R6 | Grant-isolation audit (#151 policy, format-2 record) for each account | Writer and operator ACCEPTED for their profiles. `acore_world` gets no access to custody. `pb59_broad` REFUSED. |
| R7 | A role granted to the writer but not active (`CURRENT_ROLE() = NONE`) | The policy treats it per #151: an inactive role is still listed and judged. Activation is refused by the session check. |
| R8 | The #182 collector as `pb59_operator` with `SELECT` only, then with `SELECT` + `UPDATE` | Records exactly which privileges `FOR SHARE NOWAIT` needs on 8.0.46. Grant the minimum that passes. |
| R9 | `REVOKE` during an open operator transaction | Documents whether the transaction can still commit. The expected fail-closed behaviour is a re-check before COMMIT. |

Teardown drops the whole instance. No account is ever created on any shared or owner server.

# End-to-end whole-inventory clearance (#179 + #181 + #182) on a real MySQL

`run_clearance_e2e_acceptance.py` runs these exact Core parts together:
- the custody Writer and boot scan;
- the #179 `OperatorClearance` statements;
- the #181 `WholeInventoryClearance` adapter and row verdict;
- the #182 locked collector.

They run through a test-only transport (`clearance_e2e_case.cpp`). Each case gets a new database holding the exact
base character schemas, the stable `recovery_item.ItemGuid` migration and the exact custody schema template.

**Harness-only parts.**
- The "authenticated review" and the "sealed grant set" are fixture inputs.
- The transport authenticates no operator and proves no writer exclusion.
- Custody and character tables share one database, so the unqualified statements of both run on one connection.

**Result: 13 cases, 91 checks, 0 failed.** The owner holds originals 101–103 (the write set) and untouched original
104.

| Case | Result |
|---|---|
| `unchanged_whole_inventory` | Cleared: keys released, audit written, boot Ready. |
| `recovered_with_grant_in_inventory` (grant 777 reviewed as in inventory, with a recovery child) | Cleared. |
| `absent_grant_truly_absent` | Cleared. |
| `missing_untouched_original` (104 gone) | Refused. Nothing cleared, boot Unresolved. |
| `extra_item_in_inventory` | Refused. |
| `original_in_another_slot` (only the link row differs) | Refused. |
| `original_count_changed` (for example a stack merge) | Refused. |
| `absent_grant_found_under_another_owner` | Refused. |
| `absent_grant_found_in_mail` (a mail row only) | Refused, by the external reference. |
| `original_referenced_by_recovery_item` | Refused, by the `ItemGuid` reference. |
| `sealed_set_disagrees_with_review` | Refused **before any collector I/O**. |
| `transaction_replaced_after_readback` | Refused. |
| `connection_killed_after_readback` (real `KILL`) | Refused, and nothing is cleared. |

**Mutation controls,** applied to a temporary copy of `PB59WholeInventoryClearance.h` and then restored:
- ignoring `externalReferences` flips the mail and `recovery_item` cases to cleared, so they are caught;
- dropping the link comparison flips only `original_in_another_slot`, so it is caught. Before that case existed,
  this mutant survived, because every other negative case also differs in instance rows.

# Index proposal comparison (Codex #80 7421926846; disposable only, no release migration)

`run_collector_index_matrix.py` provisions four databases:
- no keys, on the small fixture;
- the proposed keys, on the small fixture;
- no keys, with 20,000 extra unrelated rows in each of the four tables;
- the proposed keys, with the same 20,000 rows.

The proposed keys are `recovery_item(ItemGuid)`, `item_loot_storage(containerGUID)`, `character_aura(itemGuid)` and
`character_inventory(bag, guid)`.

Each database is run under both isolation levels, with key sets of 1 miss, 1 hit and 65 keys, and with these held
locks: none, an unrelated row in each scanned table, and the relevant row (a locking read, a delete, and an update
of an unindexed column). That is 144 runs. The runner also EXPLAINs the collector's exact reference statements
(`print_reference_sql.cpp`).

| Database | Chosen access (64-key reference statements) | REPEATABLE READ locks for 65 keys (`recovery_item` / `item_loot_storage` / `character_aura` / `character_inventory`) | Unrelated-row lock refuses? | Time for 65 keys |
|---|---|---|---|---|
| No keys, 20k rows | full scans (`ALL` / `index`) | 20125 / 20099 / 20196 / 20301 | yes: `recovery_item`, `item_loot_storage`, `character_aura` (both isolation levels) | 61 ms (RR), 110 ms (RC) |
| Proposed keys, 20k rows | `range` on all four | 2 / 1 / 1 / 7 | **no** (both isolation levels) | 6 ms |
| Proposed keys, tiny fixture | `index` (the optimizer prefers a full index scan on tiny tables) | 53 / 22 / 53 / 6 | yes, for `recovery_item` and `item_loot_storage` | — |

**Relevant-row behaviour changes with the keys.** The reference read becomes a covering secondary-index read, which
locks only the secondary record:
- an uncommitted **delete** of the relevant `recovery_item` row still refuses immediately (`NOWAIT`);
- a **locking read** of the same row through another index does not refuse;
- an **update of an unindexed column** of the same row does not refuse either.

The reference result stays correct, because the collector's shared lock on the `ItemGuid` entry makes any later
change to that entry, or a delete, wait until the operator transaction ends. But "refuse on any lock of the relevant
row" no longer holds. Only a conflicting change to the indexed reference refuses at once.

**Conclusion for review.**
- The proposed keys remove the realm-wide lock footprint and the unrelated-row refusals at realistic table sizes.
- On a near-empty table the optimizer may still choose a full index scan, which is harmless at that size but should
  be noted.
- Writer exclusion remains required.

The data is in the runner's `report.json`.

# D4 migration: review-only collector keys (CS01 #80 7423123607; #68 7422747988)

**Files:**
- `sql/pb59_collector_reference_keys.sql.in`;
- `sql/pb59_collector_reference_keys_rollback.sql.in`.

They are **not** update files: they sit outside `data/sql`, and the updater and pending importer load only `*.sql`.

**Keys added:**
- `recovery_item(ItemGuid)`;
- `item_loot_storage(containerGUID)`;
- `character_aura(itemGuid)`;
- `character_inventory(bag, guid)`.

All four are non-unique and named `idx_pb59_*`, with `ALGORITHM=INPLACE, LOCK=NONE`.

**Collision check.** I checked stable Core `c748fe78` base and every character update and archive, plus IP `fa8609ba`
and Playerbots character SQL. No existing key covers these columns, and none uses these names. `item_loot_storage`
has no key at all, not even a primary key. Naxx and other modules are outside my access, so CS01 must check those
on the composed tuple.

`run_collector_keys_migration.py` runs on 20,000 synthetic rows per table, with the exact draft. Result: **16 checks,
0 failed.**
- **Apply:** every statement succeeds in place without blocking writes, in about 20 ms per table. The exact keys are
  present, and the data checksums are unchanged.
- **Index growth at 20k rows:**

  | Table | Before (bytes) | After (bytes) |
  |---|---|---|
  | `recovery_item` | 409,600 | 704,512 |
  | `item_loot_storage` | 0 | 344,064 |
  | `character_aura` | 0 | 1,589,248 |
  | `character_inventory` | 720,896 | 1,097,728 |
- **Apply rerun:** 1061 (duplicate key name), with no change.
- **Rollback:** succeeds with the data unchanged. A rollback rerun gives 1091.
- **Reapply:** succeeds after a rollback.
- **Metadata lock: the operational risk.** With one idle open transaction that has read `recovery_item`, the `ALTER`
  waits for the metadata lock and times out (1205). **While it waits, a new reader of `recovery_item` is blocked
  behind it** (1205). The `ALTER` succeeds once that transaction ends. Apply and roll back only with world writers
  stopped and no open sessions on these tables.

**Re-runs at Core #188 (`6a3ca4c5`), with the exact DDL:**
- index matrix: 144 runs. At 20k rows with the keys, nothing is refused by an unrelated-row lock, a run takes at most
  2 `recovery_item` locks and at most 7 ms, and MySQL chooses the `idx_pb59_*` keys. A delete of the relevant row
  still refuses;
- collector suite (legacy, unindexed): 50 checks, 0 failed;
- end-to-end sealed clearance: 119 checks, 0 failed **without** the keys and 119 checks, 0 failed **with** the keys.

# D5 invariants: non-cooperating writer against the collector (CS01 #80 7423123607)

`run_collector_invariants.py` covers 76 observations and 30 checks, on 20k-row tables with and without the exact
keys, at REPEATABLE READ and READ COMMITTED. The operator transaction stays open after the scan (`collector_db_case`
`hold` mode).

The writer is non-cooperating: it takes no store lock, uses a 1 s lock wait, and rolls back each change. It tries 13
changes after the scan:
- references created on a missed key or the owner's own item: `recovery_item` (insert, or an unrelated row updated
  into the key), a bag used by another character, an aura, loot and mail;
- a new owner link;
- an owner link moved to another slot;
- an owner instance payload change;
- an unrelated payload update.

Before the scan, it leaves three changes uncommitted.

**Scenario design.** In the **miss** scenario (requested 7002, plus owner link 7001, no references), the scan proves
absence. That is the verdict that can lead to clearance, so every change that creates a reference or alters a
consumed value is proof-relevant. In the **hit** scenario (7003 has references), the verdict is already "refuse",
and later changes are recorded only.

A first draft mixed hit and miss keys. The `LIMIT 1` reference lookups stopped at the hit, so phantoms on the missed
key looked "allowed" even at REPEATABLE READ. They weren't proof-relevant, because that verdict was already "refuse".

| Isolation | Keys | Proof-relevant changes after the scan | Proof-relevant changes in flight before the scan | Unrelated payload update |
|---|---|---|---|---|
| REPEATABLE READ | none | **all blocked** (12 of 12) | **refused** | blocked, because the whole table is locked |
| REPEATABLE READ | proposed | **all blocked** (12 of 12) | **refused** | **allowed** |
| READ COMMITTED | none or proposed | **every phantom allowed** (new references, new owner link, a row updated into the key). Only changes to rows already read (link slot, instance payload) are blocked. | refused | allowed |

**Requirement.**
- The operator transaction must run at **REPEATABLE READ**, and the session must attest it, or the proof relies
  entirely on enforced writer exclusion.
- At this pin, `PB59CustodyClearance.h`, `PB59WholeInventoryClearance.h` and the collector neither set nor check
  the isolation level, so this is for Codex's native session provider.
- With REPEATABLE READ, the keys keep every invariant D5 requires, and they remove the realm-wide footprint.
