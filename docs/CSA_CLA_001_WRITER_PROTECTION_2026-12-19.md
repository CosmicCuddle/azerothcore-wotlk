# CSA-CLA-001 — Protected offline payments: character writer protection

DEV-02 (Claude) for Coordination #61. Branch `feature/csa-cla-001-writer-protection` from Core `f4fd618184cfdb1bf046cbfaa065356da9f893db` (latest green DEV-01 tuple: IP `12c4005a`, CS `9b1dbb6f`, PB `7a3d4b71`). Development review only. This change has no NPC caller, no live, stable, config, SQL-migration or production effect, and does not approve or enable sales.

## Problem closed

`TryExclusiveIdleTransactionOnce` excluded only character-pool work that had already been submitted. A write prepared from pre-purchase state and published after the exclusive call returned was accepted. That covers an earlier producer's token-less save, a callback doing read-then-write, a `SaveGoldToDB` or full character save, or an `Enqueue` blocked on the gate. Such a write could overwrite the exact debit, quest markers or settings with stale absolute values. `HasSingleAsyncConnection()` was being used as evidence of exclusion, which it is not.

## Mechanism (character pool only; login and world pools unchanged)

`CharacterWriteFence.h` holds a process-local registry per character GUID, with a **preparation/ownership epoch**:

| Phase | Entered by | Keyed protected writes | Raw character writes | Admission |
|---|---|---|---|---|
| (absent) | never protected | allowed (legacy) | allowed | allowed |
| Protected(op) | `BeginCharacterPurchaseProtection` | refused, GUID quarantined | refused | refused |
| AwaitingSuccessor | `EndCharacterPurchaseProtection` (verified only) | refused, quarantined | refused | refused |
| Open(epoch) | successor `AcquireCharacterWriteToken` | only with token == current epoch | allowed, counted as uncovered | allowed |
| Quarantined | uncertain step, or a refused keyed write | refused | refused if uncertain, else allowed and counted | refused |

* Begin advances the epoch under the same gate as publication. Every token issued earlier is stale from that instant, before reservation, so an old producer is refused whether it publishes before or after the successor is admitted.
* Purchase effects run only through `TryAuthorizedPurchaseStepOnce(guid, op, Reserve|SettleDebit|Cancel, ...)`. The GUID must be Protected by the same operation and the sequence must be legal: Reserve once, then exactly one verified SettleDebit or Cancel. The pool must be idle, and the outcome is recorded before the gate is released. There is no generic bypass. The legacy `TryExclusiveIdleTransactionOnce` returns Busy while any protection is unresolved.
* An uncertain outcome at any step, including Reserve, quarantines the GUID without assuming a reservation row exists. No further step is authorised in this process. Recovery is the durable journal plus restart recovery. Quarantine is never lifted by timeout, by a missing row or by a late report.
* Refusal is whole-operation. Nothing in a refused transaction is published, partly applied or retried. Future-returning APIs (`AsyncCommitTransaction`, `AsyncCommitTransactionOnce`, `AsyncCommitCharacterTransaction`) return false. Void APIs (`CommitTransaction`, `Execute`, `DirectExecute`, `DirectCommitTransaction`) can only log `sql.sql` errors. In both cases the character is quarantined, because its write was lost and must be reconciled.
* Direct (synchronous) writes are now checked under the gate and counted as outstanding until finished, so an exclusive step cannot overlap one that is waiting for a connection.

### Protected statement set v1 (`DatabaseWorkerPool.cpp`)

| Statement | GUID parameter | What it writes |
|---|---|---|
| `CHAR_INS_CHARACTER`, `CHAR_UPD_CHARACTER` | first, last | full row including money |
| `CHAR_UDP_CHAR_MONEY`, `CHAR_UDP_CHAR_MONEY_ACCUMULATIVE` | 1, 1 | absolute and additive money. Additive is deliberately **not** exempt: it changes the debited balance between preimage and debit |
| `CHAR_UPD_DELETE_INFO`, `CHAR_UDP_RESTORE_DELETE_INFO`, `CHAR_DEL_CHARACTER` | 0, 2, 0 | ownership and deletion |
| `CHAR_INS/DEL/UPD_CHAR_QUESTSTATUS_REWARDED*` (6 statements) | per statement | rewarded quest markers, including faction-change rewrites |
| `CHAR_REP_CHAR_SETTINGS`, `CHAR_DEL_CHAR_SETTINGS` | 0 | character settings (paid canonical state) |

The following were reviewed and deliberately not classified, because they do not write the protected columns or tables: mail (money stays in `mail` until the owning Player takes it, then reaches `characters.money` via a protected save), inventory and items, honour and arena points, position, `at_login`, level and XP, taxi, titles, and online flags. Global statements without a GUID (for example `CHAR_UPD_ALL_AT_LOGIN_FLAGS` and `CHAR_UPD_ALL_HONOR_POINTS`) do not touch protected columns. Raw SQL is never attributed to a character.

## Interface contract

```cpp
// DatabaseWorkerPool<CharacterDatabaseConnection>; other pools: Unavailable/false
Fence::BeginResult   BeginCharacterPurchaseProtection(uint32 guid, uint64 operationId);
PurchaseStepResult   TryAuthorizedPurchaseStepOnce(uint32 guid, uint64 operationId, Fence::Step step,
                         std::string_view precondition, SQLTransaction const& rawDml, std::string_view committedProof);
                     // NotAuthorized | Unavailable | Busy | PreconditionRejected | VerifiedCommit | Uncertain
Fence::EndResult     EndCharacterPurchaseProtection(uint32 guid, uint64 operationId);
                     // AwaitingSuccessor | NotProtected | WrongOperation | Quarantined | ReservationUnresolved
Fence::Acquire       AcquireCharacterWriteToken(uint32 guid);   // Unmanaged | SuccessorAdmitted | Open | Protected | Quarantined
bool                 BlocksCharacterAdmission(uint32 guid) const;
CharacterWriteDiagnostics DescribeCharacterWriteDiagnostics() const;   // diagnostics, never attestation
void                 CommitCharacterTransaction(SQLTransaction, std::vector<Token> const&);
TransactionCallback  AsyncCommitCharacterTransaction(SQLTransaction, std::vector<Token> const&);
```

`MayLoadWithoutPendingPurchase` (CharacterPurchaseAdmissionGuard.h) now also refuses when `BlocksCharacterAdmission(guid)` is true, on every existing load path.

## Integration notes for DEV-01 (shared files, not edited here)

1. **WorldSession.cpp:1768 and 1798.** Remove `CharacterDatabase.HasSingleAsyncConnection()` as an eligibility condition. Exclusion no longer depends on the async thread count. Do not substitute `DescribeCharacterWriteDiagnostics()`, which is diagnostic only.
2. **WorldSession.cpp:1874 (`Ready`).** Immediately after the final-save and offline acknowledgements are verified, and before any delivery, call `BeginCharacterPurchaseProtection(request.guid, request.operation)`. On any result other than `Protected`, refuse without debit. Do **not** call it before the logout final save, which would be refused.
3. **Delivery callback (`deliver(*this, ...)`, :1898; IP manager).** Replace reservation, settlement and cancellation calls to `TryExclusiveIdleTransactionOnce` with `TryAuthorizedPurchaseStepOnce(guid, op, Reserve / SettleDebit / Cancel, ...)` using the same exact raw DML, preconditions and proofs. Map the results this way:
   - `Uncertain` → `ControlledRelogDelivery::Uncertain`. This is the existing quarantine and kick.
   - `Busy` → retained or not-submitted, with no retry loop inside the callback.
   - Verified settle or cancel → call `EndCharacterPurchaseProtection`.
   - Abandon before any committed reservation → End is also allowed.
4. **Successor load (CharacterHandler.cpp:930 and every holder admission).** Call `AcquireCharacterWriteToken(guid)` **before** the login holder reads state, then keep the token on the Player for its lifetime. Without it, the managed character's load is refused at `MayLoadWithoutPendingPurchase`.
5. **Token binding (required before enabling sales).** Every producer of protected state for a character that has been purchase-protected in this process must publish through `CommitCharacterTransaction` or `AsyncCommitCharacterTransaction` with the Player's token. Known sites:
   - `Player::SaveToDB` and `SaveInventoryAndGoldToDB`
   - `SaveGoldToDB` callers (Guild.cpp:1727 and 1782, MailHandler.cpp:675, PlayerUpdates.cpp:2740)
   - Quest-reward marker saves
   - PlayerSettings
   - Character deletion and restore, and faction change
   - The cs_quest GM additive money command

   Untokened protected writes to such a character are refused and quarantine it, which is fail-closed and not silent. Unmanaged characters are unaffected.
6. **Existing managed dispatcher (`OrderedCharacterTransactionDispatcher`).** It publishes through `AsyncCommitTransactionOnce`, which is now fence-checked. Raw elements are refused while any purchase is unresolved, so it should not schedule raw character writes in that window.

## Proposed test registration (DEV-01 owns CMakeLists and the manifest)

```cmake
# standalone, no database: add to the existing non-database foreach list
alt_progression_test(alt_character_write_fence "${CMAKE_CURRENT_LIST_DIR}/character_write_fence.cpp" FALSE)
# disposable MySQL (database target):
alt_progression_test(alt_character_write_fence_harness "${CMAKE_CURRENT_LIST_DIR}/character_write_fence_harness.cpp" TRUE)
target_include_directories(alt_character_write_fence_harness PRIVATE "${CMAKE_SOURCE_DIR}/src/server/database/Database")
```

Fixture: load `tests/character_services/character_write_fence_fixture.sql` into the fresh `ip_paid_harness` after the Core characters schema. It uses its own table `harness_fence_reservation` and GUIDs 2201–2206, with no overlap with existing fixtures. Run the harness once normally, then once with argument `restart` as a new process.

## Test evidence (isolated, local, 2026-12-19)

The environment was a Linux container with disposable MySQL 8.0.46 on 127.0.0.1, a fresh `ip_paid_harness` holding the Core base characters schema, and a least-privilege `harness` account. Nothing ran against a native worldserver, and no CI was triggered.

| Check | Result |
|---|---|
| `database` library build (GCC 13.3, CI-equivalent configure flags, NOPCH, Release) | built, 0 warnings |
| `DatabaseWorkerPool.cpp` compile with clang 18.1.3 `-Wall -Wextra` | 0 warnings or errors in changed files |
| `character_write_fence.cpp` standalone: GCC and clang `-Wall -Wextra -Werror`, and GCC ThreadSanitizer | all 15 groups pass; TSan clean, including a 50-round publication-versus-Begin race |
| `character_write_fence_harness` run 1 | 40/40 PASS |
| `character_write_fence_harness restart` (new process) | 3/3 PASS |
| Harness repeated 3 times on a fresh fixture | stable, 0 failures |

The harness covers:
- legacy behaviour for unmanaged characters
- stale prepared writes on the async, void and direct paths
- authorised step sequence and operation key
- raw writes and the legacy exclusive path refused while a purchase is unresolved
- exact single debit, with repeated debit not authorised
- End refused while a reservation is committed but unresolved
- successor token admission, and an old producer refused after admission
- contention returning Busy, then a verified cancel
- a mixed transaction refused whole, and additive money not exempt
- an uncertain reservation retained with no blind cancel, and raw writes refused while the outcome is unknown
- diagnostics counters
- restart: the fence starts empty and the uncertain reservation is retained durably with no automatic charge or refund

The uncertain case is simulated with an unverifiable proof. Real BEGIN/COMMIT/network fault injection was not performed.

## Unresolved coverage and limitations (sales must stay OFF)

* **External writers are not proven.** Required deployment preconditions:
  - exactly one worldserver process per character database
  - no web, GM tool, SOAP-from-another-process, out-of-process bot, cron or manual SQL writer on `characters`, `character_queststatus_rewarded`, `character_settings` or the IP purchase tables while sales are enabled

  Code cannot verify this. A DB-level guard (trigger or permissions) would be an owner decision, and none is included.
* **Raw SQL is uncovered once a character is Open again.** Raw writes are refused while any purchase is unresolved, but cannot be attributed afterwards. A raw producer that captured pre-purchase state and publishes after successor admission is not detected. It is counted in `rawWritesWhileManaged`. Known raw character writers, such as the Playerbots `HireAction` account update and module SQL, must be classified or moved to tokened prepared statements before activation.
* **Availability cost.** While any purchase is unresolved, all raw character writes server-wide are refused (logged). Untokened protected writes to a managed character quarantine it. This is fail-closed and needs the token integration in note 5 before use.
* **Process-local state.** A restart discards the fence. Durable uncertainty is held only by the purchase journal and startup recovery. In-process quarantine cannot be lifted without a restart, after operator reconciliation.
* `Query()` used for writes, and writes on other pools, are outside the classification.
* Not compiled or run here: worldserver, game, IP or Services code; native gameplay; real network or commit fault injection; MySQL 8.4.

## Rollback

Revert the branch commits. They only touch `DatabaseWorkerPool.cpp/.h`, `CharacterPurchaseAdmissionGuard.h`, the new `CharacterWriteFence.h`, the new tests and fixture, and this document. There is no schema, data, config or migration change. Before integration, no caller invokes Begin, so runtime behaviour is unchanged apart from the per-statement classification check and the outstanding counting of direct writes. After integration, the operational kill switch is to leave the purchase path default-off, so Begin is never called. Purchase state already recorded stays in the durable journal and is never refunded or reset by rollback.
