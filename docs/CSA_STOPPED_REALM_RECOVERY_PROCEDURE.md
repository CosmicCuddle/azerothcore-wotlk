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
