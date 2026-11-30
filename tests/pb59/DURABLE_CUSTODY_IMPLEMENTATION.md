# AutoGear durable custody implementation proposal

This proposal follows the Core #148 restart contract at
`80a3b56041d1e0fc49c5580620166b71a6597ec3`. The accompanying code changes only
the dormant recovery holder. The provider, startup gate and native caller
changes below require the reviewed owner scope.

## Store and commit boundary

Use an additive InnoDB store in the existing CharacterDatabase on the reviewed
writer primary. Keep the marker and its inventory in the same backup and
restore unit. A separate journal would need its own process exclusion, file
and directory sync, retention and atomic restore coordination with the
database across both crash and host replacement. There is no existing
journal service that gives the required cross-store guarantee.

Provision explicit store metadata for the installation, realm, format and
attempt allocator. Use a non-reusable store generation and ordinal, a unique
attempt key, and an active-owner key scoped to the installation and realm.
Insert the header, ordered item membership and any required exclusive item
keys atomically in the same marker transaction. Persist the marker kind,
exact operation and stamp, with the bound save receipt only for a recovery
save. Use a new supported kind for a forward operation and validate its
independent identity. Link the recovery record to its active forward attempt
under the same exclusive owner key. Transfer or reuse in-process custody
without releasing and reacquiring the owner fence. A recovery marker cannot
displace the forward marker or open a second operation for that owner.
Update the startup format to recognize the linked records while refusing
competing roots. Store only the evidence needed for fencing and reconciliation.
Resolve all blocking attempts before retiring an allocator generation.
Reject exhaustion, version mismatch and allocation collisions. A repeated
key never grants a second admission.

Commit the marker in a separate transaction before any protected mutation or
item task submission. A typed `Committed` result is an application-level
acknowledgement. The store must establish the reviewed server, schema, InnoDB
table engines and flush guarantees for its writer sessions, including binary
log and failover settings when applicable. A health check on an unrelated
connection cannot attest the committing session. Do not automatically retry
after an uncertain COMMIT. Readback of an already existing attempt can
identify a hold for reconciliation, but cannot admit the write.

Only a proven fresh durable insertion may yield the exact one-shot admission
for the waiting operation. Perform database I/O outside actor, service, fence
and observer locks. Resume on the serialized owner context and revalidate the
current owner, session, incarnation, stamp, task receipt and membership
before any submission. A changed owner or task leaves the marker unresolved.

## Two native admission points

1. **Forward inventory operation.** At Playerbots source snapshot
   `76243e964ce0ddb01a850169667b33b195786490`, `RunPB59AutoGearWorldPlan`
   calls `PlayerbotsAutoGearExec::Execute` from `TrainerAction.cpp:1251`.
   `RunCoreBatch` reaches `Player::ExecutePB59InventoryBatchPlan` at line 958.
   It protects individual strip and restore plans. The outer command can
   skip strip and still run the factory at `AutoGearCappedExecution.h:238`.
   The factory and the BiS overlay call `EquipNewItem` directly. Finishers
   and created-item revocation also sit outside the Core move executor.
   The initial durable admission therefore belongs before the producer's
   first mutable call, with initial owner-wide custody and exact original
   membership. The executor must check the same authority before native
   policy or effect callbacks. On acknowledged insertion, re-enter the
   serialized actor context, revalidate the plan and consume admission once.
   Preserve custody through apply, restoration and callbacks. Keep newly
   generated items behind the same owner fence and bind their GUIDs before
   any operation can transfer or lose that association. If a producer
   cannot account for them through restart, refuse its admission. Recheck
   these sites at the final exact Playerbots integration head.
2. **Recovered inventory save.** `PlayerStorage.cpp` stages the exact item
   transaction and binds its outcome. The dormant `BeginPrewriteHold` keeps the
   GUID fenced before returning the marker description. If no durable
   acknowledgement comes back, cancelling the undispatched item task consumes
   its observer record and leaves custody in place. A production entry point
   must require this transition and exact durable authority before handing the
   task to CharacterDatabase. The existing markerless fixture route stays
   dormant. This recovery receipt is created after the original inventory
   operation and cannot authorize that earlier operation.

The gate must cover all writers that act on held owners or item GUIDs.
The [Core #148 producer map](CORE144_RESTART_CUSTODY.md) identifies enclosing
boundaries for player saves, trade pairs, mail, auction, deletes, login
fixups and offline writers. Module and external jobs require their own entry
points or reviewed exclusion. A restart can restore custody only as far as
those producers honor it. Until they do, boot refusal on a nonempty or
untrustworthy scan is the smallest safe policy.

## Startup and failure ordering

`DatabaseLoader::Load` currently opens, populates, updates and prepares all
pools before returning to `StartDB`. An after-`Load` hook would precede module
hooks but follow updater SQL. Also, `AddDatabase` can invoke
`DBUpdater::Create` during pool open when the database is missing and auto
setup is enabled. For a provisioned installation, select an open policy in
`StartDB` that forbids auto-creation, then put a read-only check directly
after pool open and before populate or update. The callback must use an
exclusively leased synchronous connection, refuse any reconnect or replay,
and consume a complete bounded result that does not rely on
`PrepareStatements`, which runs later. Reject a missing, malformed,
incomplete, unavailable or oversized store snapshot. Require a reviewed
startup exclusion from other writers and a consistent snapshot on the
identified primary. Refusal uses the loader's existing failed-stage cleanup.
It precedes `OnModuleDatabasesLoading`, `OnAfterDatabasesLoaded`, World startup
auction and mail writes, and network admission.

Keep the requirement to inspect the store independent of the AutoGear
feature flag once provisioned. The reviewed deployment state must distinguish
a legacy installation that has never enabled custody from a missing or
restored store on an activated installation. The latter refuses to start.
An empty table on its own does not prove backup freshness. Controlled restore
requires fencing other writers and reconciling the backup timeline against
newer marker and inventory evidence before startup.

| Boundary | Behavior |
| --- | --- |
| Crash before the insert can commit | The protected route admits no write. Restart still requires a complete, correctly scoped scan. |
| Marker write fails or acknowledgement is lost | No protected mutation proceeds. Retain process custody and let a complete boot scan or authorized reconciliation resolve the marker. |
| Marker is durable, task is cancelled or owner has changed | Hold remains unresolved. Task cancellation describes only the item task. |
| Crash during native mutation, item transaction or outcome delivery | Boot refuses with the marker unresolved. |
| Item commit is acknowledged or exact inventory readback completes | Hold remains until its authorized reconciliation and clearance commit. An uncertain clear requires a fresh consistent scan. |

Limit clearance to a separately authorized reconciliation operation. Preserve
expected evidence where necessary, including enough information about slot,
owner and instance state to distinguish outcomes. The reconciler must validate
the authoritative snapshot and writer exclusion, then compare the exact store
scope, attempt and unresolved record in a conditional transaction. Record the
reason and the authorized operator in the same transaction. The normal writer
and reader have no clearance API. A task-level no-write result never clears
the marker by itself.

## Proposed source changes after review

| File or interface | Proposed change |
| --- | --- |
| `data/sql/updates/pending_db_characters/` | Review the additive InnoDB metadata, attempt, membership and clearance audit schema as a versioned migration. Provision explicitly with all writers stopped. Treat partially applied DDL as unavailable. No migration is included in this patch. |
| `src/server/database/Database/Implementation/CharacterDatabase.{h,cpp}` | Add typed prepared operations for marker insertion and membership on the writer connection. Keep optional store statements from breaking legacy startup. Use the existing typed transaction outcome and verify the marker-store durability preconditions separately. Keep reconciliation out of the ordinary runtime writer API. |
| `src/server/database/Database/DatabaseLoader.{h,cpp}` and `src/server/apps/worldserver/Main.cpp` | Add an optional caller-supplied pre-update predicate after pool open and a strict open policy that suppresses updater auto-creation. Configure both in the worldserver for the reviewed installation, with realm validation before the scan and the existing cleanup on refusal. Other loader callers retain the default path. |
| `src/server/game/Entities/Player/PlayerStorage.cpp` | Adopt the dormant transition in the recovery orchestrator. Add one-shot dispatch following exact durable acknowledgement and separate marker settlement from task settlement. Replace the markerless submission route before any native use. |
| `src/server/game/Entities/Player/PlayerPB59Inventory.cpp`, `Player.h` and the exact Playerbots integration head | Require independently bound forward custody before the first producer mutation. Cover subsequent retirement and original disposal with the reviewed RNDBOT-only proof. Prove other producers remain blocked while custody is unresolved. |

Back up the existing characters schema and prove restore before provisioning.
Keep the migration additive and the gate active while any records remain
unresolved. A rollback that would start an old writer without the gate
requires first reconciling every attempt and verifying a complete empty scan
under exclusive custody. Preserve the store and audit trail for rollback.

## Restricted operation and native proof

Removing disposal would still leave item grants, inventory moves, effect
callbacks and saves in the protected workflow. Holding originals indefinitely
would also change the reviewed RNDBOT behavior. The feasible restricted path
today is plan or diagnostics only, with no inventory operation. Normal
owned-item autoequip continues on its existing path and Altbots remain
ineligible for AutoGear.

The minimum native proof requires the exact Core and Playerbots heads, a
disposable CharacterDatabase configured with the reviewed durability
properties, one test owner and original items, and fault hooks around both
producer boundaries. Kill the process before marker commit, after commit
before acknowledgement, after acknowledgement before mutation, during the
inventory transaction and after item commit. Restart against the same
disposable store. Observe the persisted marker, boot refusal before any
writer, untouched or exactly reconciled item rows, and retained custody on
ambiguous outcomes. Include refused duplicate admissions, stale actor
replacement, competing offline and online writers, lost database connection,
a missing database with auto setup configured, partial migrations, stale
backup restore and audited conditional clearance.
Prove a healthy empty store and a never-provisioned disabled installation
follow their expected boot paths. The local fixture exercises only the
in-memory holder transition. It never opens a database.
