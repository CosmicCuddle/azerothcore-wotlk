# PB59 native writer boundaries and restart custody

This Core144 child targets `0a283b8c9923623c28f3e3d185107f3326ffdb74`.
The protected holder prepares only a value description of its bound
attempt. The new restart contract has no runtime caller or storage.

## Before mutation and through completion

| Producer | Admission and completion boundary | Integration dependency |
| --- | --- | --- |
| Login fixups | In CharacterHandler.cpp, reserve before the login query holder is dispatched at line 808 and retain admission through the callback and `LoadFromDB` at 838. `_LoadInventory` begins its own transaction at PlayerStorage.cpp:6997, deletes invalid links at 7073/7086, sends repair mail at 7105 and commits at 7107. | Fence the exact requested GUID and session before the snapshot, reject stale callbacks and keep the lease until the typed repair result. The old void commit and item-load fixups need accounting. Reattach at CharacterHandler.cpp:798 needs its own same-actor check. |
| Logout | WorldSession.cpp:703–723 records intent, handles transfers and detaches before hooks. Buyback clearing and the final save happen at 821–835. | Hold the serialized actor and GUID before transfer/hook or inventory side effects. The normal final save and detach/destruction must remain ordered, including destructor and shutdown entry. The final save helper is too late. A deferred retirement path and an exact typed outer completion still need native evidence. |
| Same-realm trade | TradeHandler.cpp:494 begins item transfer. Both players are appended to one transaction at 663–669. | Use the existing dormant paired writer candidate before either inventory can change. Keep its sole task until terminal. Spell/script callbacks and refusal after session retirement need native verification. |
| Offline mail expiry and return | MailMgr.cpp:82–199 reads the mail and item rows before mutating or deleting them. The return branch changes receiver and item owner at 173–184 and commits at 185. A deletion branch commits at 199. Mail.cpp:134–181 can also delete or transfer instances inside a caller transaction. | Acquire affected sender/receiver owners and full item keys before any mutation. Revalidate current mail and item ownership within the actual writer authority. One outer result settles all affected custody. Cached selection alone is insufficient, and offline owners have no Player guard. |
| Auction owner changes and deletes | AuctionHouseMgr.cpp:115–145 writes the winner as item owner. Startup repair at 394–411 deletes instances. Expiry at 527–560 combines mail, auction deletion and commit. | Revalidate auction generation and exact item plus old/new owners before work. The batched paths need complete admitted membership and one exact result for the actual batch. A bidder or seller GUID alone is insufficient. |
| Direct, admin and module writers | Item.cpp:409 and 438–479 handle gift/instance save. Item.cpp:590–610 deletes by item key. cs_misc.cpp:1839–1876 handles offline item deletion and cs_character.cpp:707/760 calls character deletion. | Require verified exclusions or registration at the enclosing producer. The current checkout has no installed module sources to certify. Scripts, external connections and admin jobs need independent coverage. A process-local fence holds only its registered writers. |

The code leaves all existing paths in place while AutoGear is disabled.
Live adaptation needs to preserve all owned-item autoequip behavior,
Altbot eligibility and RNDBOT original custody. A late call inside
`SaveInventoryAndGoldToDB` cannot protect the already moved items or
prove the result of its caller's transaction.

## Proposed durable ordering

1. Keep the existing native recovery hold. Reserve and bind its exact
   observer receipt while the owner, capture stamp and staged task are
   current. `DescribePrewriteHold` copies values at this boundary.
2. A future authenticated writer stores one unresolved marker durably
   before any protected write can be submitted. Its scope comes from
   independently verified installation/realm metadata. An externally
   allocated process generation and non-wrapping ordinal identify the
   attempt across restarts. Persist the original operation, stamp,
   receipt generation and captured item GUID membership with that key.
3. Insert conditionally without replacing an earlier record. Only a
   freshly inserted, independently proven durable acknowledgement can
   be reviewed for the current live task. A retry of the same bytes
   reports an existing hold. A collision or ambiguous acknowledgement
   holds the attempt. No query or fsync may run under a fence, service,
   holder or observer lock.
4. Revalidate the original serialized owner and exact task after marker
   acknowledgement. A stale or retired owner leaves the marker unresolved.
   Transport, schema, grants, writer exclusion and startup custody remain
   separate prerequisites. The native consumer must use a one-shot
   acknowledgement from the reviewed adapter.
5. A boot scan must establish the exact store scope, supported version,
   complete row set and capacity before admitting recovery or protected
   login/fixup/mutation. Keep the affected owners and items fenced while
   resolving older attempts. An empty scan is evidence for review.
   Unavailable, partial, malformed, mismatched or unsupported evidence
   keeps startup admission closed for this capability.

There is no clearance operation in this contract. Any future clearance
must be conditional on the exact unresolved attempt, reviewed custody
and durable reconciliation evidence. A typed execution result or matching
readback alone does not grant clearance. The marker records custody keys.
Future exact reconciliation may also need authenticated retained payload
values and competing-writer evidence from the original attempt.

| Crash window | Required disposition |
| --- | --- |
| Before durable marker insertion | The protocol has admitted no protected write. Verify a complete startup scan before relying on absence. |
| Marker may exist, acknowledgement lost | Existing marker stays unresolved. A repeated attempt cannot start a write. |
| After marker, before submission or commit | Keep unresolved custody even if the task never ran. |
| Ambiguous commit or interrupted outcome delivery | Keep unresolved custody and reconcile. |
| Commit acknowledged, clearance pending or ambiguous | Keep unresolved custody until exact disposition and durable clearance are independently established. |

## Compatibility and rollback

Keep runtime dormant until an owner-reviewed migration and storage
adapter can establish trustworthy durability, complete startup reads,
and monotone attempt identity. A missing store never substitutes for an
empty scan. Upgrade tests must cover an existing disabled installation,
unknown versions, unreadable data, an interrupted migration, and re-opening
with unresolved rows. Rollback after activation requires a compatible
reader and custody gate or a reviewed proof that every durable hold has
been reconciled. Retain records during rollback. This child changes no
schema, files, database, configuration, startup path or release gate.
