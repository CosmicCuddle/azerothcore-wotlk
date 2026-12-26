# Checkpoint 320: no-debit coordinator regression candidate
CosmicCuddle / DEV-01 / 26 December 2026. Follow-up branch only. Frozen validation cb249d33 passed separately; no new hosted run authorized or started.

The existing hosted-only native harness now accepts a separate future --no-debit-fence mode; all repository, environment, ref, connection and existing route checks remain unchanged. Load the original complete disposable schema including reconciliation/terminal, then repair_no_debit_fence_fixture.sql and repair_no_debit_fence_cases.sql into a fresh isolated fixture. No existing runner calls the mode. Do not spoof guards, run on production, or change the accepted control branch. Later authorized test must check independent full item/inventory/money/owner/journal snapshots and unchanged unrelated rows as well as harness asserts.

Five synthetic cases:
- 1201: drain original reservation while coordinator is not pumped, verify durable historical identity, mutate live profile, pump original acknowledgement/readback, verify Blocked historical identity and refusal of stale effect. Fence original revision without requiring stale live pricing.
- 1202: sticky interruption explicitly refuses original effect publication, then original-lane fence, exact held proof and stale original effect refusal.
- 1203: canonical effect acknowledged and proved; fence rejected, original receipt and gold/durability preserved.
- 1204: legitimate separate persisted gold drift simulated; exact preimage CAS refuses; original revision and changed gold preserved.
- 1205: stale pool idle stamp refuses debit conservatively as missing acknowledgement, original hold retained, no fence continuation. This deliberately preserves the scope identified by DEV-02 8092193265; no reclassification of unknown outcomes.

All cases retain original operation/lease; no terminal or release. Positive fence uses one commit + one independent readback. Negative identity/attestation checks and replay refusal. No code compiled or SQL executed for this new mode. Actual two-worker fence/effect/staff contention, late rollback injection, restart and native producer/owner reconciliation are separate required gates.
