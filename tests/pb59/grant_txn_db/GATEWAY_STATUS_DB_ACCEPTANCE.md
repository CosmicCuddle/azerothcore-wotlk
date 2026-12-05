# #222 gateway ownership, status and startup: DB acceptance (test-only child)

CS03-IP, for CS01 #80 7445532774. This child of Codex #222 (`941d322d`, stacked on #221 and #220) carries
the #225 gateway harness (`80cdf142`) forward. #225's results and its real-versus-fake table are in
`GATEWAY_DB_ACCEPTANCE.md`. Nothing under `src/` changes.

## Harness changes for #222

- `GatewayDbLease::TryClaimOwner`: a single atomic claim for the lease's whole lifetime.
- `FakeAuthority::ConfirmTerminated`: the only real part is the check that the lease's server thread has left
  PROCESSLIST. Nothing shows that this check is independent of the lease.
- When a case gives a proxy mode for a phase, the gateway lease connects through the fault proxy. In
  `applied` mode the proxy swallows the COMMIT reply; in `not_applied` mode it drops the COMMIT before it
  reaches the server.

## Real versus fake for status and startup

| Real | HARNESS |
| --- | --- |
| `RecoveryStatusReader::Inspect`, `InspectGatewayStartup`, and `InspectBeforeUpdates` on a real read session | The authenticated attempt record: the fake authority's proof, held in the same process |
| The primary snapshot: one consistent read-only transaction over the root, members, journal (digest recomputed from the stored payloads), seal, marker, audit columns and active keys | The attested timeline, because the database stores no lineage |
| `ExecutionFencedAndTerminal`: the attempt's connection has left PROCESSLIST | The startup fence and the execution disposition |

## Cases (run c222a: 16 cases, 866 checks, 0 failed)

The 7 #225 gateway cases and the 5 #219 DEFECT controls pass unchanged on #222. The new cases:

| Case | What it shows |
| --- | --- |
| `gateway_concurrent_single_owner` | **(1) Same object:** a second `Run` while the first is held inside Spend is `Refused` with 1 spend; the first records. **(2) Aliased lease:** a second gateway object, with its own authority, on the same lease is `Refused` with 0 spends and 1 attest. The owner spends B and gets `Unconfirmed` because the marker exists. **(3) Simultaneous release:** two Runs released together; exactly one proceeds, with 1 spend. Overall, approvals are spent only by owners (`1101`). Parts 1 and 2 hold the winner, so the overlap is certain; part 3 does not prove overlap. |
| `gateway_clear_ack_lost_applied_status_boot` | The clearance commits and the reply is swallowed (`commit_seen`, `commit_reply_swallowed`). The gateway returns `Unconfirmed`; the root is cleared and the keys read `0\|0`. **DB-only boot is `Ready`** while the disposition is pending (`DEFECT_db_only_boot_ready_with_empty_keys_and_pending_disposition`, CS01's composition gate 1). `InspectGatewayStartup` returns `Unresolved` with a pending disposition. It returns `Unconfirmed` when there is no fence, when the timeline differs, when the fence moves during the disposition read, or when the disposition is unreadable. The status reader returns `MatchingDurableSuccess` for the C attempt. It returns `ConflictingOrUnknown` for an approval with no attempt, for another purpose, while the attempt's connection id is live, and after the marker changes. Startup is `Ready` once the disposition is reconciled. |
| `gateway_clear_ack_lost_not_applied_status_boot` | The COMMIT is dropped before reaching the server. Keys stay held, so both the DB-only boot and the gateway startup return `Unresolved`; the custody read decides before the disposition is read. Status returns `StillHeld`. A fresh gateway with approval D then clears. After that, status is `ConflictingOrUnknown` for the lost C attempt and `MatchingDurableSuccess` for D. |
| `gateway_record_termination_unproven_status` | The marker commits but `ConfirmTerminated` is false. The gateway returns `Unconfirmed` and nothing is published. Status still returns `MatchingDurableSuccess` for the marker, and `ConflictingOrUnknown` while a live connection id stands in for the execution. The later gateway clearance is `Refused` before spending approval C. |

Smoke run c222s: `native_commit_records`, `writer_forged_journal_clears`, `clear_marker_approval_changed` and
`clear_ack_lost_applied`. 4 cases, 352 checks, 0 failed.

## Findings

1. **CS01 gate 2 (the single owner) holds on #222.** `_used` is atomic, and `TryClaimOwner` refuses a second
   gateway that aliases the same lease before any spend.
2. **CS01 gate 1 (lost ACK applied) is real, and `InspectGatewayStartup` closes it only through the
   disposition.** After an applied clearance whose acknowledgement was lost, the database alone shows
   no active keys, and `InspectBeforeUpdates` returns `Ready`. Only the independent disposition holds startup.
   Everything therefore rests on the disposition store being complete and independent, and here that store is fake.
3. **The status reader tells applied, not-applied and superseded attempts apart** using one real snapshot. It refuses
   to reconcile while the execution's connection id is live, or after the marker changes.
4. **Unproven termination leaves a durable but unpublished marker,** and the clearance then refuses. Recovery
   needs an authority path that publishes from a `MatchingDurableSuccess` status. #222 does not provide one, by
   design: "a matched outcome never allocates or restores an approval".
5. **The live-connection check uses only the connection id.** A reused server thread id would make a terminated
   execution look live, which fails safe as `ConflictingOrUnknown`. The opposite error, a live execution
   reported as terminated, needs an identity stronger than the id.

## Not covered here

- Authentication, the independence of the spend and disposition stores, and the timeline attestation, all of
  which are faked here.
- The actual Worldserver boot path, crash, MySQL 8.4 and failover work, and any repeat of #212 or #219.
- Codex's #223 and #224 (real evidence verification and signed provider handoffs). These cases stay pinned to #222.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only gateway_concurrent_single_owner,gateway_clear_ack_lost_applied_status_boot,gateway_clear_ack_lost_not_applied_status_boot,gateway_record_termination_unproven_status
```

Results:

- **c222a:** report sha256 `32a923543fd6ebec94e494fa91c66994f3afeea5ea46958f1ab3ef6f250df12c`, head `69295a4a`,
  case source blob `5a0d1198`.
- **c222s:** sha256 `8af551b090def3eb46140984af66e75fb8f220df4f32fb6739221b5759df6f31`.
