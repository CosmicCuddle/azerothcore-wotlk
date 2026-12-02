# PB59 inventory transactions: database-backed acceptance (test-only)

This exercises one AutoGear-shaped character save on a real MySQL 8.0.46 server, using the exact Core statement texts.
The save does two things:
- the bot's over-cap original moves from its equipment slot to the backpack;
- a new grant is equipped in its place.

It is a developer fixture, with the same isolation, approval and teardown rules as
`tests/pb59/custody_db/CUSTODY_DB_ACCEPTANCE.md`, whose `Server` class it reuses. Every report sets
`release_acceptance: false`.

## Exact parts and harness-only parts

**Exact (production) parts:**
- the base schemas `character_inventory`, `item_instance` and `character_gifts`;
- the five `CharacterDatabase.cpp` statement texts, parsed from the source;
- the statement order and choice that `Player::_SaveInventory` and `Item::AppendItemInstanceSave` use. The runner
  refuses if its source anchors are missing;
- the `PB59ReadbackQueryPlan` SQL, printed by `print_readback_plan.cpp`;
- the `ObjectMgr::SetHighestGuids` item-GUID query and inventory cleanup.

**Harness-only parts:**
- the synthetic rows and parameter values;
- the server-side prepared statements, run through SQL `PREPARE`/`EXECUTE` rather than the C API binary protocol;
- the `mysql` client as the connection, run with `--skip-reconnect`;
- the scenario order.

## Cases and results

All 10 cases pass (36 checks).

| Case | Shows | Kind |
|---|---|---|
| `complete_grant_first`, `complete_original_first` | Both queue orders give the identical, exact end state, and the Core readback of {501, 777} matches. | success |
| `original_filtered` | Only the new grant's writes are submitted. `REPLACE INTO character_inventory` deletes the original's row through the `(guid, bag, slot)` unique key. The original's `item_instance` is left orphaned, so the item is lost to the player. **A readback of only the submitted member looks correct.** Only a readback that includes the displaced original shows the loss. | hazard (negative control) |
| `grant_filtered` | Only the original's move is submitted. The original is kept, the slot is empty and the grant never persists. | fail-closed for the grant |
| `connection_killed` | The connection is killed after the first `REPLACE`, which has already deleted the original's row inside the transaction. The rollback restores the initial state exactly. | rollback |
| `crash_before_commit` | mysqld is SIGKILLed before COMMIT. After restart, the state is the initial one. | rollback |
| `crash_after_commit` | mysqld is SIGKILLed after COMMIT. After restart, the state is the committed one. | durable |
| `guid_reuse` | The grant 777 existed only in memory at the crash. Restart computes the next item GUID as `MAX(guid)+1 = 777`, and a different item for another character takes it. **GUID presence alone can't tell a durable grant from a never-persisted one.** | hazard |
| `stack_merge_grant` | A stackable grant merges into an original stack (503, ×5) inside a bag. The only save is `UPDATE item_instance` on 503 (count 8). No item row is created, `MAX(guid)` is unchanged, and the bag link is unchanged. **The original's count is the only database evidence of the grant.** | original write |
| `commit_order_inverted` | Two saves are submitted in order and committed in the opposite order (possible when `CharacterDatabase.WorkerThreads > 1`). The older save's `REPLACE` deletes the hearthstone's row and leaves the original at a stale slot. | hazard (configuration-dependent) |

## Acceptance criteria this evidence supports

1. **A complete write set.** A recovery or forward save must include every item whose saved position it overwrites.
   Filtering one member while submitting the others can delete a non-member's inventory row. Core #172 refuses mixed
   and new-only queues instead of filtering; this case shows why that refusal is required.
2. **Readback must cover displaced occupants.** The readback key set must include every displaced original (or the
   target `(guid, bag, slot)` cells). Otherwise a collateral deletion reads back as success.
3. **New grants need a trusted creation binding.** Proving "never persisted" or "durable" needs a binding that
   survives restart (for example, a durable reservation of the grant's GUID). Neither `ITEM_NEW` nor GUID presence is
   enough, because the startup allocator reissues unsaved GUIDs.
4. **A merged grant is an original write.** A grant that merges into an existing stack writes only that original's
   row (Codex #80 7349692241). Disposition must classify it as an original change, and its outcome can only be read
   as the exact count of that original's row within the same uptime.
5. **Commits must stay in order.** Character saves must commit in submission order. The default
   `CharacterDatabase.WorkerThreads = 1` gives that. Any other setting needs its own ordering proof before AutoGear
   is enabled.

## Not shown

- The native save path itself (`SaveInventoryAndGoldToDB`, `UpdateAdditionalSaves`, or the recovery saver's
  captured membership).
- The binding between the custody marker and this save.
- Mail, bags or gifts.
- fsync and power-loss durability.
