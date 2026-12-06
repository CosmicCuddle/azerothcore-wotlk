# #244 retained terminal status: DB acceptance (test-only child)

This is a test-only child of Codex #244 at exactly `8c8cf0ef`, assigned in CS01 #80 7458968643. It merges the
harnesses of #246 (`f67c5053`) and #245 (`e1a1c2a6`), so every earlier fence, status and DEFECT control runs with
it. Nothing under `src/` changes. #245 and #246 stay frozen.

## Real versus simulated

| Real | Simulated (HARNESS) |
| --- | --- |
| Disposable MySQL 8.0.46, the fenced worker's native marker record, and the fence observer and status observer logins and grants from #245 | **The attester:** the independent party that binds the original observer's observation to the spend and signs the witness. It uses fixture key 25; the wrong signer is fixture key 26 |
| `MySqlRecoveryFence::ObserveTermination` on the original observer: the positive absence check of the worker's thread | **The retained record store** (`ReadRetainedTerminalEvidence`): it returns the witness the case built, or nothing, and can return a different witness on the second read |
| The exact retained-mode `MySqlRecoveryStatusOwner`, `VerifyTerminalRecoveryWitness`, `BindTerminalRecoveryWitness` and `EncodeTerminalRecoveryWitness` | **The status clock** (`StatusTime` = 1000). The spend was issued at 20, spent at 21 and expires at 50, and the witness is observed at 30 |
| The #240 path: `DurableApprovalLedger` on a real SQLite file (instance 61), Ed25519 over OpenSSL, the grant audit, and the read-only snapshot | As in #245: caller authorization, the retained recovery-evidence store, the topology fence and the primary timeline (`0x7E…`, token 7). There is one server, and nothing restarted or failed over |

The witness describes the run that really happened:
- `physical.execution` is the worker's bound lease.
- `physical.primary` is the attested primary.
- The worker thread, observer connection and observer thread come from the real `ObserveTermination` call. In
  c244t they were 335, 276 and 334, and 276 was the fence observer's own connection.

The retained owner is built with the pinned terminal key in place of the live fence. Each `Inspect` uses a new owner
and runs the same post-call checks as #245:
- a second `Inspect` on the owner is refused;
- no status session remains;
- the status thread's statements are read from `events_statements_history_long`.

## Cases

| Case | Result |
| --- | --- |
| `status244_retained_witness_after_observer_loss` | The fenced marker records. `ObserveTermination` on the original observer returns the bound execution, and the attester binds and signs it. Then the original observer is killed, and it cannot observe again. **Live mode** gives `ConflictingOrUnknown` with no audit and no statement. **Retained mode** gives `MatchingDurableSuccess`: the witness is read twice (before and after the snapshot), there is 1 audit and 48 status statements, ending in `ROLLBACK` with no COMMIT. **Status settings that claim the witness's observer connection** are refused after 1 witness read, with no audit. |
| `status244_absent_or_lost_before_retention` | While the worker is live, `ObserveTermination` gives nothing. Retained mode with no witness is refused after 1 witness read and no audit. After the marker records, a terminated worker with no retained witness is refused the same way. The original observer is then killed before any witness was retained. It yields no observation, and live and retained mode are both refused with no audit and no statement. |
| `status244_wrong_signer_stale_timeline_tampered_witness` | Each witness forgery below gives `ConflictingOrUnknown` after 1 witness read, with no audit and no status statement. See the list after this table. The positive control returns `MatchingDurableSuccess`. |
| `status244_revocation_and_exact_ledger_retained_mode` | The witness is signed and then the original observer is killed, so every result below runs in retained mode. **Exact ledger match:** no receipt (before the spend), a spend changed in `expiresAt` and re-signed (with a witness bound to it), and a ledger handle with another instance are all refused before any witness read, with no audit. **Revocation:** a wrong caller reads nothing. A caller revoked at the evidence read reads no witness and runs no statement. A caller revoked during the snapshot reads the witness once, runs the full 48-statement read-only snapshot, and is then discarded. A topology fence lost at the audit runs no statement. The positive control returns `MatchingDurableSuccess`. |

These are the witness forgeries in `status244_wrong_signer_stale_timeline_tampered_witness`:
- **The wrong signer:** fixture key 26.
- **The right key pinned at another key version.**
- **The review key pinned as the terminal key.**
- **A stale timeline:** a witness whose primary and execution name another timeline, signed correctly.
- **Another primary's server UUID.**
- **An observation in the future** (2000, against a status time of 1000).
- **An observation before the spend** (10).
- **A flipped signature byte.**
- **A worker thread changed without re-signing.**
- **A witness bound to a different spend.**

Two forgeries take a different path:
- **The current fence moved to a new timeline** (`0x7F`, token 8), while the evidence names the old one. It is refused
  before any witness read.
- **A different validly signed witness on the second read** (observed at 31 instead of 30). It is refused after the
  full snapshot, because the digest changed between the reads.

Every case also checks, at the end:
- one marker for the root, and the root owner and keys still held (`1|3|0`);
- the inventory and custody fingerprints unchanged;
- the ledger receipt still pending (`1`);
- no session left.

## Findings

1. **A retained witness outlives its observer.** The original observer's positive absence check, bound to the exact
   spend and signed, lets status answer from custody rows after that observer is gone. Live mode cannot answer then.
2. **Nothing replaces a witness that was never retained.** After the observer is lost, neither mode can answer, and
   the result is `ConflictingOrUnknown`. A live worker yields no observation, so no witness can be made for it.
3. **The witness is checked before the snapshot.** Wrong signer, wrong key version, wrong key role, stale timeline,
   other primary, clock bounds, tampered bytes, changed fields and another spend are all refused after the witness
   read, before the grant audit and before any status statement.
4. **The ledger and the caller are checked before the witness.** A missing or mismatched receipt, another ledger
   instance, a wrong caller and a caller revoked at the evidence read never reach the witness read.
5. **Two refusals come after the snapshot, as in #245:**
   - a caller revoked during the snapshot;
   - a witness that changed between the two reads.

   Both run the whole read-only snapshot and then discard it. Nothing is written.
6. **The witness's observer connection cannot be reused as the status connection.**
7. **Status stays observational in retained mode.** Custody is unchanged, the receipt stays pending, each call
   closes its status connection, and each owner refuses a second `Inspect`.
8. **Simulated:** the attester and its keys, the record store, the clock, the caller, the topology and the timeline.
   There were no production grants and no crash, 8.4 or failover work.

## Run it

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> --approval owner-approved:#80-7422774902 --allow-root-daemon --only status244_retained_witness_after_observer_loss,status244_absent_or_lost_before_retention,status244_wrong_signer_stale_timeline_tampered_witness,status244_revocation_and_exact_ledger_retained_mode
```

| Run | Result | Report sha256 | Head |
| --- | --- | --- | --- |
| c244t | The 4 #244 cases: 362 checks, 0 failed (first pass) | `ddd1142cf6a0a298c92a3046a71f58e857874df3b999033f88d3eadafc449187` | `dac74105` |
| c244a | **34 cases, 1852 checks, 0 failed**: every `fence*`, `fence232_*`, `fence243_*`, `DEFECT_*` (the 5 #219 controls), `status240_*` and `status244_*` case | `5e75cb3d9ae6f608d3b19b8304876d426e5614ecbd1ea7a6d5d834eb327e016e` | `5a15a2ec` |
| c244s | Smoke: `native_commit_records`, `writer_forged_journal_clears`, `clear_marker_approval_changed`, `clear_ack_lost_applied`. 4 cases, 352 checks, 0 failed | `c111ee20357385a6577440188ce0f1e5ec33a0e282ad920b7f39159bdeab3d1d` | `5a15a2ec` |

`src/` at `5a15a2ec` is identical to `8c8cf0ef`. Case source blob `154381af`. Exact blobs: status owner `752331bf`,
signed terminal recovery `1e90ebdc`, durable status `2594cb3d`, status session `6335d2a4`, fence `cda0c61b`,
approval ledger `acf3bb61`.
