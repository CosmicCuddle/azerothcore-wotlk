# PB59 #213 boundary negative controls on a disposable MySQL (test-only, owner-approved)

CS01 asked for an independent review of Codex's restricted recovery boundary design, and for disposable-MySQL
negative-control fixtures (#80 7445056183). The fixtures cover root isolation, replay, wrong identity, missing or
uncertain witness, and effective grants. They separate failures that can be demonstrated today from tests that need
the future interface.

**Pin.** This branch is a child of [Core #213](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/213)
`6e13d0300891f36f9ae131ae4414f12760264370`, a design-only change. #212's harness (`d510f823`) is merged in, and its
144-case readback evidence is not repeated. Nothing under `src/` differs from #213.

**Fixture-only evidence.** Every journal, marker, child, root and approval here is fixture-only. No production
database, grant, SQL or activation was touched. The probe principal in `effective_grants_and_lock_privileges` is
created and dropped on the disposable server. Its password is random and is not written anywhere.

## What the five new cases demonstrate today

Each `DEFECT_` case **passes while the weakness is present**. It shows a principal using its own database login
directly, outside the entry point it is meant to reach the tables through. Under a boundary that implements #213, each
one must refuse instead. The "Expected under the boundary" column says how.

| Case | What a principal does with its own login | Result today | Expected under the boundary |
|---|---|---|---|
| `DEFECT_operator_raw_marker_clears` | The operator inserts a marker row with approval A's values. Record never runs, so approval A is never read or consumed. | The row is indistinguishable from Record's. `ClearMySqlRestartGrant` then **clears durably**: the root is cleared and its keys are released. | The operator login has no marker INSERT. Clearance also refuses a marker that has no intent or witness. |
| (same case) | The operator inserts a marker naming a different operator (rolled back). | Accepted: `operator_id` is free text. | The recorder writes the attested principal, and a caller cannot name it. |
| `DEFECT_writer_raw_child_clears_legacy` | The writer inserts a recovery child (kind 2) and its three members under the restart-granted root. It does not allocate a generation. The world principal gets 1142 for the same statement. | The child is byte-identical to the exact Writer's. The legacy #197 `VerifiedRecovered` route then **clears durably**, while both restart grants are still in inventory. | The child needs independent provenance. The legacy route refuses a root with a grant set or marker. |
| `legacy_child_claimed_but_absent_refused` | Control: the same legacy request without the forged rows. | **Unconfirmed**. Root and keys stay held. | Unchanged. |
| `DEFECT_clearer_releases_other_root` | The clearer updates the audit columns of a second root (owner 600) and deletes its two keys, then commits. No request names that root, and no approval is consumed. | Root 2 is **cleared and released**, with `resolved_by` set to the clearer. Root 1, the inventory and the approvals are unchanged. | The clearance identity's credentials cannot be used outside the boundary, or a definer procedure releases only the root the request names. |
| `effective_grants_and_lock_privileges` | Each of the writer, operator and clearer runs `LOCK TABLES pb59_custody_store WRITE`. | **All three succeed**. While the lock is held, another session's `FOR UPDATE` on the store waits and fails with 1205. | Callers have no LOCK TABLES. Only the boundary takes the store gate. |

`effective_grants_and_lock_privileges` also records the following:
- the effective grants of every principal, from `SHOW GRANTS … USING <role>`;
- `mandatory_roles` is empty and `activate_all_roles_on_login` is OFF;
- there are no triggers, routines or events in either schema;
- the locking-read privilege rule on MySQL 8.0.46, checked against a SELECT-only probe principal:

| Probe privileges | `SELECT` | `FOR SHARE` | `FOR UPDATE` |
|---|---|---|---|
| SELECT | ok | **ok** | 1142 |
| SELECT + `UPDATE (last_generation)` | ok | ok | **ok** |
| SELECT + schema LOCK TABLES | ok | ok | ok |

With LOCK TABLES revoked, the operator's `FOR UPDATE` on `pb59_custody_grant_write_set` and the clearer's
`FOR UPDATE` on `pb59_custody_member` both fail with 1142. Both principals hold only SELECT on those tables. Their
`FOR SHARE` reads still succeed. The revoke is restored at once. So LOCK TABLES is what the current marker and
clearance reads depend on, and LOCK TABLES is also what lets each role hold the store gate.

Last, the writer's journal SELECT has no row predicate, so it can read every root's journal.

## Review of #213 (`6e13d030`)

The design has the right shape: independent intent and witness, a trusted root-scoped release, distinct one-use
approvals, and fencing and attestation of the lifecycle. The fixtures above demonstrate every current defect it names,
and two it does not. The findings below are about gaps that would let a future implementation pass review while still
being forgeable.

**R1 (High): the legacy verified-recovered child has no provenance requirement.** The table's "Legacy verified
recovered" row asks for an exact linked child, a receipt and a save sequence. The design requires an intent and a
witness only for the restart path. The child's evidence lives only in custody rows, and the custody writer login
holds INSERT on `pb59_custody_attempt` and `pb59_custody_member` for any root. `DEFECT_writer_raw_child_clears_legacy`
uses that INSERT to release a restart-granted root through the legacy route. The design needs one of two things:
- an independent witness for the child too; or
- a legacy route that refuses any root that has a grant set, journal or marker, plus a child writer separated from the
  materialization writer.

The permission table does not list the custody root and child writer as its own identity.

**R2 (High): the marker recorder must be a separate credential, not just "through the reviewed boundary".** Today the
operator role's table-wide marker INSERT is enough to clear, as `DEFECT_operator_raw_marker_clears` shows. #213's
requirement that clearance also check the intent and witness would stop this particular path. Even so, the matrix
should say that the operator or automated caller has no marker INSERT at all, and that `operator_id` is set by the
boundary from the attested principal.

**R3 (Medium): the store gate and locking-read privileges, now with evidence.** On 8.0.46, `FOR SHARE` needs only
SELECT. `FOR UPDATE` needs SELECT plus DELETE, LOCK TABLES or UPDATE, and a column-level UPDATE is enough.

LOCK TABLES is schema-wide. It lets every role that holds it take `LOCK TABLES … WRITE` on the store, which stalls all
custody work until that session ends (a denial of service, demonstrated). Two options follow:
- Proof reads of rows that are immutable or protected under the gate can use `FOR SHARE` and drop LOCK TABLES.
- The exclusive gate can be a dedicated store column that nothing treats as evidence. Grant `UPDATE (<that column>)`
  to the boundary identity alone. That gives the boundary an exclusive lock without UPDATE on the epoch or generation.
  This is one answer to the design's open "least-privilege way to acquire an exclusive lock on that gate".

Both options must be re-run on 8.4, which needs approval.

**R4 (Medium): the "configured authoritative database timeline" in the witness is undefined.** Candidates are
`server_uuid`, a GTID set, the restore epoch, or a provisioned timeline id. Which one it is decides whether restore or
failover invalidates old witnesses. Name it, and say how a promoted replica and a restored backup each differ from it.

**R5 (Medium): a lost witness is a permanent hold, with no disposition.** "Retains custody" plus "needs its own review"
means a crash between commit and witness publication leaves the root held forever. Define at least the disposition:
- whether a later verified-absent clearance of the grants is allowed;
- or whether such a root may only ever be reconciled manually, under its own approval purpose.

**R6 (Low): the writer's journal SELECT is column-scoped but not row-scoped.** The writer can read every root's
payloads, as `writer_reads_journal_without_row_predicate_CHARACTERIZATION` shows. The matrix says "Journal
evidence-column SELECT"; state whether cross-root reads are acceptable.

**R7 (Low): "fenced and conclusively finished" needs a mechanism.** The status reader's "Still held" outcome depends on
it. Name the fence: a lease id in PROCESSLIST, a killed connection with a confirmed thread end, or an executor
generation. Also say how the reader proves the fence when it is a separate identity.

**R8 (Low): the legacy entry point has no #208-style session attestation.** The design says every legacy entry point
must use the same boundary. Today `WholeInventoryClearance` runs on any session its caller hands it. The fixture runs
it as root, because the harness's legacy operator has no separate principal yet. Add a legacy-principal case once the
boundary exists.

## Future interface tests (need Codex's candidate interface; not runnable today)

Each needs an intent, witness, approval or status API that does not exist yet. The expected outcome is under the
boundary. "Existing coverage" names today's cases that already exercise the same fault against the current adapter.

| Fault | Expected under the boundary | Existing coverage (#209–#212) |
|---|---|---|
| Valid journal and marker, **no witness** | Marker and clearance both refuse; root held; approval spent | `writer_forged_journal_clears` (clears today; DEFECT once the witness exists) |
| Witness published **uncertainly** (ack lost) | Status reader: conflicting/unknown; hold; no retry | `grant_ack_lost_*`, `marker_ack_lost_*`, `clear_ack_lost_*` |
| Witness for **another root**, **epoch** or **timeline** | Refuse; approval spent | `digest_replayed_from_other_root`, `digest_replayed_from_other_epoch` |
| Witness with **wrong purpose** (intent used as witness, or the reverse) | Refuse | — |
| Witness from an **untrusted issuer** or key version | Refuse | — |
| Intent **expired** at claim, or claimed **twice** | Second claim refused; no write | `concurrent_markers_one_records` (approval race only) |
| Approval **replayed** or **already spent** | Refuse before any proof | `clear_marker_approval_replayed`, `clear_approval_already_consumed`, `approval_already_consumed`, `clear_same_approval_as_marker` |
| Approval for **another root** in the same request | Refuse; nothing outside the named root changes | `DEFECT_clearer_releases_other_root` (raw form) |
| **Wrong actor**: wrong principal, role or account on the lease | Refuse | `session_wrong_principal`, `session_other_principal_expected`, `session_other_role_expected`, `clear_by_marker_principal` |
| Session **drift** before commit | Unconfirmed; lease closed | every `*_drift_before_commit` case |
| **Legacy child** present on a restart root | Refuse | `clear_child_attempt_present`, `marker_child_attempt_by_writer` |
| Forged child through the **legacy** route | Refuse | `DEFECT_writer_raw_child_clears_legacy` |
| Raw marker INSERT by the operator | Denied (1142) | `DEFECT_operator_raw_marker_clears` |
| Status reader: **durable success**, **still held**, **conflicting/unknown** | The three outcomes in the design | `clear_ack_lost_applied` / `_not_applied` give the database states |
| **Gateway** vs **definer procedure** | The same negative suite against both | — |
| Effective grants after provisioning | Matches the reviewed manifest; no LOCK TABLES on callers | `effective_grants_and_lock_privileges` |

For each future test, Codex's candidate needs to give exact interfaces and pins:
- the intent, witness and approval record layouts;
- the boundary entry point's C++ or SQL signature;
- the status reader's result type;
- the grant manifest.

Each test then becomes an executable case here, on its own test-only branch, without touching production code.

## Codex's candidate interface: #216 and #217

Codex has since given the candidate interface:
- [Core #216](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/216) `b9e585304f7c4ddb418d4e4221c7802d328a1bd2`
  adds the pure policy `RecoveryProof::MatchesMaterialization` and `MatchesSpentApproval`;
- [Core #217](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/217) `ab9041e2e1073daceea951eeca52d344a093945f`
  compares the boundary options.

The separate test-only draft [Core #218](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/218) `eb9ada7b`
(branch `claude/core216-proof-policy-gaps-20261205`, child of #216) holds a pure fixture,
`recovery_proof_policy_gaps.cpp`. It has 15 checks, including G4 and G5 below, and passes in debug and NDEBUG.
Beside it, #216's own 119 checks and the debug regression of the other fixtures still pass (5,644
whole-inventory, 4,622 marker and 2,709 restart-clearance checks). Each GAP check passes against #216's exact
header while the gap is present:

| Gap | Input the policy accepts | Same gap end to end here |
|---|---|---|
| G1 | `ClearRecovered` and `ClearUnchanged` need only "no locked marker". The policy has no input for a grant set, a journal or child provenance. | `DEFECT_writer_raw_child_clears_legacy` |
| G2 | `ClearRestart` accepts a locked marker whose `markerApproval` was never issued or spent, and whose `operator_id` is any string. | `DEFECT_operator_raw_marker_clears` |
| G3 | The two functions share no inputs. Each of these passes both functions: a genuine witness for root 13 with an approval and marker for root 14; a marker whose selection digest or seal differs from the witnessed journal; a witness checked against one timeline while the lease attests another. | (composition; no single DB case) |
| G4 | The same receipt matches twice on the same lease. One approval ID matches under three purposes or roots. | (provider's job; see "Replay") |
| G5 | `reviewDigest` is compared only to itself, so one approval matches a different, equally witnessed materialization. | `DEFECT_approval_not_bound_to_expected_inventory` |

A test-only `Composed` function in the fixture adds the missing equalities on data the policy already receives. These
are lease timeline, target, marker root, selection digest and seal. With them it refuses every G3 input and accepts the
genuine one.

On #217:
1. Its claim that the policy "covers … cross-root claims" holds only for each function on its own; G3 is the gap
   between them.
2. Its open item, the "minimal internal privilege" for an exclusive read on a SELECT-only table, now has 8.0.46
   evidence:
   - `FOR SHARE` needs SELECT only;
   - a column-level UPDATE is enough for `FOR UPDATE`;
   - LOCK TABLES is what the current reads rely on, and LOCK TABLES is what gives every role the store gate.
3. Its step 5 for the legacy purposes still has no child provenance (R1).
4. The gateway's table-level DELETE is the capability `DEFECT_clearer_releases_other_root` demonstrates. Isolating
   that credential is the only control on it, so the prototype's acceptance should include this case run with the
   gateway's own login.

## Gateway priorities (CS01 #80 7445324883, #68 7445324052)

CS01 has since chosen the isolated C++ gateway for the prototype. CS01 asked for four things:
- the actual gate privilege matrix;
- spending the approval before BEGIN, versus today's spend after LockStore;
- same-lease, cross-purpose and cross-root replay;
- binding of the full locked journal and expected inventory.

The four cases below run on disposable MySQL and show what holds today. The pure gaps G4 and G5 are on #218.

### The gate privilege matrix (`gate_privilege_matrix_and_candidate_gate`)

Each role's own login runs `SELECT COUNT(*)`, `… FOR SHARE` and `… FOR UPDATE` on every custody table, first with
today's grants and then with the role's LOCK TABLES revoked. LOCK TABLES is restored at once. In the table, `+`
means allowed and `-` means 1142.

| Table | writer now / without | operator now / without | clearer now / without |
|---|---|---|---|
| store | `+++` / `+++` | `+++` / `++-` | `+++` / `++-` |
| attempt | `+++` / `++-` | `+++` / `++-` | `+++` / `+++` |
| member | `+++` / `++-` | `+++` / `++-` | `+++` / `++-` |
| active_owner, active_item | `+++` / `++-` | `+++` / `++-` | `+++` / `+++` |
| grant_set, grant_candidate | `+++` / `++-` | `+++` / `++-` | `+++` / `++-` |
| grant_write_set, grant_write_member | `+++` / `++-` | `+++` / `++-` | `+++` / `++-` |
| restart_marker | `---` / `---` | `+++` / `++-` | `+++` / `++-` |

What the table shows:
- `FOR SHARE` follows SELECT everywhere.
- `FOR UPDATE` works without LOCK TABLES only where the role also holds UPDATE or DELETE:
  - the writer's `UPDATE (last_generation)` on the store;
  - the clearer's audit-column UPDATE on attempt, and its DELETE on the two key tables.
- So every role's current `FOR UPDATE` proof reads on the other tables rely on schema-wide LOCK TABLES. That includes
  the operator's and clearer's LockStore and the writer's root and member locks. LOCK TABLES is also what lets every
  role take the store gate (`effective_grants_and_lock_privileges`).

**Candidate least-privilege gate, tested.** The harness adds a column `pb59_test_gate` to the store on the disposable
schema only. A probe principal then holds SELECT on the store and `UPDATE (pb59_test_gate)` alone. With that:
- it can `FOR UPDATE` the store row;
- it is refused UPDATE of `restore_epoch` (1143) and of `last_generation` (1143);
- it is refused `LOCK TABLES` (1044);
- while it holds the row, the writer's `FOR UPDATE` waits and fails with 1205, and the writer's admission read
  (`FOR SHARE NOWAIT`) fails with 3572.

So an exclusive gate does not need epoch or generation mutation, or LOCK TABLES. Proof reads under the gate can use
`FOR SHARE`, except on rows the boundary itself then changes (root audit, keys), where it already holds the
mutation grant. 8.4 is not run.

### The approval is spent under the store gate (`DEFECT_approval_spent_under_store_gate`)

Both exact sources were probed at the moment they read the approval, just before spending it: the marker's
`ReadAuthenticatedRestartReview` and the clearance's `ReadAuthenticatedRestartClearance`. At that moment:
- `performance_schema.data_locks` shows the lease's exclusive record lock on `pb59_custody_store` (`held=1`);
- a writer's `FOR UPDATE` on the store fails with 1205;
- a writer's admission `FOR SHARE NOWAIT` fails with 3572.

Both the marker and the clearance then complete normally. Any approval-provider latency, retry or remote I/O
therefore runs while every writer and every admission on the realm is excluded. #217's step 2 spends before BEGIN.
The current adapter's `Open` begins the transaction, and LockStore precedes the source call. This confirms CS01's
correction (1). Under the gateway this case should flip: `held=0`, and the writer is not blocked at spend time.

### The approval is not bound to the expected inventory (`DEFECT_approval_not_bound_to_expected_inventory`)

The setup is:
- the marker records under approval A, reviewed with item 104 at durability 100;
- before clearance, item 104's durability changes to 55;
- the clearance source serves the changed inventory under the same approval C.

The result is **ClearedDurably**. The control, `clear_other_equipment_altered_refused`, serves the approved review
instead and refuses (Unconfirmed, root and keys held).

The native transport's only binding is `binding.digest == request.approval`. Nothing derives that digest from the
expected inventory, the references or the locked journal bytes, so the source's word is the binding. #216's
`reviewDigest` has the same property (G5 below). This is CS01's correction (2). The gateway must compute the canonical
digest of the full expected inventory, references and locked journal on its own lease, and compare it to the signed
review digest.

### Replay (#218 G4, pure)

- The same `SpentApproval` receipt matches `MatchesSpentApproval` twice on the same lease.
- One approval ID matches under `ClearUnchanged`, `ClearRecovered`, and `ClearUnchanged` for another root.

The policy cannot see either; only the provider can. CS01's correction (3) puts them on the provider and executor,
durable across rollback.

What already holds today on the database:
- a spent approval is refused on a fresh lease (`clear_approval_already_consumed`, `approval_already_consumed`);
- the marker's approval is refused for clearance (`clear_same_approval_as_marker`, `clear_marker_approval_replayed`);
- an approval stays spent after a failed or killed attempt (`clear_killed_*`, `clear_lease_revoked_mid_clear`).

Same-lease replay cannot happen in today's native entry points: each consumes its connection and refuses a second
`Clear` or `Record` on the same object. The gateway, which keeps a lease across steps, must show it.

### Demonstrated now vs gateway acceptance

| Requirement | Demonstrated today | Gateway acceptance test (expected) |
|---|---|---|
| Exclusive gate, least privilege | every role takes the gate through LOCK TABLES; candidate column gate works | no caller LOCK TABLES; the gateway holds only the gate column UPDATE plus its audit and key grants; matrix re-run with the gateway login |
| Spend before BEGIN | spend happens with `held=1`, writer 1205, admission 3572 | `held=0` at spend; gate held only from BEGIN to commit; provider timeout leaves no lock |
| Same-lease replay | not reachable in native entry points; G4 shows the policy accepts it | second use of a receipt on the same lease refused, durable across rollback |
| Cross-purpose and cross-root replay | G4 | one approval ID spent once globally; every other purpose or root refused |
| Full proof binding | `DEFECT_approval_not_bound_to_expected_inventory`; G5 | the review digest recomputed from the locked journal, inventory and references on the gateway lease; any drift refuses |
| Raw caller mutation | the five `DEFECT_` raw-login cases above | the same cases with each caller's login refuse (1142), and with the gateway's own login nothing outside the request changes |

## Results

Run `c213b` (latest): **153 cases, 10,943 checks, 0 failed** on MySQL 8.0.46. The report sha256 is `98993f93…`,
with `release_acceptance: false`.
- The report records head `d992fcb4`. Its `native_journal_case.cpp` blob is `1ae52667`, the file at `72332e57`, and
  later commits change only documentation.
- The 144 #212 cases and the first five #213 cases pass unchanged beside the four gateway-priority cases.

Run `c213a` (the first five cases): 149 cases, 10,602 checks, 0 failed, report sha256 `a79606e7…`, source blob
`d88ca981` (`6ae8ebf4`).

#212's evidence was not repeated as new work; its cases run here only as regression.

## Not run (approval-gated)

Crash/restart, MySQL 8.4 installation, and restore/failover remain planning only, as in `SESSION_BOUNDS_DB.md`.

## Run it

Owner approval is required, and only on a disposable host with no other mysqld:

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
```
