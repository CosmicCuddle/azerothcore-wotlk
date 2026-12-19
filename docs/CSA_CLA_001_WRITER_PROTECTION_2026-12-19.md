# CSA-CLA-001 — Protected offline payments: character writer protection

DEV-02 (Claude) for Coordination #61. Branch `feature/csa-cla-001-writer-protection` from Core `f4fd618184cfdb1bf046cbfaa065356da9f893db`; first round `a05dc18`, correction round 1 answers DEV-01 comment 7867538142, correction round 2 answers 7869237094/7869780406. Development review only. This change has no NPC caller, no live, stable, config, SQL-migration or production effect, and does not approve or enable sales.

## Correction round 1 (DEV-01 points 1–5)

| # | DEV-01 finding | Change | Evidence |
|---|---|---|---|
| 1 | A refused keyed write during a committed reservation released the raw barrier | Lifecycle (Protected/AwaitingSuccessor/...) is separate from a **sticky quarantine overlay**; quarantine never changes the lifecycle or releases a hold. An unresolved hold stays unresolved whatever the reason | `ReserveThenRefusedKeyedWriteKeepsProtection` (standalone) and `ReserveThenRefusedKeyedWrite` (DB): reserve → refused keyed write → End still `HoldUnresolved`, debit `Tainted`, a later raw write still recorded, legacy exclusive path still Busy, only Cancel resolves, admission stays blocked |
| 2 | Query/AsyncQuery/holders bypassed classification; server-wide raw refusal loses gameplay writes | Raw SQL is **never refused**. A raw write published while a purchase is unresolved **taints** it (no Hold/Reserve/SettleDebit, Cancel only, nothing debited); a raw write after a verified debit and before successor admission **quarantines** the buyer. `Query`, `AsyncQuery` (raw and prepared) now classify; plainly read-only text (leading `SELECT`/`SHOW`) is neutral, everything else (incl. `/*!…*/`, `WITH`, `EXPLAIN`, `SET`, `CALL`) counts as a possible write. Holders: see coverage. Raw writers are inventoried below | `RawTaintBeforeDebitFailsClosed`, `RawAfterDebitQuarantines`, `ReadOnlySqlClassifier`; DB `RawTaintBeforeDebit`, `RawAfterDebit` (raw writes applied, not lost) |
| 3 | `AcquireToken` reissued the Open epoch without proof of exclusive admission; stale token after logout/relog | Replaced by a verified load lifecycle: `AdmitCharacterLoad` issues a fresh epoch only to a **detached** character (a second admission while attached is refused: no reacquisition); `ReleaseCharacterLoad(token)` at logout retires it. `Begin` requires a released admission in this process (`NotAdmitted` otherwise) and refuses while attached | `AdmissionLifecycle`, `StaleTokenAfterLogoutRelog`, `AdmissionRace` (8 concurrent admits → exactly one); DB `StalePreparedWrite`, relog checks in `Contention` |
| 4 | Uncertain Reserve may leave no durable row; process-local quarantine is lost on restart | New first step **Hold**: a verified durable hold row (production: `ip_alt_active_operation`) must commit **before** any other step. Uncertainty is never cleared or inferred in-process. (Round 2 supersedes the original delete-on-settle design: see the retained hold below) | `UncertainStepsQuarantine` (all four steps); DB `Uncertain` + restart run: hold retained, `MayLoadWithoutPendingPurchase` refuses in a new process with an empty fence, no charge or refund |
| 5 | Trusted caller contract undocumented | Contract written in `DatabaseWorkerPool.h` and below. The fence authorises key and order only; SQL exactness is the caller's (IP, reviewed by DEV-01) | Harness step helpers follow it exactly |

## Correction round 2 (DEV-01 7869237094 and answers in 7869780406)

| DEV-01 item | Change | Evidence |
|---|---|---|
| Restart after a refused protected write or raw-after-debit must be fail-closed without a marker | **Retained hold.** SettleDebit and Cancel record their exact resolution and **keep** the active (hold) row. Only `TryAdmitSuccessorAfterReleaseOnce` deletes it: an authorised, verified exact DELETE that revalidates the operation, resolution and postimage, then issues the successor's token in the same exclusive critical section, with no publication in between. Release is refused while the buyer is quarantined (refused write, raw after debit) or uncertain, so the row keeps blocking every load path across any crash or restart. No new schema, no marker | standalone `HoldSequenceAndSuccessor`, `ReserveThenRefusedKeyedWriteKeepsProtection`, `RawAfterDebitQuarantines`, `UncertainReleaseQuarantines`; DB `SettleLifecycle`, `RawAfterDebit`, `ReserveThenRefusedKeyedWrite`, `CrashAfterSettle`, `ReleaseBusyAndUncertain`, restart run |
| A quarantined/tainted cancel must not delete the only durable guard; distinguish clean cancel from refused-write quarantine | Cancel no longer deletes the row. A clean or merely tainted cancel (nothing debited) is released at the next admission; a quarantined cancel is never released in-process | DB: `taint` (released), `refused` (release `Quarantined`, row kept) |
| No automatic release after restart from the resolution alone | The new process has no fence state for the row, so release reports `NotAuthorized` and the row stays; recovery disposition for rows from an earlier process is IP/DEV-01's | restart run: 2208, 2209, 2210 not released |
| Holders: modules and non-read-only prepared holder use | Narrow read-only accessor on `SQLQueryHolderBase` (approved Q2). Every `DelayQueryHolder*` statement is classified at submission; a protected or malformed statement refuses the whole holder, which completes at once with no results (status stays NotChecked) and executes nothing | DB `Holders`: ordinary SELECT holder plus an unprotected UPDATE complete normally; a protected write in a Checked holder is refused whole |
| `CHAR_INS_ALT_UNPAID_RECEIPT` | Per DEV-01 Q1: not merged here; DEV-01 adds it (GUID parameter 0) in the combined candidate | — |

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

### Durable hold and restart (points 4 and round 2)

The verified hold row (production: `ip_alt_active_operation`) exists from the verified Hold until the successor's verified release. A resolved hold is the active row joined with its exact resolution (production `ip_alt_resolution`, outcome 1 settled / 2 no effect), as DEV-01 confirmed for the consolidated DDL.

| Crash or restart window | Durable state | After restart |
|---|---|---|
| Before Hold, or Hold uncertain | nothing moved; a late-landing row only blocks | admitted, or blocked by the late row (fail closed). Hold is never retried |
| After verified Hold, before a terminal step (incl. uncertain Reserve or Settle) | active row, no resolution | blocked; IP recovery reconciles |
| After a verified terminal step, before release (incl. raw-after-debit or refused-write quarantine) | active row + resolution | blocked; release refused (no fence state); IP recovery decides the disposition |
| Release uncertain | row present (blocked) or deleted atomically with the release; the release was authorised only while clean | blocked, or admitted on the committed release |
| After verified release | resolution only | admitted normally |

* Absence is never used to clear an in-process uncertainty: in the live process an uncertain step stays quarantined until restart. The atomicity argument (a deleted row means its transaction committed) holds once the old process is gone, and **depends on nothing else deleting active rows** (deployment precondition).
* Refused keyed writes are not published, so the database never holds the stale value. During a purchase they keep the hold retained (durable). After successor admission they are a **gameplay data-loss** event, not a payment risk: containment is the in-process quarantine (all loads of that character refused until restart), a `sql.sql` error naming the GUID, the statement path and the counts, and the diagnostics counter. Recovery is operator review of that log entry before the character plays on after a restart. A durable record of these would need new schema and is not proposed.

### Trusted caller contract (point 5)

The fence cannot inspect SQL. For exactly this buyer GUID and operation id, the caller must supply:

| Step | Transaction (one, exact) | Precondition | Proof |
|---|---|---|---|
| Hold | INSERT the active row; no money | no active row for the buyer or operation, no resolution, expected money | that exact active row, no resolution |
| Reserve (optional; IP uses none) | ledger reservation only; no money | active row present, no reservation | reservation and active row present |
| SettleDebit | debit + receipt + exact resolution (outcome 1); **active row kept** | active row, no resolution, no receipt, exact money | receipt, resolution 1, active row, exact postimage |
| Cancel | release any reservation + exact resolution (outcome 2); no money; **active row kept** | active row, no resolution | resolution 2, active row, no receipt |
| ReleaseHold (`TryAdmitSuccessorAfterReleaseOnce` only) | exact DELETE of this buyer's active row for this operation | active row, exact resolution and outcome, exact owner and postimage | active row absent, resolution present |

Never a generic or caller-chosen statement, never another GUID, never a retry after `Uncertain`. Per DEV-01, IP's existing ReserveOffline (phase 59) is the Hold, and IP 811c1d0 exposes typed exact builders; the SettleDebit/Cancel builders must change from deleting the active row to keeping it (DEV-01 owns IP SQL, admission and recovery).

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
| `DelayQueryHolder*` (all three modes) | every queued statement classified at submission through the new read-only `GetPreparedQueryCount`/`GetPreparedQuery` accessors; a protected or malformed statement refuses the whole holder (completes at once, no results, nothing executed). Holders carry no token, so a managed character's protected write in a holder is refused |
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
Fence::Admission     AdmitCharacterLoad(uint32 guid);            // Admitted | SuccessorAdmitted | AlreadyAttached | Protected | Quarantined | HoldRetained | Exhausted | Invalid
Fence::ReleaseResult ReleaseCharacterLoad(Token token);          // Released | Stale
Fence::BeginResult   BeginCharacterPurchaseProtection(uint32 guid, uint64 operationId);
                     // Protected | NotAdmitted | Attached | AlreadyProtected | AwaitingSuccessor | Quarantined | Exhausted | Invalid
PurchaseStepResult   TryAuthorizedPurchaseStepOnce(uint32 guid, uint64 operationId, Fence::Step step,
                         std::string_view precondition, SQLTransaction const& exactDml, std::string_view committedProof,
                         Fence::StepAuthorization* refusal = nullptr);
                     // NotAuthorized | Unavailable | Busy | PreconditionRejected | VerifiedCommit | Uncertain
Fence::EndResult     EndCharacterPurchaseProtection(uint32 guid, uint64 operationId);
                     // Ended | EndedQuarantined | NotProtected | WrongOperation | HoldUnresolved | UncertainOutcome
std::optional<uint64> PendingCharacterHoldRelease(uint32 guid) const; // operation whose retained hold must be released
PurchaseStepResult   TryAdmitSuccessorAfterReleaseOnce(uint32 guid, uint64 operationId, std::string_view precondition,
                         SQLTransaction const& exactDelete, std::string_view committedProof, Fence::Admission& admission,
                         Fence::StepAuthorization* refusal = nullptr);
                     // VerifiedCommit => admission = SuccessorAdmitted with the token; anything else admits nobody
// StepAuthorization refusals: NotProtected | WrongOperation | OutOfSequence | Tainted | Quarantined | Uncertain | Terminal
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
5. **Delivery (IP)**: submit Hold, SettleDebit or Cancel through `TryAuthorizedPurchaseStepOnce` per the caller contract (Settle/Cancel keep the active row). Map `Uncertain` → `ControlledRelogDelivery::Uncertain` (existing quarantine and kick); `Busy` → retained, no retry loop; `NotAuthorized` before a verified hold → refuse without debit; after a verified hold (`Tainted`/`Quarantined`) → Cancel. After a verified Settle/Cancel (or before any Hold) call `EndCharacterPurchaseProtection`.
5a. **Successor admission**: if `PendingCharacterHoldRelease(guid)` names an operation, call `TryAdmitSuccessorAfterReleaseOnce` with IP's exact release SQL **instead of** `MayLoadWithoutPendingPurchase` + `AdmitCharacterLoad` (the guard would refuse while the row exists). Only `VerifiedCommit` admits; keep the returned token as in note 2. `Busy` → let the client retry login; `NotAuthorized` (quarantined) or `Uncertain` → refuse the login. A retained row with no pending release in this process (from an earlier process) goes to IP recovery, never to automatic release.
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

Fixture: load `tests/character_services/character_write_fence_fixture.sql` into a fresh `ip_paid_harness` holding the Core characters schema and **no IP schema**: it creates minimal stand-ins `ip_alt_active_operation(buyer_guid, operation_id)` (only what the Core guard reads; `CREATE` fails loudly if the real IP table exists) and `ip_alt_resolution(operation_id, buyer_guid, outcome)` stand-in, `harness_fence_reservation`, `harness_fence_receipt`, and GUIDs 2201–2211. Run the harness once normally, then once with argument `restart` as a new process.

## Test evidence (isolated, local, 2026-12-19)

Linux container, disposable MySQL 8.0.46 on 127.0.0.1, fresh `ip_paid_harness` with the Core base characters schema, least-privilege `harness` account. No native worldserver, no CI.

| Check | Result |
|---|---|
| `database` library build (GCC 13.3, CI-equivalent configure flags, NOPCH, Release) | built, 0 warnings |
| `DatabaseWorkerPool.cpp`, `QueryHolder.cpp` with clang 18.1.3 `-Wall -Wextra` (syntax/semantic check) | 0 diagnostics |
| `character_write_fence.cpp` standalone: GCC and clang `-Wall -Wextra -Werror`; GCC ThreadSanitizer; GCC ASan+UBSan | all 19 groups pass; sanitizers clean (50-round publication/Begin race, 50-round 8-thread admission race) |
| `character_write_fence_harness` run 1 | 88/88 PASS; diagnostics quarantined=8, refusedKeyed=10, rawWhileUnresolved=4, uncertain=2 |
| `character_write_fence_harness restart` (new process) | 11/11 PASS (durable blocks without a marker, no automatic release, released rows admitted) |
| Both runs repeated 3 times on a fresh fixture | stable, 0 failures |

The uncertain cases (Reserve, release) are simulated with an unverifiable proof (the effect commits, the readback cannot prove it). Crash windows are simulated by ending the first process at the stated point and checking a new process. Real BEGIN/COMMIT/network fault injection and kill -9 were not performed.

## Unresolved coverage and limitations (sales must stay OFF)

* **External writers are not proven.** Deployment preconditions: exactly one worldserver per character database; no web, GM tool, other-process SOAP, out-of-process bot, cron or manual SQL writer on `characters`, `character_queststatus_rewarded`, `character_settings` or the IP purchase/hold tables while sales are enabled; nothing but Settle/Cancel deletes hold rows. Code cannot verify this.
* **Raw SQL after successor admission is uncovered** (counted in `rawWritesUncovered`). Inventory above; modules not inventoried.
* **Availability:** until the inventory's runtime writers are migrated, purchases fail closed (tainted, Cancel only) whenever any raw character write is published in their window, and a raw write in the short window after debit holds the buyer for reconciliation.
* **Payment windows are durable through the retained hold** (no marker). Refused writes after successor admission are a process-local data-loss containment (see above), not a payment guard.
* **Recovery disposition** for retained rows from an earlier process is IP/DEV-01's; this branch only guarantees they are never released automatically.
* Stored functions/triggers are not analysed.
* Not compiled or run here: worldserver, game, IP or Services code; native gameplay; real fault injection; MySQL 8.4.

## Rollback

Revert the branch commits. They only touch `DatabaseWorkerPool.cpp/.h`, `CharacterPurchaseAdmissionGuard.h`, `QueryHolder.h` (read-only accessor), the new `CharacterWriteFence.h`, the new tests and fixture, and this document. No schema, data, config or migration change. Before integration no caller invokes the new API: behaviour is unchanged apart from per-statement classification, the read-only check on raw query text, holder statement classification, and outstanding counting of direct writes and possibly-writing sync queries. After integration the kill switch is the default-off purchase path (Begin never called). Durable purchase state is never refunded or reset by rollback.
