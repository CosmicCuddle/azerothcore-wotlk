# Custom modification — optional personal XP award cap

Owner CosmicCuddle. Character Services & Alt Progression, Coordination #61. Core baseline 8f3cb2b254c821d9833a3b3027e498889accece2. Isolated source candidate, no native compilation or deployment approved.

| Field | Record |
|---|---|
| Intended behaviour | Module may reduce (never raise) the global/trial maximum for an XP award. Prevent crossing a personal expansion cap during a multi-level award. |
| Files | ScriptMgr.h, ScriptDefines/PlayerScript.h/.cpp, Entities/Player/Player.cpp under src/server/game/Scripting and src/server/game/Entities. Feature macro COSMIC_PLAYER_XP_AWARD_CAP_API_VERSION 1. |
| Dependency | Paired IP branch feature/alt-progression-reconcile-20261216, optional adapter and IndividualProgression.PersonalXPAwardCap.Enable (default 0). Without a reducing script the previous arithmetic/loop behavior is retained. Full matched recompilation required later; do not mix binaries. |
| Decisions | New hook appended to preserve existing IDs; take minimum across scripts. Reduced-cap path uses wider XP accumulator; no beyond-cap banked XP; veto/zero next-level XP terminates reduced path. These edge-case choices need acceptance. Existing current-level hook behavior remains on unreduced path; reduced path uses actual current level for safety. |
| Risks | XP gain log and rested/RaF consumption currently follow original award, including discarded overflow; parity and client text need review. Existing quest compensation and pet XP hooks unchanged, not proven correct. RaF multiplication/other legacy paths not broadly rewritten. Direct GiveLevel commands and other non-XP level paths not changed. Special-account policy and global 80 activation remain release decisions. |
| Evidence | Eight read-back source checks passed: exact outside-GiveXP equality, trial-before-personal ordering, min dispatch, appended hook ID, effective-stage adapter, config off, old XP hook retained, overflow reset. No executable C++ or runtime tests. |
| Tests | Exact-head native build (when authorized), I07 59/69 oversized awards incl rest/RaF, already-at-cap, trial, bots, excluded/GM, quest 10259, paid pending/confirmed, quest gold/pet XP and log parity, no-level veto, zero threshold, disabled-feature regression. |
| Rollback | Keep IP flag off until acceptance; before merge discard isolated branch only. No DBC/schema/live config changes. Revert matched builds together if needed; never reset character levels or entitlements. |

Current Core persistence read-only verification at baseline: PlayerStorage.cpp SaveToDB(bool,bool) around 7238 queues unacknowledged CommitTransaction(trans); _SavePlayerSettings around 7296 within transaction. CharacterHandler.cpp around 796 loads via unkeyed DelayQueryHolder(holder). PlayerSettings.cpp around 183 saves all settings sources and preserves intentionally skipped malformed ip_paid_expansion row. This reconfirms historical ordering/acknowledgement gates, not proof of durable purchases. No persistence changes in this candidate.
