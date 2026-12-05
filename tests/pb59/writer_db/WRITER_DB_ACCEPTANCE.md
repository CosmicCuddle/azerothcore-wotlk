# PB59 grant sealing (#184) and ordinary writer admission (#185) on a real MySQL (test-only)

`run_writer_db_acceptance.py` compiles `writer_db_case.cpp` with the exact `PB59CustodyWriter.h` (`SealGrants`),
`PB59CustodyClearance.h` and `PB59DurableInventoryWriter.h`. It runs on a disposable, socket-only MySQL
`8.0.46-0ubuntu0.24.04.5`.

Each case gets a new database with:
- the exact custody template;
- the exact grant ledger template (`pb59_custody_grants_v1.sql.in`), except in the missing-ledger cases;
- the base `character_inventory` and `item_instance` tables.

**Harness-only parts:**
- the fixed allocator incarnation;
- the footprint the ordinary session declares (not derived from native state);
- the staged mutation, which is `REPLACE INTO character_inventory`, Core's `CHAR_REP_INVENTORY_ITEM` text;
- in one case, 2,000 synthetic cleared roots.

Contention is produced by running one side inside a statement hook of the other, each side on its own connection.

## Results: 19 cases, 112 checks, 0 failed

| Case | Real-server result |
|---|---|
| `seal_persists_and_claims_once` | The ledger is exact and sorted (777, 778). Each candidate can be claimed once; an unknown GUID or another allocator is refused. |
| `seal_refuses_candidate_in_own_originals` | Refused before any I/O, with no ledger rows. |
| `seal_refuses_active_original_of_another_root` | Unconfirmed, with no ledger rows. |
| `seal_twice_for_same_root` | The second seal is Unconfirmed (one seal per root), and the ledger is unchanged. |
| `seal_duplicate_guid_across_roots` | Root (1,2) sealing a GUID that root (1,1) already sealed is Unconfirmed, through the generation-wide GUID key. |
| `seal_allocator_changed_at_commit` | Unconfirmed with no receipt, yet the ledger is durable and the Writer is closed. |
| `seal_lost_acknowledgement` | Unconfirmed with no receipt, yet the ledger is durable. |
| `ordinary_writes_unheld_owner` | Committed, with the row written. |
| `ordinary_owner_held` / `ordinary_original_held` / `ordinary_candidate_held` | `OwnerHeld` / `OriginalHeld` / `CandidateHeld`, with no row written. |
| `ordinary_after_clearance_uses_retained_history` | After #179 clears the root, the ledger is retained. Writes for the owner, the original and the candidate all commit. |
| `ordinary_missing_ledger` | Refused, with no row written. |
| `ordinary_lost_acknowledgement` | Unconfirmed, yet the row is durable. |
| `ordinary_write_scans_retained_history` | With 2,000 retained cleared roots, one ordinary write takes only 3 `pb59_custody_attempt` record locks. The unresolved predicates use `ix_pb59_unresolved_root`, so history is not scanned. |
| `exclusive_first_marker_refuses_ordinary` | While the marker Writer holds the store row, the ordinary write is Refused (`NOWAIT`). The marker then commits, and no ordinary row is written. |
| `exclusive_first_seal_refuses_ordinary` | The same, during `SealGrants`. |
| `exclusive_first_clearance_refuses_ordinary` | The same, during `OperatorClearance`. |
| `ordinary_first_blocks_marker` | While the ordinary write holds `FOR SHARE` on the store row, the marker's `FOR UPDATE` waits and times out (1205, here with a 1 s timeout). The ordinary write then commits. |

## Mutation controls

These were applied to a temporary copy of `PB59DurableInventoryWriter.h` and restored afterwards. All are caught.

| Mutant | Caught by |
|---|---|
| Store read without `FOR SHARE NOWAIT` | `ordinary_first_blocks_marker` |
| `CandidateHeld` / `OriginalHeld` ignoring `cleared_at` | `ordinary_after_clearance_uses_retained_history` |
| Owner check always passing | `ordinary_owner_held` |

With the store-lock mutant, the exclusive-first cases were **still** refused. The owner and item checks read the
marker's uncommitted unresolved attempt row through `ix_pb59_unresolved_root` and hit `NOWAIT`. The store lock and
those checks are therefore two independent barriers. The ordinary-first case is the one that isolates the store
lock.

## Not shown

- The native footprint derivation.
- Native callers.
- Account and role cases.
- Writer exclusion beyond the store-row lock.

# End-to-end clearance with the real sealed ledger

This uses `tests/pb59/collector_db/run_clearance_e2e_acceptance.py`, carried over from #183 and ported to #184's
ledger.

#184 removed `ReadSealedGrantSet` from the transport. `WholeInventoryClearance` now reads
`pb59_custody_grant_set` and `pb59_custody_grant_candidate` itself, on the locked clearance transaction. The ported
test therefore seals every root with the exact `Writer::SealGrants` before clearing it, and no fixture grant set is
used.

**Result: 15 cases, 119 checks, 0 failed.** That is the 13 earlier cases plus two new ones:
- `unsealed_root`: clearance is refused before any collector I/O, even with an empty review.
- `seal_from_another_allocator`: the seal is durable, but the clearance transaction's allocator differs, so it is
  refused before any collector I/O.

The cleared paths (unchanged, recovered with grant, grant absent) now use a real empty or real one-item seal.

**Mutation control:** dropping the `allocator_incarnation` predicate from `GrantStatement::LockSet` makes
`seal_from_another_allocator` clear. It is caught.
