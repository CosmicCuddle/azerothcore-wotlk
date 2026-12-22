# Character Services — stopped-realm purchase recovery
Owner: CosmicCuddle. Coordination #61. Candidate procedure; no production execution authorized.

## Scope and tested baseline
Core 987fdfa9685ca72059d32fd9efb04df894f9e92c, IP 6a60f6789685ade7b7aade2ee9ea06efe58387d9. Hosted workflow 50532375994 passed the prior-process fixture in `bound_login_snapshot_harness.cpp`, independently of actual server processes. The fixture uses synthetic records and a disposable schema. It is not a production command, crash test or proof of exclusive access on a real realm. Never repurpose the fixture binary on real characters.

## Before any future authorized incident recovery
1. Keep new purchases disabled and preserve retained operation records. Obtain explicit owner approval for the incident and intended disposition. Record exact deployed Core/IP/Services/Playerbots/Naxxramas revisions and schema versions; stop if they do not match the reviewed recovery contract.
2. Stop all worldserver instances and any other character database writers, including modules running in separate processes, administration/import tools and scheduled jobs. Prevent automatic restart and new connections from writers. Verify exclusive access at the database level; an empty local queue is insufficient. Never execute recovery concurrently with live sessions.
3. Take a consistent backup of the affected database set including all purchase journal, active slot, resolution, reference, provenance, settings and character data, plus relevant account and module state. Verify restore into isolation and preserve incident evidence. Do not publish credentials or player details to coordination.
4. In a separately reviewed offline recovery tool, identify the exact buyer GUID, original account and immutable operation ID. Inspect retained state with `IndividualProgressionProtectedPurchase::InspectRetained`. If identity, ownership, schema, preimage, postimage or proof is incomplete or contradictory, leave the hold intact. Do not infer success from absent rows or a balance alone.

## Permitted disposition contract
| Exact inspection state | Candidate action |
|---|---|
| UnpaidReservation | Cancel exact unchanged preimage; no debit. |
| CommittedEffect | Finalize existing committed effect; no additional payment or grant. |
| PaidRetained | Release exact verified paid hold; preserve receipt and resolution. |
| CancelledRetained | Release exact verified cancelled hold; preserve cancellation. |
| Unverified | No mutation; retain hold and investigate. |

Use `BuildStoppedRealmDisposition(guid,account,operation,expectedState)` only after independent inspection and approval of that exact operation. It rebuilds the immutable plan and checks the requested state; it does not authorize execution. The fixture demonstrates `TryExclusiveIdleTransactionOnce` with exact precondition and positive postcondition. A future separately authorized executor must repeat those checks under exclusive access and use a single attempt. Never invoke Deliver, recreate a quote, retry an uncertain debit, manually clear the active row, or refund by assumption.

## Result handling
- VerifiedCommit: independently verify exact positive terminal proof, expected gold, markers, receipt/provenance and ownership, with no unexpected changes. Confirm admission against the retained hold guard. Record outcome privately.
- Busy, Unavailable or PreconditionRejected: no clearance. Stop and investigate exact evidence and connection state; do not turn a rejection into a fresh purchase.
- Uncertain, exception, lost acknowledgement or contradictory postimage: stop. Keep realm stopped and preserve all records. Reinspect read-only from a fresh trusted connection; no repeated mutation without a new explicit owner decision.
- Restore is not an automatic refund or selective SQL reversal. If restoration is required, assess unrelated changes across the consistent backup set and obtain explicit owner approval before restoring. Preserve the pre-restore incident copy.

## Reopening the realm
Require exact incident disposition, verified backups, compatible deployed revisions, reviewed writer exclusivity and owner authorization to resume. Unresolved characters must remain blocked; do not bypass admission checks or turn on paid offers. A restart alone never clears uncertain operations. Normal login and gameplay must be verified separately.

## Release gate
The prior-process disposable acceptance is complete for four exact cases and an inconsistent negative case. Two further isolated requirements have been verified:

- Core `7281a426c5296be2c81c03fe1d3a3551ab6085ec`, workflow [50541313448](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50541313448): fixture-only standalone recovery command compiles and executes, checks exact operation/account/state, read-only inspection, unpaid cancellation without another debit, replay refusal and independent postimage. Current matched runtime regression [50545238352](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50545238352) retained these passes. The fixture command is not an installed production operator executor.
- Core `fa4e3035b337ca375c96b68f1c444d0e3b7f1b33`, Naxxramas Core `78105b65a8e615141b7a1ac739b6cb514162a72d`, workflow [50547165408](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50547165408): deterministic synthetic backup and restore into a separate empty MySQL schema, all 21 candidate tables plus four base character tables. Exact dump bytes, table engines, held unpaid and paid history, gold, reference, settings and independent authority records preserved; altered clone detected, original source unchanged.

Remaining operational release gates: reviewed and authenticated production operator executor (not the synthetic executable), confirmed writer exclusion and controlled offline maintenance, a consistent full affected database-set backup including account/world/module dependencies, independently verified isolated restore using the actual deployed schema and server version, and explicit owner authorization for the specific recovery and reopening. The synthetic rehearsal is not a backup of the live realm, cross-database consistency proof or authorization for SQL changes. No change to runtime startup behavior, schema, purchase policy or production configuration in this document.


## Forward-trust and retained intent recovery supplement (2026-12-20)

### Verified isolated evidence
- Core `eb0024e53873fb8e594d0f45a8e188b80910e69c`, workflow [50689586712](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50689586712): exact uncredited started allocation abort, terminal audited intent, rollback and no retry/authority.
- Core `e6924eafd68094d06aee595b8c43e567a7eb868d`, IP `a5a7e75892f896be00b8cc22c047762d07be7e09`, workflow [50692361753](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50692361753): exact already committed settlement disposition after failed original finalization, drift refusal, no replay, prior safeguards.
- Naxx `3ce4f4c8392c351fd796892527e28bd6f12187bd`, workflow [50692961759](https://github.com/CosmicCuddle/azerothcore-wotlk/actions/runs/50692961759): exact 27-table fresh review schema, constraints and partial collision refusal. Not an updater migration or upgrade of an existing installation.

### Incident decision matrix (candidate contracts, NOT executable instructions)
| Retained record / observation | Narrow reviewed candidate disposition |
|---|---|
| Allocation state 0, exact sole started/uncredited pair, no settlement/event, original owner/generation, audited suspended realm and character | `BuildAllocationRecoveryAbort` can construct an atomic invalidation of the exact attempt and occurrence plus state-2 audited retained intent. No credit, no retry in same generation. |
| Allocation state 0, no matching occurrence or malformed/conflicting/credited/transferred pair | Preserve pending state. No absence-based clearance, no inferred noncommit. |
| Settlement state 0, exact already committed effect with matching original payload, unchanged original account/generation/current head and source/marker/event, audited suspended realm and character | `BuildSettlementRecoveryConfirmed` can construct a single audited state-2 update of the original intent only. No acknowledgement reconstruction, reward replay or gold changes. |
| Settlement state 0, missing/partial/credited-only/changed/revoked/advanced evidence or transfer | Preserve pending state. No reexecution or automatic clearance. |
| State 1 | Original acknowledged effect; preserve record. |
| State 2 | Independently audited terminal disposition; preserve original payload, original IDs, audit and timestamp. Never relabel as original acknowledgement. |

The allocation/settlement builders in `AltProgressionSettlementRecoveryRead.h` are typed SQL-plan candidates, **not an operator application**. No live executor or activation contract exists. Read-only inspection is not evidence of exclusive access, legitimate natural acquisition or an approved disposition. Do not copy fixture commands or raw builders into production.

### Required operator sequence before any future approved execution
1. Freeze sales, earned certification and external writers before intervention. Stop all realm instances and jobs, deny new writer connections, verify actual database access and restart controls. Record incident ID, exact installed binary/source/module/schema tuple and owner approval. If any writer or affected scope is unknown, stop; use realm-wide suspension before any authorized intervention, not an improvised scope override.
2. Preserve a consistent, restorable backup of the full affected database set, source/config/binary and external allocation-domain registry; preserve a second incident copy before recovery or restore. Verify checksums and isolated restore against actual installed versions. Never publish account or connection details. The runtime user must not have DELETE on retained intent tables. Review grants, triggers, scheduled jobs and all custom modules.
3. Independently inspect exact retained purchase/intent identities, original and current owners, all domains and correlated occurrence/attempt/generation/event/head rows. Inspect original binary payloads privately and compare exact decoded bytes. Verify suspended realm/character snapshots, no online characters or active purchase for the two narrow intent candidates, and unchanged owner. Missing/incomplete inventory, collision, contradictory or unsupported outcome: no mutation.
4. Obtain owner approval for the specific audited disposition and separately reviewed authenticated offline executor. Repeat exact predicates inside one protected transaction, require positive terminal proof, and preserve the original retained evidence. Unknown acknowledgement, exception or changed postimage: stop, do not repeat or clear; obtain new approval after independent read-only inspection. The two tested cases do not authorize any other case.
5. For restore: keep certification and paid offers disabled; do not reuse an allocation domain from a restored database. Verify the separately maintained non-reused domain registry and reserve the next domain outside the restored DB before a reviewed rotation. Existing rotation refuses pending intents, unresolved occurrences/attempts, active purchases or online players. No auto-rotation or automatic resume.
6. Reconcile all retained purchases/allocations/settlements and verify independent evidence and unrelated characters. Suspended/drained is not authority to activate. Reopening requires owner review, verified actual installation and gameplay acceptance, and separately approved activation policy. Unresolved cases remain blocked. Never bypass hold guards, drop journals, selectively restore gold or regrant rewards.

### Remaining release requirements
The updated synthetic backup runner targets the exact 27-table package plus four base tables (31 total). It preserves pending, acknowledged and independently audited intent records, old-domain and original/current-account evidence, and exact binary bytes; negative clone changes are detected without mutating source. Its new run is not yet verified. It does not replace an operational full consistent database-set restore rehearsal, non-reused external domain registry, operator tool/authentication, production grants validation or actual combined server/gameplay acceptance. No production recovery, migration or deployment is approved.
