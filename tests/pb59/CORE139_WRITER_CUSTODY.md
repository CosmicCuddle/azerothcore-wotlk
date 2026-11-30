# PB59 writer custody and lifetime

The baseline is Core #139 at `d5b1a51228986ef8d049b905895e7f4a077dbccd`.
The child uses the same process-local character fence and prepared task
tracker for ordinary, paired and protected saves. The paired entry
point and process owner remain dormant.

## Writer boundaries

| Source path | Boundary | Coverage |
| --- | --- | --- |
| PlayerStorage.cpp `TryPB59TrackedStandaloneSave` and `PB59InventorySaveService` | Reserve before the standalone builder consumes dirty state. Settle after its one typed result. | Dormant participant. Legacy `SaveToDB` is still independent. |
| TradeHandler.cpp lines 494–508 and 663–669 | Remove both parties' items before either save helper. The single-realm handler commits one outer transaction for both. | Candidate for paired admission before line 494. Object moves, final spell callbacks and terminal completion still need native caller review. |
| MailHandler.cpp lines 337–384 and 651–662 | Send/take combines item saves, attachment changes and one outer commit. | Legacy producer outside the fence. Receiving and returning mail can target an offline owner. |
| Mail.cpp lines 142–180 and MailMgr.cpp lines 151–185 | Direct instance deletion or owner changes in mail expiry and return. | Offline and background writers outside the fence. |
| AuctionHouseHandler.cpp lines 325–328, 399–402, 589–590 and 662–664 | Auction item saves, inventory saves and the outer commits. | Legacy producers outside the fence. AuctionHouseMgr.cpp line 134 also changes item ownership. |
| Item.cpp lines 409, 438–479 and 590–610 | Wrapped gift update, ordinary instance save and helper deletion by item key. | The protected payload captures its own gift binding. Ordinary and direct helper callers remain outside the fence. |
| Guild.cpp lines 789–803, ItemHandler.cpp line 1205, SpellHandler.cpp line 320, Player.cpp line 16357 and TC9GrpcHandler.cpp lines 140 and 199 | Caller-owned inventory saves and separate commits. | Scope belongs to each outer producer. The appended helper is too late to claim custody. |
| CharacterHandler.cpp line 838 and PlayerStorage.cpp lines 6598 and 6977 | Separate Player load and inventory fixups. | A same-process replacement can see the same dormant owner and GUID hold. Existing login remains independent. |
| WorldSession.cpp line 835 and worldserver Main.cpp lines 328, 374 and 505 | Native logout save, socket/session and map teardown, then database pool closure. | Existing logout remains independent. Future wiring needs producer retirement and graceful pool drain. |

Other repository modules, direct DB writers and offline jobs require
their own coverage or proven exclusion. A process-local fence can
exclude only registered writers from a capture. It cannot certify
native account/grant, endpoint or schema evidence.

## Admission and ownership

Reserve both distinct writer GUIDs under one fence lock before
calling the synchronous builder. An existing registered writer,
capture or capacity failure refuses both. The admitted pair
excludes other registered writers until each exact lease settles.
Once a builder starts, an
exception, rejected write or unknown outcome preserves uncertainty
on both GUIDs. The paired path refuses another build while either
GUID is uncertain. One pending slot owns the exact transaction and
its result. The single-writer API retains its existing behavior.

Shutdown closes both service gates while holding the service mutex.
Tracker locks precede fence access on submission and settlement.
Builders run outside the tracker locks, including when shutdown
is requested from inside a builder. Receipt binding and polling
take the holder lock before the receipt store. The existing
snapshot handoff releases these locks before its wire step.

The process owner initializes the receipt observer before the
service so observer lifetime covers teardown of its holders. Repeated
acquisition in the same process recovers the same sealed owner and
retained evidence. Shutdown reports drained work and held custody
separately. Held custody includes retained protected captures and
ordinary uncertain results. Keep the owner and fence through graceful
pool close and the pending custody decision.

The same-process lifetime rule covers actor replacement. Recovery
across a physical restart requires a durable unresolved-hold source
and a fail-closed startup rule against that source. The current
service stores its custody in memory. Native trade, login, logout,
other writer registration and the restart decision remain unwired.
