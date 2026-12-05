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
A restart with an unresolved prior-generation root requires separate,
exclusive, audited operator reconciliation. The normal marker writer
cannot resume or clear an older root.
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
setup is enabled. The dormant loader overload couples a read-only callback
with suppression of auto-creation. It opens existing pools and runs the
callback before populate, update or statement preparation. A missing,
false or throwing callback refuses loading. The same loader cannot be reused
to bypass the check. A future `StartDB` caller must select the overload using
reviewed provisioning state. The callback must use an
exclusively leased synchronous connection, refuse any reconnect or replay,
and consume a complete bounded result that does not rely on
`PrepareStatements`, which runs later. Reject a missing, malformed,
incomplete, unavailable or oversized store snapshot. Require a reviewed
startup exclusion from other writers and a consistent snapshot on the
identified primary. Refusal uses the loader's existing failed-stage cleanup.
It precedes `OnModuleDatabasesLoading`, `OnAfterDatabasesLoaded`, World startup
auction and mail writes, and network admission.

`PB59CustodyBoot.h` supplies the dormant decision for that callback. It
requires an accepted, scoped grant isolation audit before opening a
snapshot. It then requires one metadata row with the expected scope,
format and restore epoch, and a completed attested snapshot. Any active owner or item key,
unresolved forward root, or recovery child without an exact cleared
parent prevents admission. The offline fixture uses the complete loader
and this decision with fake connections. Its refusal paths never reach
populate, update or preparation. Native provisioning and snapshot
attestation still precede caller wiring.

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

## Draft CharacterDatabase format and statement contract

The format below is for review. Use five additive InnoDB tables in the same
CharacterDatabase schema. Every key begins with `installation_id BIGINT
UNSIGNED, realm_id INT UNSIGNED` (scope). An attempt key is `generation BIGINT
UNSIGNED, ordinal BIGINT UNSIGNED`; both are nonzero. Store nonzero database
GUID counters as `INT UNSIGNED`. Reconstruct and compare canonical
`ObjectGuid::Create<HighGuid::Player/Item>` values before binding.

- `pb59_custody_store` is keyed by scope with `format_version INT UNSIGNED`,
  `restore_epoch BINARY(16)` and `last_generation BIGINT UNSIGNED`. Provision
  exactly one row for the single-realm installation.
- `pb59_custody_attempt` is keyed by scope and attempt. A `kind TINYINT
  UNSIGNED` distinguishes forward and recovery. Nullable `root_generation`
  and `root_ordinal` reference a forward attempt in scope. A unique scope
  and non-null root pair permits one recovery child per root. Both kinds
  store `owner_guid INT UNSIGNED`, `item_count SMALLINT UNSIGNED`, and
  `owner_incarnation, session_incarnation, operation_ticket, stamp_session,
  stamp_revision BIGINT UNSIGNED`. Recovery additionally stores
  `receipt_slot SMALLINT UNSIGNED` and `receipt_serial, save_sequence BIGINT
  UNSIGNED`. The forward row alone may store `cleared_at TIMESTAMP(6)`,
  `resolved_by VARBINARY(128)`, `resolution_code TINYINT UNSIGNED` and
  `evidence_digest BINARY(32)`. Index scope, kind and clearance state.
- `pb59_custody_member` is keyed by scope, attempt and `position SMALLINT
  UNSIGNED`. Require a unique `item_guid INT UNSIGNED` within each attempt
  and retain ordered membership after clearance.
- `pb59_custody_active_owner` is keyed by scope and `owner_guid INT
  UNSIGNED`. It references a unique forward attempt in scope.
- `pb59_custody_active_item` is keyed by scope and `item_guid INT UNSIGNED`.
  It references a forward attempt in scope and is indexed by that attempt
  for clearance. Both stages share one active key if they touch the same item.

Use restrictive foreign keys from attempts to the store and from membership
and active keys to attempts. Check kind, owner, root, nullable field groups,
receipt slot below 256 and exact contiguous membership at write and read.
Start with at most 256 roots, one recovery child per root and 64 item members
per attempt. Refuse incomplete originals or unbounded staged saves. Keep
the whole owner fenced. Recovery accepts only items already in the exact
forward membership with active keys for that root. Supporting new GUIDs
requires a separate reviewed atomic proof of ownership and restart binding
before they can transfer or persist. The operator needs expected inventory
evidence as well as these custody keys.

1. **Allocate a generation.** After read-only startup admission, lock the
   metadata row `FOR UPDATE`, check scope, format and restore epoch, then
   inspect prior custody with current locking reads on roots and both
   active key tables. Refuse if any unresolved root or orphan remains.
   Compare-and-set the previous generation to its successor. Require one
   affected row and a durable commit. Issue positive nonwrapping ordinals in
   process. If allocation is ambiguous, never use the candidate generation
   or its ordinals. Reopen and validate the store before a new allocation.
2. **Insert a forward or recovery marker.** Lock metadata first to enforce
   scope and current generation. Check forward owner capacity with a
   bounded locking read after that lock so an earlier snapshot cannot hide
   a committed owner. For recovery, lock the exact
   unresolved root and verify its active owner and operation binding.
   Use plain prepared inserts for the attempt, members and active keys.
   Check one affected row per insert. Recovery verifies the exact locked
   forward membership and active key before adding each child member.
   Missing membership, conflicting keys and ambiguous results grant no
   admission. Commit each marker separately from protected writes.
3. **Scan before startup writes.** Use a consistent snapshot on an
   independently authenticated connection. Read metadata, both active key
   tables and unresolved roots with linked children. Bound results with
   an extra row to detect overflow. Refuse incomplete reads, mismatched
   scope or table shape, orphaned keys and missing root locks. Empty key
   tables are insufficient if any unresolved root remains. Close the read
   before returning to the loader. Startup inspection allocates no
   generation and performs no clearance.
4. **Clear through a separate operator.** Under exclusive writer exclusion,
   lock metadata, the exact root, linked records and active keys in the
   same order. Check the reviewed reconciliation evidence. Compare-and-set
   the unresolved root using scope, epoch and attempt, writing the
   operator identity, resolution code and evidence digest. Delete only
   that root's verified active keys and commit together. Retain history.
   An ambiguous response keeps custody until a new consistent scan.

Use a dedicated marker writer session on the same authoritative primary.
Prepare marker statements only on the opt-in adapter after verification.
Never include them in the unconditional
`CharacterDatabaseConnection::DoPrepareStatements` list because legacy
schemas have no marker tables. Give the marker runtime role insert/read
access plus a narrowly scoped generation update. Provisioned startup must
refuse unless the effective grant audit proves that ordinary worldserver,
module, updater and maintenance identities lack custody writes, clearance
and DDL authority. Include schema wildcard grants, inherited roles, proxy
grants and indirect paths through stored objects. Keep the operator's
provisioning and reconciliation authority separate from service identities.
Claude owns the grant evidence collector. This draft does not implement it.

Use an exclusive metadata lock and shared current reads for custody
rows. The MySQL profile needs to support those shared locks with SELECT
alone, available from MySQL 8.0.22. Verify the exact metadata column
grant on the reviewed instance before any native writer is connected.
[MySQL locking reads](https://dev.mysql.com/doc/refman/8.0/en/innodb-locking-reads.html).

Verify the committing session's identity, schema and server, the InnoDB
table engines and exact durability settings. For a reviewed MySQL 8.0
profile require `innodb_flush_log_at_trx_commit=1` and `sync_binlog=1` when
binary logging is enabled. Also require storage that honors flushes and
exclusion of DDL, durability or grants changes, reconnect and unverified
failover. An isolated setting read cannot prove those exclusions. Lost
COMMIT acknowledgement or identity continuity keeps custody. Other
database profiles need separate verification.
[MySQL 8.0 durability guidance](https://dev.mysql.com/doc/refman/8.0/en/innodb-parameters.html#sysvar_innodb_flush_log_at_trx_commit).

Provision manually with reviewed migration input outside the automatic
updater and with writers stopped. Record the expected scope and restore
epoch in a deployment record independent of the database restore unit.
An old backup in the same epoch can look current. Invalidate admission
before any restore or promotion. Reconcile the backup timeline and
authorize a fresh epoch before restart. Absence or corruption of activation
state must refuse on a provisioned installation. If a dedicated custody
schema is selected, bind its identity and the character schema to the same
authoritative endpoint. Back up and restore them as a single consistent
unit. A missing or stale member of the pair, unverifiable lineage or
mismatched externally controlled restore epoch refuses startup.
The store location remains unchanged in this draft.
[Core161 paired restore contract](https://github.com/CosmicCuddle/azerothcore-wotlk/blob/6f1c6bfdecc77b73426738b7ee97b66c09304ddc/tests/pb59/CUSTODY_SCHEMA_BACKUP_RESTORE_CONTRACT.md).

The forward-writer draft contains `pb59_custody_v1.sql.in` under the
pending characters directory. Both the updater and pending importer match
`.sql` files, so this suffix keeps the draft out of automatic application.
The template creates only the five empty tables. It has no metadata seed,
grants or destructive steps. Validate the exact server's DDL support and
constraints before any approved provisioning. The dormant
`PB59CustodyWriter.h` binds generation allocation and forward and linked
recovery insert statements to a serialized session. A recovery task must
prove the exact unresolved forward root, its active owner and the existing
forward membership and active key for each item. Recovery adds no active
item keys. The one-child constraint refuses another
recovery marker. Its session contract must be backed
by a verified native connector before any caller may use it. The fixture
simulates loss immediately after marker commit and partial writes before
that commit. No database is opened.

The writer copies the operation, ordered items and any recovery receipt
before beginning the transaction. Only a successful attested commit
returns a move-only admission receipt. Consuming it requires the exact
scope and epoch, generation and ordinal, current operation and original
item order. The immutable receipt kind must match the consuming operation.
Recovery also validates the expected forward root and observer receipt.
A moved or consumed receipt, an incorrect match or a lost commit
acknowledgement cannot authorize another attempt. The native coordinator
must still re-resolve the owner and bind the reserved store attempt to
the exact holder before allowing mutation or task dispatch. Reserving the
attempt assigns its identity without database I/O. Forward and recovery
reserve distinct move-only capabilities from the same monotone allocator.
The caller can bind the forward key before the marker call, and the store
uses that exact key even if later attempts have already been reserved.
A moved, mismatched or used reservation cannot submit another marker.
Reservation alone supplies identity. Marker admission still requires an
attested commit and live actor revalidation before any mutable call.

The prepared recovery holder can now package that reservation for the
store writer. It binds the current Player and session, the exact observer
receipt and the ordered saved items before retaining custody. The request
owns the accepted item counters and holds the move-only reservation. The
GUIDs must round-trip through Core's canonical Player and Item constructors
before any counter is accepted. The request may outlive the Player object
and holder, but it can only submit the marker. A live holder can consume
the returned receipt once, after revalidating the current actor and the
bound observer ticket. Failed or stale confirmation spends that handoff.
Confirmation leaves the item task undispatched and the markerless route
closed. Dropping the holder cannot release the pre-write fence, even if
marker acknowledgement is lost.

The dormant pending-save owner also supports an injected queue transfer
after exact receipt confirmation. It adopts the holder and its observer
before transferring the task. The completion retains the scoped marker,
forward root and recovery attempt. Queue rejection, cancellation,
unstarted work and uncertain outcomes leave that marker's inventory
custody held even after the queue drains. The raw item execution status
remains recorded. A committed item task remains eligible for diagnostic
readback while custody is held. The durable path has no production caller.

## Binding the forward actor

The private forward holder is dormant. An owner-context caller acquires
the registered writer fence and captures the current Core inventory stamp,
canonical Player GUID, owner incarnation, session incarnation, ordered
originals and their positions. The capture includes all equipment,
backpack and equipped bag contents. Bag identities and sizes are checked
again on return. Bag containers are excluded from the durable membership
to match the producer. Invalid links, noncanonical GUIDs and inventories
over the store's 64-member capacity fail admission. An empty inventory
can still require a marker because a factory grant may follow.

The holder rechecks the capture and marks the lease before releasing an
owned request containing the exact reservation and membership. The store
records the reservation ordinal as the forward command ticket within its
scoped generation. The marker request carries no Player, session, Item or
plan pointers. On the serialized context a receipt can authorize one
callback after the current actor and capture match the original and the
receipt matches the forward kind, scope, generation, ordinal and evidence.
A stale or mismatched reply consumes the callback admission. Losing the
request or acknowledgement after issue retains the in-memory writer fence.

The approved Playerbots producer at
`bc80d1fd0ca2d4707bcf4002168519b163a1ad41` reaches that boundary in
`TrainerAction.cpp:1251`, immediately before `PlayerbotsAutoGearExec::Execute`.
The factory can grant even when stripping is skipped. Native continuation
must re-resolve both players and their sessions, recheck sender progression
and command eligibility, and rebuild source and plan data before running
the guard. The thread-local recursion guard and stack-local source filter
cannot span marker I/O. The native batch executor still owns its own
transaction scope and requires `CanBegin()` at entry. A future native
continuation can use the dormant handoff below under the same service
fence.

## Resuming the forward command

The forward holder keeps the original argument and AutoGear mode as
values. It binds the sender's canonical GUID and Player and session
incarnations before issuing the marker. The store request still carries
only the bot's marker evidence. The sender must be in world with a
session currently bound to that Player, outside login and logout.

The serialized continuation consumes the exact receipt once. It resolves
bot and sender by GUID and checks both against the admitted identities.
The caller rebuilds a plan from the original command, the current sender
and bot, and fresh progression, configuration, master and item source
facts. The builder is read-only with respect to inventory and returns no
plan on refusal. After planning, Core resolves both players again and
checks the bot's original inventory capture before dispatching the whole
executor. The resolver, builder and executor run synchronously in the same
serialized context. The holder keeps no references into a prior plan,
source filter or PlayerbotAI instance across I/O.

One outer gate covers both strip and direct factory grants with zero
strip operations, plus BiS and finishers within the shared executor. The
gate holds the registered writer fence while leaving the per-batch
transaction scope available. A refusal after marker issue keeps custody
held. The injected producer exercises this contract offline. The native
call path remains dormant.

## Transferring the forward lease to recovery

After a forward receipt admits the command, the same actor can stage a
recovery save on the same fence. Recovery can use a newer inventory
revision, within the original Core capture session, after mutations have
changed the inventory. It also requires the original Player and session
incarnations and the current quarantined recovery scope. The existing
recovery-only path still obtains its own fence lease.

The shared staging function builds the undispatched transaction and
reserves the protected observer receipt before moving the lease into the
payload. Failure during staging leaves the forward holder able to retry
with the same exclusive lease. The handoff prevents re-entry during
staging and a second transfer after success.

The inherited lease is already marked submitted. Its recovery payload
requires the exact forward root and store scope, including restore epoch,
and can only enter the pending owner after a durable recovery receipt.
Dropping the payload, losing a marker acknowledgement, declining queue
admission or cancelling the item save keeps custody held. An item commit
still requires persisted-state verification. The store checks that dirty
items submitted for this recovery belong to the active forward root.
`AppendPB59InventorySaveBatch` collects the complete eligible dirty queue,
including `ITEM_NEW` entries. For a handed-off forward root, every queued
GUID must match a canonical original captured by the admitted command.
Core validates the complete queue before preparing its first statement.
An empty forward root supplies an empty allowed set. The legacy recovery
entry keeps its current behavior. The store still validates each active
root member independently at marker insertion.

A relocated original can qualify under its current validated links. The
fixture compares its updated link and instance statements with retained
readback values. A mixed queue, orphaned original, unrelated dirty item or
new-only grant refuses the whole recovery payload and leaves queue entries
untouched. Refused staging retains the marked lease and quarantine. Such
items remain held until their grant disposition can be verified. The
handoff remains dormant.

## Forward work during shutdown

The save service owns the forward holder from marker issue through either
the serialized continuation or retirement. A detached marker task carries
value evidence and an opaque reply shared with its service slot. It
publishes the actual writer outcome after marker I/O returns. Destroying
an unstarted task publishes a terminal refusal. The shared reply remains
separate from the actor and has no pointer back to the service.

Closing the service stops new admissions and consumes only completed
replies. An outstanding task prevents a drained result. A continuation
already taken from its slot counts as an active producer through the
callback. It can stage recovery with the original lease in that context.
Discarding a completed reply, retiring an unstarted request or reporting
an ambiguous outcome all preserve marked custody. The shutdown report's
custody flag remains meaningful after the queues drain. The native
provider and durable retirement remain separate integration work.

## Recovery markers during shutdown

The same service owns the complete prepared recovery transaction before
its linked marker starts I/O. The serialized caller retains the exact
native recovery scope. A completed marker can move the transaction into
the pending-save owner only after current actor, scope and receipt
validation. A dropped request, missing acknowledgement, stale actor or
closed admission leaves the transaction undispatched and the marked
fence held. Shutdown waits for both marker slots and the item queue.
An item completion still requires the existing custody verification.

## Scheduled additional inventory saves

The timed additional save uses the same category builder for the legacy
tick and the dormant service adapter. The adapter keeps its ledger scope
through the synchronous builder, and the shared writer lease through
the exact transaction outcome. A due save blocked by custody leaves its
timer, full mask and dirty inventory intact. An admitted save builds all
selected categories once. A new timer or mask scheduled by a callback
remains pending independently. Errors after building begins preserve
uncertainty in the fence and prevent new forward custody. The native tick
continues to use its current entry until an integrated deployment selects
the tracked adapter.

## Minimum native wiring for recovery

1. Establish the attested store provider and startup decision for the
   exact candidate. Durable owner and item markers and restore scope must
   be available before enabling the command.
2. Register native inventory writers with the same service fence, or
   prove their exclusion for a held owner. Route the additional-save tick
   to the tracked adapter without fallback on refusal. Include full
   autosave, logout/caller-owned transactions and module writers in the
   admission proof. Drain all accepted producers and database work before
   service retirement, and retain unresolved durable custody.
3. Send the whole Playerbots command through the forward boundary.
   Re-resolve the bot, sender and plan there. Retain the exact serialized
   recovery scope through marker receipt, queue handoff and verification.
   Exercise both the strip path and direct factory grants without a strip.
4. Determine new-grant disposition using authenticated creation and
   persistence provenance. Core can hold unverified dirty items in
   quarantine. `ITEM_NEW` alone supplies no proof that a transaction was
   never handed off. Native `StoreNewItem` can return a pre-existing item
   after merging quantities into its stack. Bind a newly installed GUID
   to its actual creation, and treat a merge as a change to the original.
   Persisted or uncertain grants require exact readback before disposition.
5. Prove these steps together on the composed disposable candidate. Cover
   original gear, Altbot refusal, all-new grants, mixed queues, stack
   merges, failed or ambiguous commits, restart and shutdown. Use the
   native build and persistence evidence for the exact composed pins.

## Readback of the complete custody write set

One authenticated read-only snapshot reads link, item-instance and gift
rows for every member of the retained write set, up to 64. The query
planner and the decoded routes share the capacity. Core checks at compile
time that it matches both custody membership and save evidence. The
native equipment recovery engine still supports 19 original moves.

The three item-key queries retain their per-column byte limits and each
asks for one extra row to detect overflow. They share the same connection
and snapshot. Missing, duplicate and wrong-owner rows reach the exact
comparator. Overflow, malformed bytes or connection replacement refuse
the complete readback. The gate consumes its request once. Native store
attestation and durable clearance still require independent proof.

## Dormant operator clearance transaction

`PB59CustodyClearance.h` supplies a one-shot adapter for a separate
operator session. The attempt is bound to the exact installation, realm,
restore epoch and generation through the first metadata lock. The adapter
checks the unresolved root, ordered original membership, linked recovery
history and exact active keys. An independently authenticated operator
adapter must establish writer exclusion and verify the reviewed whole
inventory on that transaction before recording any clearance.

The conditional write records the operator, reason and evidence digest on
the forward attempt. It releases only that root's active owner and item
keys in the same transaction. The history and character inventory remain
available for reconciliation. A wrong or incomplete result aborts the
attempt. Lost commit acknowledgement returns Unconfirmed and requires a
fresh consistent scan. No native process fence is released by this adapter.

The scripted tests exercise dispatch order, every failed step, exact
affected counts and a durable commit with lost acknowledgement. The
normal runtime marker writer has no clearance methods.

### Whole-inventory evidence

`PB59WholeInventoryClearance.h` supplies the proof implementation for the
operator transaction. The caller supplies the normal clearance request.
The transport loads independently authenticated review evidence matching
the exact operator, digest, resolution, store scope, root, ordered item
memberships and linked receipt. A separate sealed source must account for
every candidate grant under the root, including an attested empty set.
Both evidence sources must match the current item allocator incarnation.
An allocator restart or uncertain GUID provenance keeps custody held.

Read the complete owner inventory, including the bank, and all link,
instance and gift rows by key for the owner links, reviewed baseline,
originals and grants. Exact key lookup exposes orphan rows and rows under
another owner. Reject external durable references for those keys, such as
mail and auction attachments. Compare all columns, including nullable
values and gift metadata. Require every original, even if recovery never
rewrote it. An explicitly absent grant must have no rows or references.
A present grant requires an explicitly reviewed recovered outcome and
matching inventory rows. A mixture of present and absent grants retains
the entire protected root even when the report exactly matches the scan.
The candidate seal carries no durable selection proof to distinguish a
valid subset from a partial write or later mutation. Empty and wholly
absent grant sets still qualify when the full proof succeeds. Partial
reads and unidentified dispositions fail before any custody update.
The proof can include more than 64 rows.

The authenticated primary session and its writer exclusion must span
history locks, evidence reads, the full scan, audit and durable commit.
The connection, transaction serial and allocator incarnation are checked
before dispatch, and the transport must enforce that identity in each
operation without reconnecting. Lost acknowledgement remains Unconfirmed.
No release of a live in-memory fence follows from this transaction.

The scripted fixture invokes the production proof with decoded row
values. The authenticated review source, complete sealed grant capture
and verified writer exclusion still require native integration.

### Sealed grant candidates

`Writer::SealGrants` accepts the closed set of preallocated GUIDs for an
existing forward root. The objects must still be detached, with no
inventory, callback or save access. The grant session attests the base
store and additive grant tables on the authoritative primary. Under the
same store lock used for the forward marker and clearance, it validates
the current epoch and generation, exact owner and action identity,
ordered originals and their active keys. Candidates must be unique and
cannot use an active original GUID. The draft allows up to 1,024
candidates per root.

The seal header and all canonical candidate positions commit together.
An acknowledged commit returns a receipt with one claim per exact
candidate. Native materialization must claim the GUID under the same
current owner admission and allocator before exposing the item. Missing
or uncertain acknowledgement, absent schema, and a changed allocator
produce no receipt. A failure after starting the transaction retires that
writer's generation. A committed seal is immutable history.

Review uses `LockSet`, `CountCandidates` and `LockCandidateAt` on the
existing operator transaction. It requires an exact match to the
allocator incarnation, and checks the stored count, positions and
unique ascending GUIDs before comparing inventory. A zero-count seal
and an absent or damaged ledger have distinct outcomes. The ledger
survives audit clearance. The original active-item keys retain their
existing meaning. Native ItemRecovery and other writers must also
honor candidates of unresolved roots under their own serialized
admission before a grant producer is connected.

The additive `pb59_custody_grants_v1.sql.in` draft depends on the original
store and is outside the automatic updater. Before provisioning,
validate the exact constraints, durability and grants on a disposable
database. Preserve existing history for rollback. The writer/reader
fixtures cover affected row faults, candidate overlaps, stale allocator,
lost commit acknowledgement and explicit empty seals. Native startup,
the grants producer and writer admission still require integration.

### Locked MySQL inventory collector

`PB59MySqlWholeInventoryCollector.h` implements the inventory read on a
borrowed, dedicated primary connection. The operator session must
revalidate the exact transaction, verified schema and writer exclusion
in `BorrowLockedPrimary`. It keeps the handle alive until the scan
returns and owns commit and rollback. The collector uses prepared
statements with numeric parameters, `FOR SHARE NOWAIT`, bounded binary
projections and a complete prepared result before decoding.

The owner scan enumerates every inventory or bank link in 64-key pages
and sorts on the underlying numeric column. Exact-key reads cover the
union of those links and the requested original/grant keys. The second
link read must agree with the owner enumeration. The 4,096-key
transaction limit refuses oversized snapshots without truncation.
Missing rows are available to the verifier as evidence, while query
failure, incomplete fetch and stale authority refuse the entire scan.

Mail, auction, guild-bank, foreign bag and ItemRecovery references
prevent clearance. The ItemRecovery check uses `recovery_item.ItemGuid`
from stable Core `c748fe789af005e0911134bfcc89e49ad9955d16` and its
`2026_11_03_00.sql` migration. A legacy schema that lacks this column
refuses even an empty snapshot. For an unlinked key, refund, allowed
trade, loot, bag and aura references also block an absence claim.
Existing auxiliary data for linked items can be legitimate and stays
in place. Verify coverage against the installed modules before native
activation.

The collector fixture uses MySQL client headers with simulated calls.
Disposable MySQL acceptance must exercise the prepared locking reads
and verify contention, stable ordering, complete reference coverage,
and runtime cost on the composed schema. The native exclusive
session, authenticated audit and native capture from the grant producer
remain prerequisites.

### Protected detached grant transaction

`PB59ProtectedGrantWriter.h` is the grant producer's scoped transaction
boundary. It requires a current RandomBot owner, the exact owner and
session incarnations, operation ticket and stamp, and the original
root and allocator. The session holds native writer exclusion and
serialized owner custody while the adapter takes the shared store
lock, locks the root and ordered originals, and reads the exact durable
seal. The clearance proof uses the same seal decoder.

The session attests the detached objects, destinations and item
absence before effects. The adapter matches the complete persisted
seal to the acknowledged receipt, then consumes each selected GUID's
claim before any creation callback. A selected subset may materialize.
Every unselected candidate stays in the ledger for later verification.
The session owns the exact plan and revalidates the same item and
physical transaction during creation notification, attachment and
staged save. A change to the owner, plan, connection or allocator stops
the next step. The root stamp stays tied to admission while the native
session checks expected state changes from its own steps.

After the first attempted callback, any partial result or ambiguous
commit retains the native plan and its custody before the connection
is abandoned. A confirmed commit alone reports success. Native
integration must supply the detached Item ownership and the real
creation, attachment and save operations inside that session.
Disposable acceptance must exercise lock contention, callback
invalidation, rollback and lost acknowledgement. The new adapter remains
dormant.

### Native Item creation for a claimed grant

`Item::ReservePB59Grant` validates the template and signed random
variant and reserves the exact low GUID without constructing an Item.
The older detached factory constructs an Object and can run
`OnConstructObject` during that allocation. Grant preparation uses the
GUID-only path so both the base lifecycle hook and owner-aware creation
handlers occur after the sealed claim.

`Item::MaterializePB59Grant` consumes the protected writer's ephemeral
permit for the exact item, player and session incarnation under the
native reservation. It initializes an actual Item for that GUID and
fixed variant. The object remains privately owned while the native
creation handlers run, with owner and contained fields set to the
approved owner. The dispatcher checks authority, object lifetime and
item state between handlers. If a handler deletes the Item, the owning
slot is cleared before another handler or cleanup can use it.

Successful creation leaves the object detached for the native
attachment stage. The native session still needs to derive the exact
destination, transfer ownership to inventory, and stage the save on
its held CharacterDatabase transaction. Review the composed creation
hooks against the retained owner authority and fixed variant before
connecting the producer. The legacy Item factory and ordinary
dispatch retain their existing entry points.

### Physical grant transaction and native save staging

`MySqlGrantTransaction` takes exclusive ownership of a dedicated MySQL
connection. `Begin` takes `MySqlCustodySessionSettings` for the expected
custody and Characters schemas, account, active role and positive
metadata and InnoDB row-lock timeouts. Both `INSERT` statements qualify
the Characters schema. The adapter checks the identity of the physical
connection, exact session values and strict SQL mode before acquiring
custody locks and again before commit. An invalid or changed setting
closes the lease and discards staged writes. The provider still attests
the endpoint, grants, schema and triggers, durability and writer
exclusion.

`Player::StagePB59AttachedGrantSave` reads the exact live links and new
item fields while the forward ticket and owner reservation are current.
It reuses the normal item serializer for charges and enchantments. The
driver issues a one-shot save permit after attachment, bound to the
locked transaction, owner and candidate GUID. Duplicate item or slot
keys refuse the insert pair. Failure invalidates the connection for
further writes. Close discards uncommitted rows, and an uncertain commit
is never replayed.

The C API fixture exercises the exact adapter with synthetic MySQL
responses. Acceptance needs the native destination and item owner,
the role-bound provider and real InnoDB cases for duplicate keys,
disconnect, rollback and lost acknowledgement on the pinned schema.

### Reviewed restart recovery marker

The restart marker is separate from the in-uptime recovery child. It
belongs to one existing unresolved forward root and does not allocate a
generation or a child ordinal. The previous durable candidate seal
remains the immutable grant receipt.

The proposed additive schema has three InnoDB tables in the custody
schema. All root keys are the installation, realm, generation and
ordinal columns used by the existing seal. The existing schema and
active ownership tables keep their current formats.

| Table | Proposed durable contents |
| --- | --- |
| `pb59_custody_grant_write_set` | One row per root, with a foreign key to the candidate seal. Store the restore epoch, seal allocator, format, selected count, authenticated plan serial and SHA-256 digest of the canonical selected rows. The protected grant writer inserts this row on the same transaction as the two inventory inserts. |
| `pb59_custody_grant_write_member` | Ordered typed link and instance payloads for the selected GUIDs. Key by root and position, with a unique root and item key. Use a bounded, versioned encoding preserving every column, including SQL NULL and exact string bytes. The grant writer inserts all members in the same materialization commit. |
| `pb59_custody_restart_marker` | One insert per root, with a foreign key to the write set. Store the restore epoch, seal allocator, selection digest, approved evidence digest, authenticated operator identity and database timestamp. Require a unique approved evidence digest per installation, realm and epoch. |

The native grant transaction builds the selected journal from the exact
rows admitted by its save permits. The durable source uses
`allocator_incarnation`, `format_version`, `selected_count` and `plan_serial` in the
write-set header, and `position`, `item_guid` and `payload` in each member.
The schema contract uses a nullable `BIGINT UNSIGNED` for `plan_serial`.
Format 2 requires a nonzero value. Existing format 1 rows retain their
original digest and carry no plan authority. Format 2 adds the serial to
the canonical SHA-256 input immediately after the old allocator and
before the selected count. The digest also binds the version, scope and
restore epoch, root, sorted GUIDs and bounded payload bytes. The member payload
contains the fixed-width typed columns and three non-null, length-prefixed
strings written by the protected grant path. It refuses malformed or
oversized payloads. A journal insert failure poisons the same lease that
holds both inventory inserts. Commit requires the complete exact selected
set. Before commit, the writer verifies the stored header, bounded member
count, and every stored position, GUID and binary payload against the
staged journal. It also rereads each staged instance and link against
its payload. A denied read, missing row, extra member or changed value
closes the lease and rolls back the items and journal. An uncertain
acknowledgement never triggers a retry.

The reviewed approval binds the existing root and original owner stamp,
the old seal allocator and exact candidate list, the authenticated plan
serial, the durable selection digest, the complete reviewed inventory
and the authenticated operator.
The loader resolves that approval from a trusted review source and
consumes its one-use authority independently of the marker transaction.
The request supplies only the scope, root and approval digest. A repeat
attempt needs a fresh approval after reconciling the prior outcome.
The live operator lease has its own identity, separate from the old
allocator.

`PB59::Custody::RestartGrantMarker<Transport>::Record` opens a dedicated,
attested operator lease and takes the exclusive store lock. It checks
the exact unresolved root, active owner, originals and seal, and refuses
an existing recovery child or restart marker. It loads the exact
committed selected rows and collects authoritative whole inventory on
the same lease. All selected items must match the committed rows and
unselected candidates must be absent from every checked location.
An intentional selection subset can support a marker only with that
durable proof. Partial results among selected items retain custody.
The existing verified-absent clearance route remains independent.

The operator needs scoped custody reads and reviewed lock privileges,
the collector's exact inventory and reference reads, and INSERT on the
restart-marker table only for this API. Only the dedicated grant writer
may insert into the two selected-set tables. Deny UPDATE and DELETE on
those tables to that writer, and all journal writes to the operator,
Worldserver and updater roles. The writer needs read access to the
compared columns on the same physical transaction. The required
header columns are the four root key columns, `restore_epoch`,
`allocator_incarnation`, `selection_digest`, `format_version`,
`selected_count` and `plan_serial`. The required member columns
are the four root key columns, `position`, `item_guid` and `payload`.
The digest binds the committed bytes;
provenance also depends on the attested writer and role grants. A
privileged database administrator or compromised materialization writer
falls outside this assurance. The lease must enforce the session timeout, no reconnect,
readback completeness and exclusive writer admission through commit.
An uncertain acknowledgement produces an unconfirmed result and never
retries or releases keys. A fresh session may inspect the existing
marker only after independently establishing the transaction outcome.

The native disposable entry point is
`RecordMySqlRestartGrantMarker(connection, settings, source, request)`
in `PB59MySqlRestartGrantMarker.h`. It consumes a dedicated MySQL
connection configured for the exact custody schema and reviewed account.
It checks the client and server connection identity, disabled reconnect,
the expected account and active role, strict SQL mode and both exact
positive lock timeouts using the same session settings as the grant
writer and clearance role. It starts a new repeatable-read
transaction and closes the connection on every outcome. It locks and
decodes the journal itself, verifies the canonical digest, and runs the
Characters inventory and reference queries on the same lease using the
explicitly qualified Characters schema. The review source supplies the
independent attested lease and durable one-use approval. It receives no
MySQL handle or SQL execution interface.

### Verified restart custody clearance

`RestartGrantClearance<Transport>::Clear` requires a fresh,
purpose-bound, one-use clearance approval. It binds the exact prior
marker, the original owner stamp, the complete reviewed inventory and
the authenticated committed plan serial. The lease locks the unresolved
root and original keys, verifies the exact marker and journal, and
rereads inventory and item references before any mutation. Changed
original equipment, missing selected grants, or any unselected grant
reference retain custody. The existing verified-absent route remains
available through its own approval and inventory checks.

After every check passes, the transaction records resolution code 3 and
the clearance approval digest, then removes the exact root's active item
and owner keys. The journal, marker and inventory rows remain intact.
All three custody writes must affect their expected row counts on the
same connection and transaction. A lost commit acknowledgement is
unconfirmed and requires authoritative reconciliation before another
attempt. The original marker approval carries no release authority.

The standalone `ClearMySqlRestartGrant` entry point consumes a dedicated
clearance-role connection. It verifies the expected account, role, schema,
strict mode and exact positive session metadata and InnoDB row lock
timeouts before locking evidence. It rechecks these settings and the
authenticated clearance operator immediately before commit. Every SQL
error closes the attempted clearance, including a statement-only lock
timeout. An unknown commit requires reconciliation from a new connection.

The MySQL clearance adapter locks the exact recorded marker and uses the
same bounded journal and inventory readers as marker recording. Its
write allowlist is the audit update and the two scoped custody-key
deletes, in that order. The production provider must verify its exact
table and column privileges, deny marker and grant-journal writes to
the clearance role, and bind the one-use authenticated approval to
this physical lease. The provider receives no MySQL handle.

Both restart approvals require the nonzero plan from the format 2
journal. Keep format 1 rows for audit and hold unresolved custody for
independent reconciliation. The provisioner, production approval source
and real database acceptance remain integration dependencies. This draft
supplies no automatic migration or live wiring.
Discard the branch to roll back the code. If a reviewed disposable
schema is later provisioned, retain its rows while a protected root is
unresolved and reconcile before removing any participating code.

### Durable admission for ordinary inventory writers

`PB59DurableInventoryWriter.h` is the one-shot transaction boundary for
ordinary inventory mutations on a provisioned store. It requires the
current restore epoch and generation, then takes a shared lock on the
store row. The marker, grant seal and clearance take an exclusive lock
on that row. Other ordinary writers can hold it in shared mode while
their separately locked inventory rows permit concurrent writes.

The dedicated primary session owns the write intent and derives the
complete owner and item footprint while locked. This includes before
and after owners, offline ItemRecovery owners, contained items, displaced
slots and other implicit writes. Unreadable ownership or incomplete
scope refuses admission. Owner-only operations require positive
evidence that there is no instance GUID to check. The adapter checks
active owners and originals and falls back to unresolved root history.
It checks grant candidates against unresolved roots by exact GUID.
Cleared history remains available without holding later ordinary
writes. Any query or identity failure refuses before staging.

The same transaction stages the exact mutation and acknowledges its
durable commit. A staged or ambiguous outcome cannot authorize replay.
The native caller must continue to hold the existing process
quarantine, owner lifetime and writer exclusion and publish effects
only after a confirmed commit. ItemRecovery still needs a native caller
that derives the footprint and owns all cleanup and mail statements.
The adapter remains outside the legacy, unprovisioned path.

The scripted fixture checks the shared/exclusive lock contract, exact
keys, held or archived history, partial reads, stale transactions and
lost acknowledgement. Disposable MySQL still needs to verify real
locking and contention, especially the original and candidate joins,
before the dormant adapter is connected to a native entry point.

## Writers at the proposed integration tuple

At PB86 `76243e964ce0ddb01a850169667b33b195786490`, acquire forward custody
before `TrainerAction.cpp:1251` enters the shared command executor. The
strip branch at `AutoGearCappedExecution.h:217` can reach Core's mutating
callbacks. Without a strip, line 238 can reach the factory's direct grant
at `PlayerbotFactory.cpp:2684`. BiS grant, finishers and created-item
revocation are separate native writes in `TrainerAction.cpp:864,887,896`.
Readiness, inventory capture and progression hooks before the boundary
must remain read-only for inventory. Other factory and owned-item
autoequip paths need ordinary writer participation for held owners/items.

Individual Progression `c1725f84abd382d0d314eccfa6bbed0b4aa89b23` grants an
item through `Player::AddItem` in `IndividualProgressionPlayer.cpp:110`.
Character Services `f43bc2c98aa7a291b673158fd578be304607b5e1` can invoke
`ForceUpdateProgressionState` and `checkIPPhasing` from
`CharacterServices.cpp:246`. Verify their callbacks before allowing
service actions on a held owner. At Naxxramas
`80e9de1c39a6dc995188a80c31a5e785d0f2a6f9`, bot raid restocking calls
`AddItem` in `BotRaidConsumables.cpp:604,684`. It needs native writer
participation. The mail delay hook at `AltMailDelay.cpp:32` runs inside
mail submission. Keep mail admission at the enclosing send transaction
and cover its independent offline paths. Startup hooks, offline mail and
auctions, GM/maintenance jobs, SQL and other processes require verified
fencing or exclusion. Keep native admission closed until the exact
writer allowlist and service/database boundaries are established for
the approved tuple. Boot refusal protects the worldserver. External
writers need their own exclusion.

## Proposed source changes after review

| File or interface | Proposed change |
| --- | --- |
| `data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in` | Review the additive InnoDB template. Provision explicitly with all writers stopped, outside the automatic importer. Treat partially applied DDL as unavailable. |
| `src/server/database/Database/Implementation/CharacterDatabase.{h,cpp}` | Add typed prepared operations for marker insertion and membership on the writer connection. Keep optional store statements from breaking legacy startup. Use the existing typed transaction outcome and verify the marker-store durability preconditions separately. Keep reconciliation out of the ordinary runtime writer API. |
| `src/server/database/Database/DatabaseLoader.{h,cpp}` and `src/server/apps/worldserver/Main.cpp` | Use the dormant loader overload for provisioned worldservers, with realm validation before the scan. Connect the boot decision to the authorized native attested reader. Existing authserver and never-provisioned worldserver callers retain the default path. |
| `src/server/game/Entities/Player/PlayerStorage.cpp` | Adopt the dormant transition in the recovery orchestrator. Add one-shot dispatch following exact durable acknowledgement and separate marker settlement from task settlement. Replace the markerless submission route before any native use. |
| `src/server/game/Entities/Player/PlayerPB59Inventory.cpp`, `Player.h` and the exact Playerbots integration head | Require independently bound forward custody before the first producer mutation. Cover subsequent retirement and original disposal with the reviewed RNDBOT-only proof. Prove other producers remain blocked while custody is unresolved. |

The first approved source patch can stage the additive migration and
opt-in provider behind local fakes, exercising exact affected-row counts,
ambiguous commits, linked custody keys and legacy preparation. The next
patch can bind the reviewed reader to the dormant loader and connect the
exact producer admissions after writer exclusion is established. Verify
the exact disposable tuple and permissions before a separate native
restart trial. Keep the store and AutoGear dormant until that proof.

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
