# Original repair no-debit fence — isolated candidate
CosmicCuddle / DEV-01 / 26 December 2026. Coordination #91. No new terminal resolution number, journal update, migration, runtime integration or release.

## Scope
Frozen validation remains cb249d33; follow-up historical-recovery only. A live quote proof can fail after the original reservation was created. Historical identity alone is not no-debit proof. The new private builder uses the original canonical owner revision as the point of competition with the existing debit. The unchanged online money and exact equipped-item preimage, exact stored intent/quote/open journal, no competing IP purchase, and no receipt/reconciliation/terminal evidence are mandatory. The live profile is deliberately not required. If the original effect committed, it has already consumed the original revision and the fence fails. If the fence wins, the original effect CAS can no longer succeed. Revision advancement and immutable fence evidence are atomic; a zero-row CAS, duplicate evidence, failed postcheck or SQL error must roll back. No balance, item, existing receipt, or journal mutation. The original open journal and coordinator hold remain. A changed money/item/owner image is outside this first proof.

## Important limits
- This is a durable exclusion step, not an actual cancellation/terminal outcome. The existing Challenge schema permits open 0 / staff 1–3; fixture 4 is positive payment only. Do not choose another code or release on this evidence. A staff outcome may race; no staff CAS is performed here and a subsequent changed journal invalidates the open proof. Jointly design the terminal CAS and immutable evidence reference before any release.
- The builder cannot establish complete writer exclusion, attachment liveness, prior queue drain, real local preimage, mandatory death ordering, positive original acknowledgement, restart reconstruction or the original lane's authority. The future coordinator must establish these, keep the original hold, and reconcile the new revision without applying a second debit. All ambiguous commits remain held; do not retry.
- Existing frozen validation and hosted-only guard/runner are untouched. New schema is not loaded and the candidate is not called from existing harness paths. No compile or SQL test result claimed.

## Required first isolated test matrix
Use strict InnoDB, existing schema plus the separately loaded no-debit table; unique test identities, independent money/item/journal snapshots and two workers. Do not use a production connection. Access the private builder solely via fixture friend in a reviewed test path.
1. Reservation + unchanged preimage + live profile: original owner r -> r+1, exactly one fence, no debit, journal still open; replay fails.
2. Stale live profile with identical historical quote and preimage: same fence result; changed stored quote/request/generation/epoch/attempt, item/money or competing IP hold: no fence, no revision change.
3. Actual canonical debit wins: old fence CAS fails; one original receipt, original money/durability effect, no fence.
4. Fence wins: actual canonical effect CAS fails, no receipt or debit. Run simultaneous two-worker cases with observed row contention, in both orders; assert exactly one original revision winner.
5. Inject late failure after revision CAS/evidence insertion, assert entire rollback. Wrong/missing schema, stale revision, duplicate evidence, disconnected acknowledgement: retain original hold, no automatic retry/release.
6. Human terminal before/while/after fence: never overwrite reviewer; original open proof must refuse once terminal observed. Existing outcomes 1–4 and unrelated rows unchanged.
7. Fresh process readback of exact fenced revision and evidence; changed image/owner/open state invalidates proof. Admission remains blocked. Terminal no-debit, local death/save reconciliation and gameplay are separate later gates.
