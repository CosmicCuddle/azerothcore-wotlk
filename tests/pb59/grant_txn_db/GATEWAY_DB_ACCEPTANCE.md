# #220 gateway DB acceptance (test-only child)

CS03-IP, for CS01 #80 7445532774 and #68 7445532066. This child of Codex #220 (`279c8d44`) runs the
exact `RestartRecoveryGateway` against a disposable MySQL 8.0.46. It includes #219 (`a4e7a21e`) so that the
raw-login DEFECT controls run beside it unchanged. Nothing under `src/` changes.

## What is real and what is fake

| Real (exact code, actual database privileges) | HARNESS (test-only) |
| --- | --- |
| `RestartRecoveryGateway::Run`, `ValidHandoff`, `Session`, `EncodeRestartReview`, `MatchesSpentApproval`, `MatchesMaterialization` | `FakeAuthority`: the issuer key is a constant. The "signature" is `SHA-256("pb59 fixture issuer v1" ‖ bytes)`, which anyone can compute. Intent, witness and published marker are fixture records. |
| The native marker and clearance transports (`MySqlRestartGrantMarkerTransport`, `MySqlRestartGrantClearanceTransport`) | `GatewayDbLease`: opens the dedicated login, derives lease identity and time, and checks liveness against PROCESSLIST. |
| The `pb59_restart_operator` and `pb59_restart_clearer` logins, through their roles, with the grants #219 recorded (`effective_grants_and_lock_privileges`) | `GatewayLeaseSource`: gives each native transport its operator name and nothing else (see "Integration note"). |
| The journal, marker, custody and inventory rows. One-use approval rows, spent on their own root connection | `pb59_test_authority_marker`: the published-marker store, written only by `PublishMarker` on a root connection |

The fake authority proves nothing about authentication, issuer custody or durable-spend independence. What these
cases do establish is what the gateway and native transports do with a proof once they receive one. They also show
which database states make a consistent proof fail.

## Cases (run c220a: 12 cases, 646 checks, 0 failed)

Each gateway Run is followed by a second `Run` on the same object. That second call is refused without reaching the
authority or the lease. Each lease is checked closed afterwards. Each Spend probes the store gate from a writer
session: `held` is this lease's X locks on `pb59_custody_store`; `update` and `nowait` are the writer's
`FOR UPDATE` and `FOR SHARE NOWAIT` errnos.

| Case | Phase result | What it shows |
| --- | --- | --- |
| `gateway_records_then_clears` | Record `RecordedDurably`; clear `ClearedDurably` | Spend happens before BEGIN (`held=0 writer_update=0 writer_nowait=0`). This inverts `DEFECT_approval_spent_under_store_gate` for the gateway path. The marker row equals the published marker, and its `review_digest` is the SHA-256 of the record review. The root's `evidence_digest` is the clearance review digest, not the approval ID. Keys are released. Replays are each refused before BEGIN: the spent receipt on a fresh lease, approval A presented again, approval A presented for the clearance (cross-purpose), and approval C presented again. |
| `gateway_raw_operator_marker_refused` | Clear `Refused` | The operator inserts the marker with its own login, so nothing is published. The gateway refuses before any approval is spent (C stays `0`). This inverts `DEFECT_operator_raw_marker_clears`, but **only for the gateway path**. |
| `gateway_marker_substituted_unconfirmed` | Clear `Unconfirmed` | After publication, a DBA changes the marker's `operator_id`. The locked marker then differs from the published one. The root and keys stay held. |
| `gateway_equipment_changed_unconfirmed` | Clear `Unconfirmed` | Guid 104's durability changes after the review. The signed expected inventory no longer matches. This inverts `DEFECT_approval_not_bound_to_expected_inventory` for the gateway path. |
| `gateway_review_altered_after_signing_refused` | Clear `Refused` | The review handed over differs from the signed bytes. `VerifyReview` refuses before BEGIN. Approval C is spent by then. |
| `gateway_writer_forged_journal_unconfirmed` | Record `Unconfirmed` | The writer forges the journal for a not-applied grant, as in `writer_forged_journal_clears`, where the raw path records and clears. The witness is for the intended materialization `{0, 1}`, which does not match the locked journal. No marker is recorded or published. |
| `gateway_binding_faults_refused` | `Refused`, `Refused`, then `RecordedDurably` | Each faulty proof is consistent and signed: one is for root `{1,2}`, one is from an unauthorized issuer. Both are refused before BEGIN, and approvals A and B are spent anyway. A genuine proof then records. |
| 5 × `DEFECT_*` from #219 | unchanged, all pass | The raw native entry points and the role grants still allow every #219 weakness. |

The dispatch smoke run (c220s: `native_commit_records`, `writer_forged_journal_clears`,
`clear_marker_approval_changed`) has 3 cases, 250 checks and 0 failed. It confirms the non-gateway paths are
unchanged by the new dispatch.

## Findings

1. **Spend order is fixed in the gateway, not in the native transports.** Under the gateway, the approval is spent
   while the lease holds no store lock and a writer is not blocked. The native entry points
   (`RecordMySqlRestartGrantMarker`, `ClearMySqlRestartGrant`) still spend under the gate. The #219 DEFECT case
   still passes on them.
2. **The gateway refuses each replay #216's policy left to the provider** (G4): a second Run on the same object,
   a spent receipt on a new lease, a spent approval, and the marker's approval used for the clearance.
3. **Published-marker and witness binding close G2, G3 and G5 on this path.** The clearance needs the marker the
   authority published after a durable record. The locked journal must match the witnessed materialization. The
   review digest covers the expected inventory.
4. **A refused handoff spends the approval.** This happens with the other-root binding, the unauthorized issuer and
   an altered review. It is consistent with "Spend atomically consumes". Operationally, one malformed proof burns
   the approval.
5. **Every raw path remains open.** The gateway helps only if the operator and clearer logins, and the native entry
   points, can be reached nowhere else. That is CS01's constraint (a): give the gate to every cooperating writer,
   or centralize it.

## Integration note (for Codex)

The native transports learn their operator only through their source's `ReadAuthenticated*`. They do this after
`LockStore`, and they refuse `ReadLockedRestartMarker` and `Execute` until it has happened. The gateway keeps the
review with the authority. A lease backend over the native transports therefore has to call that hook again with
operator-only data. Here, `GatewayDbLease::ReadInteger` does that right after `LockStore` succeeds. The hook carries
no approval or review, and it performs no I/O except the liveness query. A production backend would be simpler if
the native transports took the operator from the lease.

## Not covered here

- Concurrent `Run` on one gateway object. `_used` is a plain `bool` in #220, so the test would be a data race.
  It belongs on #222 (`TryClaimOwner`), together with the lost-ACK-applied status and boot case: empty active
  keys, but an independent disposition still pending.
- Authentication, issuer key custody, and the independence of the spend store, all of which are faked here.
- Any crash, MySQL 8.4 or failover work, and any repeat of #212 or #219.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only gateway_records_then_clears,gateway_raw_operator_marker_refused,gateway_marker_substituted_unconfirmed,gateway_equipment_changed_unconfirmed,gateway_review_altered_after_signing_refused,gateway_writer_forged_journal_unconfirmed,gateway_binding_faults_refused,DEFECT_operator_raw_marker_clears,DEFECT_writer_raw_child_clears_legacy,DEFECT_clearer_releases_other_root,DEFECT_approval_spent_under_store_gate,DEFECT_approval_not_bound_to_expected_inventory
```

c220a: report sha256 `01bbc7cfcc21b18684833336e7f9b00b9bdcca0d5cca50b73eacfd3d21c39276`, head `1c7faa3e`.
The `native_journal_case.cpp` blob is `4ef4f5ac`. c220s: sha256
`cece8c5b2e245199531760166ff14f2afd9f7ba2feb3556af2a4a1271fb16976`. The evidence is under
`/root/pb59-custody-db-evidence/`.
