# Alt Progression — production writer and session integration review

Owner: CosmicCuddle. 2026-12-16. Source review only; no runtime change, production build or release approval.

## Evidence and scope

Reviewed Core isolated branch feature/alt-progression-keyed-ordering-20261216 (previous verified documentation head d792a96b25d876700b4c440211126c0d9bfa0415, tested source pin 2f397eaa6692c748e38abbee95b3132d250f06af). Playerbots reviewed at earlier owner-reported checkout a4e7bd3f43c891ba765bc57ca4cb8513f2d70093; not proof of current deployment. Existing fixture tests passed on GitHub run 49914715273; these are not tests of these runtime entry points.

| Source / line | Confirmed behavior | Required integration |
|---|---|---|
| PlayerStorage.cpp:7238–7305 | Ordinary full save submits legacy unacknowledged transaction; far teleport schedules delayed save and returns; saves character, quests, settings, inventory and other state; pet save separate | Before reservation, drain prior relevant writers and confirm actual preimage; do not treat empty/delayed save as completed. No global replacement of save API |
| PlayerStorage.cpp:7321–7333; Player.cpp:16280–16310 | Inventory/gold partial transaction; refund changes memory before submitting | Protect entire producer and transaction, not only full saves or Vezrath. Preserve refund and inventory atomicity |
| PlayerStorage.cpp:7654–7718 | Quest and rewarded marker dirty maps cleared on construction, not acknowledgement; optional standalone submission | Purchase must not use ordinary quest save as rollback/reconciliation primitive. Preserve unrelated dirty state |
| Player.cpp:15263 onward; CharacterDatabase.cpp:515–531 | Character save contains money; absolute and additive money writes and marker insert/delete/update exist | Audit both absolute and relative writers, all direct SQL and prepared statements |
| PlayerSettings.cpp:102–119, 193–255 | Offline settings path sync reads then async REPLACE; online read can auto-create missing source; normal save serializes cached settings; malformed paid row is preserved | Exclude purchase-owned canonical state from stale generic replacement in managed mode; preserve malformed rows and unrelated settings (including naxx_plr_dialogue). Do not introduce second entitlement ledger |
| CharacterHandler.cpp:675–799 | Normal login holder submitted on legacy lane; reconnect reuses Player, moves session pointer, existing F14 conditional hook | Admission before loading, check exact GUID/account/epoch and freshness at completion; reconnect must not claim a new lease over existing Player or bypass unresolved state |
| CharacterHandler.cpp:802–819; PlayerStorage.cpp:5221,5512 | Direct load caller supported; Player attached and script load hook during load | Reject unadmitted/stale holder before construction and script effects, preserve ownership checks |
| WorldSession.cpp:692–883 | Logout resolves teleport, executes hooks, saves, removes Player; online marker separately updated | Stop new purchases at retirement boundary; final save and any subsequent relevant cleanup writes must be ordered before retirement acknowledgement. Do not retain dangling Player/Session pointers or assume final save is last writer |
| WorldSession.cpp:1626–1666 | Cluster redirect uses legacy async transaction, callback reports success and later kicks; far-teleport early return possible | Managed purchase path needs explicit cluster/redirect support or fail-closed sale eligibility; no blanket change to existing redirect |
| Player.cpp:4091 onward, 4286,4290,4400 | Character deletion removes quest/status/settings rows | Prevent deletion/ownership mutation while unresolved; account and GUID reuse/lifecycle reviewed before production |
| Playerbots src/Bot/PlayerbotMgr.cpp:163–205, 225–275 | Bot login schedules its own holder, calls HandlePlayerLoginFromDB directly; pending cleanup defers destruction until callback returns | Shared admission at holder submission and completion for human, Altbot and RNDBOT paths. Keep bot lifecycle and existing eligibility policy. Do not add blocking waits inside callback processor |
| Playerbots src/Bot/PlayerbotMgr.cpp:425,465,494,659,1721–1734 | Independent bot save/logout callers | Test common save/retirement path, without changing bot purchase policy |

## Proposed implementation boundary (not yet implemented)

1. Inventory all producers of money, quest markers, receipt/provenance rows, login holders, ownership changes and session teardown on final matched Core/IP/Services/Naxx/Playerbots sources, including direct SQL and custom local modules. Default-branch connector searches for HandlePlayerLoginFromDB and PlayerSettingsStore::UpdateSetting returned no matches despite known real call sites; this is NOT exhaustive coverage.
2. One managed GUID lane and durable lease, shared by purchase and all conflicting writers. A queue of only purchase transactions cannot stop a stale ordinary save. Establish admission before holder queries, validate freshness again before any load/script side effect. Same live Player rebind retains ownership identity; distinguish authentication session rebind from new durable owner.
3. Purchase preparation on owning execution context: block conflicting mutations at their producer, drain outstanding writers, verify exact preimage and quote, then reserve with immutable fence. No synchronous wait holding map/session locks. Protect shared multi-character operations without splitting their transaction; define deterministic lock order or reject/defer before any side effect when necessary. Do not silently drop legitimate gold, quest or inventory operations.
4. Apply checked single-attempt effect transaction, exact journal and immutable fence; unknown outcome stays blocked, never blindly retry/refund. Reconcile actual Player money, marker, receipt, provenance and dirty-state caches only on owning context with identity validation. Do not call ForceUpdateProgressionState as a paid bundle primitive. Do not claim success from synthetic memory flag.
5. Retirement: block new purchases, preserve legitimate cleanup and unrelated save behavior; keep durable unresolved state if Player is destroyed. Verify exact final save completion and no later conflicting writer before release. New load must resolve prior lease using positive evidence, not timeout or absence. No raw session pointer in database completion that can outlive its owner.
6. Default-OFF integration. Fail closed for unsupported managed operation without disabling ordinary legacy gameplay when feature is OFF. Existing REP, FAP, PLR, identity services and F14 lifecycle hooks must be preserved.

## Acceptance additions

- Old ordinary save queued before reserve, late partial/refund or additive money writer, stale settings replacement, quest dirty state and legitimate unrelated settings across effect and rejection.
- Login queued before retirement, stale holder callback, bot pending cancellation and teardown, same-Player reconnect, different-character reconnect, teleport-delayed save, logout with save=false, deletion and account transfer, cluster redirect, server shutdown and interrupted successor claim.
- Multi-character trade/mail/auction operations: no lost gold or items, preserve transaction semantics and avoid deadlock.
- Actual Player cache reconciliation and real failure injection at BEGIN/DML/COMMIT, process death and network interruption. Existing MySQL 8.0 fixture success does not prove MySQL 8.4 or gameplay.

No gameplay code, SQL schema/config/DBC, stable merge or production activity in this checkpoint. Next: complete source inventory and implement narrow admission/producer integration against exact matched pins, with tests. Do not enable payment while any conflicting writer remains unaccounted for.
