# CSA-CLA-001 — Protected offline payments: character writer protection

DEV-02 (Claude) for Coordination #61. Branch `feature/csa-cla-001-writer-protection` from Core `f4fd618184cfdb1bf046cbfaa065356da9f893db`; first round `a05dc18`, correction round 1 answers DEV-01 comment 7867538142. Development review only. This change has no NPC caller, no live, stable, config, SQL-migration or production effect, and does not approve or enable sales.

## Correction round 1 (DEV-01 points 1–5)

| # | DEV-01 finding | Change | Evidence |
|---|---|---|---|
| 1 | A refused keyed write during a committed reservation released the raw barrier | Lifecycle (Protected/AwaitingSuccessor/...) is separate from a **sticky quarantine overlay**; quarantine never changes the lifecycle or releases a hold. An unresolved hold stays unresolved whatever the reason | `ReserveThenRefusedKeyedWriteKeepsProtection` (standalone) and `ReserveThenRefusedKeyedWrite` (DB): reserve → refused keyed write → End still `HoldUnresolved`, debit `Tainted`, a later raw write still recorded, legacy exclusive path still Busy, only Cancel resolves, admission stays blocked |
| 2 | Query/AsyncQuery/holders bypassed classification; server-wide raw refusal loses gameplay writes | Raw SQL is **never refused**. A raw write published while a purchase is unresolved **taints** it (no Hold/Reserve/SettleDebit, Cancel only, nothing debited); a raw write after a verified debit and before successor admission **quarantines** the buyer. `Query`, `AsyncQuery` (raw and prepared) now classify; plainly read-only text (leading `SELECT`/`SHOW`) is neutral, everything else (incl. `/*!…*/`, `WITH`, `EXPLAIN`, `SET`, `CALL`) counts as a possible write. Holders: see coverage. Raw writers are inventoried below | `RawTaintBeforeDebitFailsClosed`, `RawAfterDebitQuarantines`, `ReadOnlySqlClassifier`; DB `RawTaintBeforeDebit`, `RawAfterDebit` (raw writes applied, not lost) |
| 3 | `AcquireToken` reissued the Open epoch without proof of exclusive admission; stale token after logout/relog | Replaced by a verified load lifecycle: `AdmitCharacterLoad` issues a fresh epoch only to a **detached** character (a second admission while attached is refused: no reacquisition); `ReleaseCharacterLoad(token)` at logout retires it. `Begin` requires a released admission in this process (`NotAdmitted` otherwise) and refuses while attached | `AdmissionLifecycle`, `StaleTokenAfterLogoutRelog`, `AdmissionRace` (8 concurrent admits → exactly one); DB `StalePreparedWrite`, relog checks in `Contention` |
| 4 | Uncertain Reserve may leave no durable row; process-local quarantine is lost on restart | New first step **Hold**: a verified durable hold row (production: `ip_alt_active_operation`) must commit **before** any other step. Settle/Cancel must delete it in the same transaction as their effect. Uncertainty is never cleared or inferred in-process. Argument below. Residual: refused-write and raw-after-debit quarantines are process-local (proposal below) | `UncertainStepsQuarantine` (all four steps); DB `Uncertain` + restart run: hold retained, `MayLoadWithoutPendingPurchase` refuses in a new process with an empty fence, no charge or refund |
| 5 | Trusted caller contract undocumented | Contract written in `DatabaseWorkerPool.h` and below. The fence authorises key and order only; SQL exactness is the caller's (IP, reviewed by DEV-01) | Harness step helpers follow it exactly |

## Problem closed

`TryExclusiveIdleTransactionOnce` excluded only character-pool work that had already been submitted. A write prepared from pre-purchase state and published after the exclusive call returned was accepted. That covers an earlier producer's token-less save, a callback doing read-then-write, a `SaveGoldToDB` or full character save, or an `Enqueue` blocked on the gate. Such a write could overwrite the exact debit, quest markers or settings with stale absolute values. `HasSingleAsyncConnection()` was being used as evidence of exclusion, which it is not.

## Mechanism (character pool only; login and world pools unchanged)

`CharacterWriteFence.h` holds a process-local registry per character GUID: a **lifecycle**, an **epoch**, the purchase step flags, and a **sticky quarantine overlay**.

| Lifecycle | Entered by | Keyed protected writes (managed character) | Raw SQL published | Admission |
|---|---|---|---|---|
| (no record) | — | allowed (legacy) | allowed | allowed |
| Attached(epoch) | `AdmitCharacterLoad` | only with token == current epoch | allowed | `AdmitCharacterLoad` again → `AlreadyAttached` |
| Detached | `ReleaseCharacterLoad` | refused (no current token) | allowed | allowed (new epoch) |
| Protected(op) | `BeginCharacterPurchaseProtection` (from Detached only) | refused | allowed; **taints** the purchase, or **quarantines** it after a verified debit | refused |
| AwaitingSuccessor | `EndCharacterPurchaseProtection` | refused | allowed; quarantines the buyer if it was debited | allowed (successor gets new epoch) |
| + quarantine overlay | uncertain step, refused keyed write, raw after debit | refused | allowed | refused (all paths) |

* "Managed" = the character has been purchase-protected in this process. A never-purchased character is tracked for attachment (so `Begin` can prove detachment) but its writes are not token-checked.
* `Begin` advances the epoch under the publication gate: every token issued earlier is stale from that instant, before Hold. Every later transition (End, admit, release) advances it again, so a token is valid only for the one attachment that received it.
* Purchase effects run only through `TryAuthorizedPurchaseStepOnce(guid, op, Hold → [Reserve] → SettleDebit | Cancel, ...)`. The pool must be idle (all earlier publications finished), authorisation is decided under the gate after the idle check, and the outcome is recorded before publication resumes. A refused step reports `NotAuthorized` with the reason (`NotProtected`, `WrongOperation`, `OutOfSequence`, `Tainted`, `Uncertain`, `Terminal`).
* Ordering argument for raw taint: a raw write published before `Begin` executes before Hold (idle requirement), so it is ordered before any money moves. A raw write published after `Begin` cannot be attributed, so the fence assumes it may be the buyer's stale state: before debit the purchase may only cancel; after debit the buyer is held for reconciliation.
* The legacy `TryExclusiveIdleTransactionOnce` (unattributable raw DML) returns `Busy` without running while a raw write would taint or quarantine a purchase.
* Refusal is whole-operation and only for keyed or malformed protected statements. Nothing in a refused operation is published, partly applied or retried. Future/result APIs report it (`false`, null result); void APIs can only log `sql.sql` errors. The managed character is quarantined because its write was lost.

### Durable hold and restart (point 4)

* Hold moves no money and is verified before anything else. If Hold itself is uncertain, nothing has moved; if its row lands later it only blocks the next login (fail closed).
* Every later step runs with a **verified** hold row present. An uncertain Reserve/SettleDebit/Cancel therefore always leaves that row unless the step's own transaction committed.
* SettleDebit and Cancel delete the hold row in the **same transaction** as their effect. Under InnoDB atomicity, after the old process is gone (its connection closed: uncommitted work rolled back, committed work durable), "hold row absent" means that transaction committed, and the receipt says which one. This is the exact-atomic-journal argument DEV-01 allowed; it **depends on no other writer deleting hold rows** (deployment precondition below). Absence is never used to clear an in-process uncertainty: in the live process an uncertain step stays quarantined until restart and operator reconciliation.
* After restart the fence is empty; the existing `MayLoadWithoutPendingPurchase` refuses every load path while the hold row exists. Reconciliation of a retained hold is IP's existing recovery; nothing is refunded or retried here.
* **Residual (needs a decision):** quarantines for a *refused keyed write* or *raw SQL after debit* are process-local. After a restart before reconciliation the character would be admitted. Proposed safe scope: a Core-owned durable marker table (e.g. `cosmic_character_write_quarantine(guid, reason, first_seen)`) written by the pool on such a quarantine and checked by the admission guard; this is new schema and the write itself may fail, so it needs DEV-01/IP approval. Until then: these events are logged as `sql.sql` errors and must be reconciled before any restart (operator rule).

### Trusted caller contract (point 5)

The fence cannot inspect SQL. For exactly this buyer GUID and operation id, the caller must supply:

| Step | Transaction (one, exact) | Precondition | Proof |
|---|---|---|---|
| Hold | INSERT the durable active-operation row; no money | no active row for the buyer or operation, expected money | that exact row exists |
| Reserve (optional) | ledger reservation only; no money | hold row present, no reservation | reservation and hold row present |
| SettleDebit | debit + receipt + DELETE hold row (+ reservation) | hold row present, no receipt, exact money | receipt present, hold row absent, exact money |
| Cancel | release reservation + DELETE hold row; no money | hold row present | hold row absent, no receipt |

Never a generic or caller-chosen statement, never another GUID, never a retry after `Uncertain`. If IP's current first transaction already inserts the active-operation row and moves no money, it can be submitted as Hold unchanged; if it debits or reserves money together with the row, it must be split (IP dependency for DEV-01).

### Protected statement set v1 (`DatabaseWorkerPool.cpp`)

| Statement | GUID parameter | What it writes |
|---|---|---|
| `CHAR_INS_CHARACTER`, `CHAR_UPD_CHARACTER` | first, last | full row including money |
| `CHAR_UDP_CHAR_MONEY`, `CHAR_UDP_CHAR_MONEY_ACCUMULATIVE` | 1, 1 | absolute and additive money. Additive is deliberately **not** exempt: it changes the debited balance between preimage and debit |
| `CHAR_UPD_DELETE_INFO`, `CHAR_UDP_RESTORE_DELETE_INFO`, `CHAR_DEL_CHARACTER` | 0, 2, 0 | ownership and deletion |
| `CHAR_INS/DEL/UPD_CHAR_QUESTSTATUS_REWARDED*` (6 statements) | per statement | rewarded quest markers, including faction-change rewrites |
| `CHAR_REP_CHAR_SETTINGS`, `CHAR_DEL_CHAR_SETTINGS` | 0 | character settings (paid canonical state) |

The following were reviewed and deliberately not classified, because they do not write the protected columns or tables: mail (money stays in `mail` until the owning Player takes it, then reaches `characters.money` via a protected save), inventory and items, honour and arena points, position, `at_login`, level and XP, taxi, titles, and online flags. Global statements without a GUID (for example `CHAR_UPD_ALL_AT_LOGIN_FLAGS` and `CHAR_UPD_ALL_HONOR_POINTS`) do not touch protected columns. Raw SQL is never attributed to a character.

### Coverage of the query paths

| Path | Character pool behaviour |
|---|---|
| `Execute`, `DirectExecute`, transactions (all commit forms) | prepared: classified; raw text: neutral if plainly read-only, otherwise raw |
| `Query(sql)`, `AsyncQuery(sql)` | neutral if plainly read-only (no gate taken), otherwise raw (published, may taint) |
| `Query(stmt)`, `AsyncQuery(stmt)` | classified; a refused protected statement returns a null result |
| `DelayQueryHolder*` | **not classified by code** (holder statements are private to `QueryHolder.h`, outside this remit). Reviewed: all 41 Core `SetPreparedQuery` call sites use `*_SEL_*` statements. Modules not reviewed |
| Multi-statement text | not possible: the connector sets client flags 0 (no `CLIENT_MULTI_STATEMENTS`) |
| Stored functions/triggers called from a `SELECT` | not analysed (residual) |

### Raw character writer inventory (point 2; Core `src` at the branch head)

Raw writers are never refused. Before sales are enabled, each runtime writer must be migrated to a prepared statement or shown not to run while purchases are possible; otherwise purchases fail closed (tainted) whenever it runs in a purchase window.

**Runtime, every player save (highest impact):**
* `Player.cpp:3873` `_SaveSpellCooldowns` appends raw `INSERT INTO character_spell_cooldown` to the **save transaction of every player** with cooldowns. Any player save during a purchase window taints that purchase. Migrate to a prepared statement (DEV-01 file).
* `ManagedCharacterSaveSql.h`, `ManagedCharacterAdmissionSql.h`, `AltProgressionObservationSql.h`, `PaidExpansionNewCharacterSql.h`, `ExclusiveReferencePreference.h` (raw journal/owner/reference DML in managed saves and admissions). Same effect. Migrate the journal DML to prepared statements (unprotected statements are neutral) — DEV-01 files.

**Runtime, protected state written raw (must migrate to a keyed statement):**
* `cs_character.cpp:1094` `.character changeaccount`: `Query("UPDATE characters SET account=…")` (ownership). After successor admission it is uncovered.
* `PlayerDump.cpp:947` character import: raw `INSERT`s into `characters` and child tables for a new GUID.

**Runtime, unprotected tables (taint only):**
`log_money` (`Guild.cpp:1742/1799`, `TradeHandler.cpp:588/593`, `MailHandler.cpp:356/598`, `AuctionHouseMgr.cpp:237`), `log_encounter` (`Map.cpp:3063`), `Pet.cpp:2241`, `PetitionsHandler.cpp:212-213`, `ArenaTeamMgr.cpp:141-143` (arena reset), `ArenaSeasonMgr.cpp:178/190`, `InstanceSaveMgr.cpp:324/354` (instance reset), `GuildMgr.cpp:413` (daily withdraw reset), `cs_deserter.cpp:192/283/371/375`.

**Startup/maintenance (before sessions are accepted; harmless unless run during a purchase):**
`worldserver Main.cpp:521`, `World.cpp:844-846`, `GuildMgr.cpp` load cleanups, `GroupMgr.cpp:110-162`, `InstanceSaveMgr.cpp:269-284`, `ObjectMgr.cpp:7610-7613`, `ArenaTeamMgr.cpp:173`, `CharacterDatabaseCleaner.cpp`.

**Not inventoried here:** modules (Playerbots, other module SQL) and out-of-process writers. They must be inventoried the same way before activation.

## Interface contract

```cpp
// DatabaseWorkerPool<CharacterDatabaseConnection>; other pools: Unavailable/Invalid/false
Fence::Admission     AdmitCharacterLoad(uint32 guid);            // Admitted | SuccessorAdmitted | AlreadyAttached | Protected | Quarantined | Exhausted | Invalid
Fence::ReleaseResult ReleaseCharacterLoad(Token token);          // Released | Stale
Fence::BeginResult   BeginCharacterPurchaseProtection(uint32 guid, uint64 operationId);
                     // Protected | NotAdmitted | Attached | AlreadyProtected | AwaitingSuccessor | Quarantined | Exhausted | Invalid
PurchaseStepResult   TryAuthorizedPurchaseStepOnce(uint32 guid, uint64 operationId, Fence::Step step,
                         std::string_view precondition, SQLTransaction const& exactDml, std::string_view committedProof,
                         Fence::StepAuthorization* refusal = nullptr);
                     // NotAuthorized | Unavailable | Busy | PreconditionRejected | VerifiedCommit | Uncertain
Fence::EndResult     EndCharacterPurchaseProtection(uint32 guid, uint64 operationId);
                     // Ended | EndedQuarantined | NotProtected | WrongOperation | HoldUnresolved | UncertainOutcome
bool                 BlocksCharacterAdmission(uint32 guid) const;  // protected or quarantined
CharacterWriteDiagnostics DescribeCharacterWriteDiagnostics() const;   // diagnostics, never attestation
void                 CommitCharacterTransaction(SQLTransaction, std::vector<Token> const&);
TransactionCallback  AsyncCommitCharacterTransaction(SQLTransaction, std::vector<Token> const&);
void                 ExecuteCharacterWrite(PreparedStatement*, std::vector<Token> const&);
void                 DirectExecuteCharacterWrite(PreparedStatement*, std::vector<Token> const&);
```

`MayLoadWithoutPendingPurchase` (CharacterPurchaseAdmissionGuard.h) refuses when `BlocksCharacterAdmission(guid)` is true, on every existing load path. It issues no token; AwaitingSuccessor no longer blocks it (the successor is admitted by `AdmitCharacterLoad`).

## Integration notes for DEV-01 (shared files, not edited here)

1. **Remove `HasSingleAsyncConnection()` as eligibility** (WorldSession.cpp, controlled relog). Do not substitute diagnostics.
2. **Load lifecycle, bound to the Player object's lifetime (not the WorldSession):** call `AdmitCharacterLoad(guid)` after `MayLoadWithoutPendingPurchase` passes and **before** the login holder reads state (CharacterHandler.cpp login path); keep the token on the Player; call `ReleaseCharacterLoad(token)` when the Player is destroyed after its final save has been **submitted** (every logout path: normal, kick, disconnect, controlled relog detach, server shutdown). A reconnect to a Player still in world reuses its token. A missed release refuses the next login of that character (fail closed, logged).
3. **Offline producers** of protected state (character delete/restore, faction change, GM additive money, rename/customize if they write protected statements) admit and release around their write and pass the token (`ExecuteCharacterWrite` / `DirectExecuteCharacterWrite` / `Commit*CharacterTransaction`).
4. **Controlled relog (`Ready`)**: after the final save is verified and the load is released, call `BeginCharacterPurchaseProtection(request.guid, request.operation)`; on any result other than `Protected`, refuse without debit.
5. **Delivery (IP)**: submit Hold, [Reserve], SettleDebit or Cancel through `TryAuthorizedPurchaseStepOnce` per the caller contract. Map `Uncertain` → `ControlledRelogDelivery::Uncertain` (existing quarantine and kick); `Busy` → retained, no retry loop; `NotAuthorized/Tainted` before a verified hold → refuse without debit; after a verified hold → Cancel. After a verified Settle/Cancel (or before any Hold) call `EndCharacterPurchaseProtection`.
6. **Token binding (required before enabling sales)**: every producer of protected state for a managed character publishes with the Player's token: `Player::SaveToDB`, `SaveInventoryAndGoldToDB`, `SaveGoldToDB` callers (Guild.cpp, MailHandler.cpp, PlayerUpdates.cpp), quest-reward markers, PlayerSettings, deletion/restore, faction change, the managed save path (`ManagedCharacterSaveSql` appends `CHAR_UDP_CHAR_MONEY`). Untokened protected writes to a managed character are refused and quarantine it (fail closed).
7. **Raw writer migration**: see the inventory; the per-save cooldown insert and the managed journal DML are the ones that will otherwise taint most purchases.

## Proposed test registration (DEV-01 owns CMakeLists and the manifest)

```cmake
# standalone, no database: add to the existing non-database foreach list
alt_progression_test(alt_character_write_fence "${CMAKE_CURRENT_LIST_DIR}/character_write_fence.cpp" FALSE)
# disposable MySQL (database target):
alt_progression_test(alt_character_write_fence_harness "${CMAKE_CURRENT_LIST_DIR}/character_write_fence_harness.cpp" TRUE)
target_include_directories(alt_character_write_fence_harness PRIVATE "${CMAKE_SOURCE_DIR}/src/server/database/Database")
```

Fixture: load `tests/character_services/character_write_fence_fixture.sql` into a fresh `ip_paid_harness` holding the Core characters schema and **no IP schema**: it creates a minimal stand-in `ip_alt_active_operation(buyer_guid, operation_id)` (only what the Core guard reads; `CREATE` fails loudly if the real IP table exists), plus `harness_fence_reservation`, `harness_fence_receipt`, and GUIDs 2201–2209. Run the harness once normally, then once with argument `restart` as a new process.

## Test evidence (isolated, local, 2026-12-19)

Linux container, disposable MySQL 8.0.46 on 127.0.0.1, fresh `ip_paid_harness` with the Core base characters schema, least-privilege `harness` account. No native worldserver, no CI.

| Check | Result |
|---|---|
| `database` library build (GCC 13.3, CI-equivalent configure flags, NOPCH, Release) | built, 0 warnings |
| `DatabaseWorkerPool.cpp` with clang 18.1.3 `-Wall -Wextra` (syntax/semantic check) | 0 diagnostics |
| `character_write_fence.cpp` standalone: GCC and clang `-Wall -Wextra -Werror`; GCC ThreadSanitizer; GCC ASan+UBSan | all 18 groups pass; sanitizers clean (50-round publication/Begin race, 50-round 8-thread admission race) |
| `character_write_fence_harness` run 1 | 72/72 PASS; diagnostics quarantined=7, refusedKeyed=9, rawWhileUnresolved=4, uncertain=1 |
| `character_write_fence_harness restart` (new process) | 5/5 PASS |
| Both runs repeated 3 times on a fresh fixture | stable, 0 failures |

The uncertain case is simulated with an unverifiable proof (the effect commits, the readback cannot prove it). Real BEGIN/COMMIT/network fault injection was not performed.

## Unresolved coverage and limitations (sales must stay OFF)

* **External writers are not proven.** Deployment preconditions: exactly one worldserver per character database; no web, GM tool, other-process SOAP, out-of-process bot, cron or manual SQL writer on `characters`, `character_queststatus_rewarded`, `character_settings` or the IP purchase/hold tables while sales are enabled; nothing but Settle/Cancel deletes hold rows. Code cannot verify this.
* **Raw SQL after successor admission is uncovered** (counted in `rawWritesUncovered`). Inventory above; modules not inventoried.
* **Availability:** until the inventory's runtime writers are migrated, purchases fail closed (tainted, Cancel only) whenever any raw character write is published in their window, and a raw write in the short window after debit holds the buyer for reconciliation.
* **Process-local quarantines** for refused writes and raw-after-debit (proposal above). Uncertain steps are durable through the hold row.
* **Holders** are covered by review, not code. Stored functions/triggers are not analysed.
* Not compiled or run here: worldserver, game, IP or Services code; native gameplay; real fault injection; MySQL 8.4.

## Rollback

Revert the branch commits. They only touch `DatabaseWorkerPool.cpp/.h`, `CharacterPurchaseAdmissionGuard.h`, the new `CharacterWriteFence.h`, the new tests and fixture, and this document. No schema, data, config or migration change. Before integration no caller invokes the new API: behaviour is unchanged apart from per-statement classification, the read-only check on raw query text, and outstanding counting of direct writes and possibly-writing sync queries. After integration the kill switch is the default-off purchase path (Begin never called). Durable purchase state is never refunded or reset by rollback.
