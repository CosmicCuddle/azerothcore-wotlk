# PB59 #206 restart clearance on a disposable MySQL (test-only, owner-approved)

The owner asked for Codex's exact new draft to be tested against a disposable MySQL. The request named interrupted
transactions, missing equipment and simultaneous recovery attempts (#80, CS01 7438642428). CS01's list:
- same-transaction locks and a fresh restart session;
- missing or altered selection;
- a legitimate selected subset against a missing selected member;
- orphan, foreign or unselected candidates;
- mail, auction-house and gift references;
- forged, replayed or consumed approval;
- duplicate concurrent attempts;
- both lost-acknowledgement outcomes.

Each case asserts unchanged item rows, the original custody keys and the root, even after a successful marker. The
#197 partial controls and the verified-absent route are rechecked.

**Pin.** This branch is a child of [Core #206](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/206)
`c4cb2d1b6372ef2f704aa46b986e7a97d6760cd6`, which contains #204 `b6ceb334` and #205 `d728743d`. The #207 harness
(`0a9717fa`) is merged in. Nothing under `src/` differs from #206. Codex asked to keep this rerun pinned to #206.
[#208](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/208)'s session bounds get a separate follow-up.

**Fixture-only evidence.** Every selected journal, marker and approval in these databases is fixture-only, and none
of them is an authentic committed selection. The journal is the one the exact native grant transaction wrote, except
where a case says otherwise. The review and approval sources are harness stand-ins for the production approval
provider, which does not exist yet. No production database, grant, SQL or activation was touched.

## How it runs

`native_journal_case.cpp` runs each case as up to three processes, as restarts would:

- **setup** runs as `pb59_writer`:
  1. the exact custody `Writer` writes the root and seal;
  2. the exact `ProtectedGrantWriter` and `MySqlGrantTransaction` materialize the grants, and write the format-2
     journal with plan serial 28 in the same transaction.
- **record** runs as `pb59_restart_operator`. It uses the exact `RecordMySqlRestartGrantMarker` with approval A.
- **clear** runs as `pb59_restart_clearer`, on a new connection. It uses the exact `ClearMySqlRestartGrant` with
  approval C. Where the case has a reattempt, a further fresh lease uses approval D.

`run_native_journal_acceptance.py` recreates the databases, principals and roles for every case. The custody schema
(`acore_pb59_custody`) is separate from the Characters schema (`acore_characters`). MySQL 8.0.46 runs socket-only.

| Principal | Privileges (all through the runner's `grants()`, recorded in the report) |
|---|---|
| `pb59_writer` | The R1 custody grants; **INSERT only** on the two journal tables; INSERT and SELECT on `item_instance` and `character_inventory` |
| `pb59_restart_operator` | Default role `pb59_restart_role`: SELECT on the custody, journal and marker tables; `LOCK TABLES` on custody; **INSERT on the marker only**; SELECT on the collector's Characters tables |
| `pb59_restart_clearer` | Default role `pb59_restart_clearance_role`: the same SELECTs and `LOCK TABLES`; **UPDATE (`cleared_at`, `resolved_by`, `resolution_code`, `evidence_digest`)** on `pb59_custody_attempt`; **DELETE** on `pb59_custody_active_item` and `pb59_custody_active_owner`. No journal, marker or inventory write |
| `acore_world` | The Characters schema only |

The schema is test-only DDL (`native_journal_tables.test.sql`). The write-set header now has the nullable
`plan_serial BIGINT UNSIGNED` that #206 specifies. The DDL is not a migration, and no updater loads it.

Clearance settings:
- account `pb59_restart_clearer@localhost`;
- role `` `pb59_restart_clearance_role`@`%` ``;
- custody and Characters schemas as above;
- metadata wait 2 s and row-lock wait 2 s (fixture values).

The clearance source checks the lease's thread against `PROCESSLIST`. It consumes a one-use approval on its own root
connection. It also states the marker it issued (approval A, or B where B recorded the marker).

## Result

**106 cases, 7,637 checks, 0 failed.** These figures come from the report on this host:
- path: `/root/pb59-custody-db-evidence/c206a/report.json`;
- sha256 `b1453ad9…`;
- `head` `7bc1e557`;
- `release_acceptance: false`.

The report is local evidence and is not committed. The 45 #207 cases still pass on #206 with format 2. The 61 new
cases follow.

### End to end, lost acknowledgements, interruptions

| Case | Marker | Clear | Fresh lease (D) | Final |
|---|---|---|---|---|
| `clear_after_marker` | Recorded | **ClearedDurably** | Unconfirmed | released |
| `clear_subset_plan` (legitimate subset {777}) | Recorded | **ClearedDurably** | | released |
| `clear_after_grant_ack_lost_applied` | Recorded | **ClearedDurably** | | released |
| `clear_after_marker_ack_lost_applied` / `_not_applied` | Unconfirmed, reconciled | **ClearedDurably** | | released |
| `clear_without_marker` | none | Unconfirmed | | held |
| `clear_ack_lost_applied` (proxy swallows the COMMIT reply) | Recorded | Unconfirmed | Unconfirmed | released by the first |
| `clear_ack_lost_not_applied` (proxy drops the COMMIT) | Recorded | Unconfirmed | **ClearedDurably** | released by the second |
| `clear_killed_after_audit_update` (killed with 1 row modified) | Recorded | Unconfirmed | **ClearedDurably** | held in between |
| `clear_killed_after_key_release` (4 rows modified) | Recorded | Unconfirmed | **ClearedDurably** | held in between |
| `clear_killed_before_commit` (all 5 rows modified) | Recorded | Unconfirmed | **ClearedDurably** | held in between |
| `clear_owner_release_fails` (trigger fails the owner DELETE) | Recorded | Unconfirmed | **ClearedDurably** | held in between |
| `clear_lease_revoked_mid_clear` | Recorded | Unconfirmed | **ClearedDurably** | held in between |

The kill cases end the lease from the source once `INNODB_TRX.trx_rows_modified` reaches the stated count. Each
reports which count it saw. `state_after_first_attempt` reads `0|1|3` in every interrupted case: the root is
uncleared, and the owner and three keys are held. The whole transaction rolled back.

### Simultaneous recovery attempts

| Case | Result |
|---|---|
| `concurrent_markers_one_records` (A and B, two leases) | exactly one RecordedDurably, one Unconfirmed; 1 marker |
| `concurrent_clears_one_clears` (C and D, two leases) | exactly one ClearedDurably, one Unconfirmed |
| `concurrent_markers_then_concurrent_clears` | one marker, then one clearance; the source reconciles the winning marker approval |

A root holder locks the store row, both attempts start, and the holder releases after 300 ms. Both attempts were
therefore waiting at `LockStore` together. The loser waits, then finds the marker recorded or the root cleared.

### Missing, altered or moved equipment, and candidates

All of these refuse, before the marker (`marker_*`) and after it (`clear_*`). Nothing is released:
- selected 778 deleted;
- original 103 deleted;
- unrelated equipped 104 deleted;
- 777's durability changed;
- 777 moved to `mail_items`;
- 777 moved to `auctionhouse`;
- 777 referenced from `character_gifts`.

On the subset plan, the unselected candidate 778 also refuses:
- when it reappears linked to the owner;
- as an orphan `item_instance`;
- under another owner (900).

### Evidence and approvals

All of these return Unconfirmed, and the root stays held.

Evidence tampered after the marker. The legacy journal, the re-digested plan and the NULL plan also refuse the marker
when applied before it:
- legacy format-1 journal, complete and self-consistent;
- `plan_serial` changed;
- `plan_serial` changed with a consistently recomputed digest;
- `plan_serial` NULL;
- marker deleted;
- marker operator changed;
- marker approval changed;
- marker selection digest changed.

Approval and review faults. In some of these the harness source deliberately serves a bad review:
- the marker's own approval reused (`SameApprovalAsMarker`);
- marker approval A replayed (consumed);
- clearance approval C already consumed;
- forged marker approval or forged marker operator in the review;
- review operator differs from the lease's operator;
- forged plan serial;
- forged selection digest.

### The lease and locks

- **Refused before the review consumes approval C**, so C stays unused:
  - row bound 0 (`Open` refuses);
  - `innodb_lock_wait_timeout` 4 against 2;
  - role not active;
  - reconnect on;
  - handed over inside a transaction.
- **Marker principal attested as itself:** this lease passes the session checks. Its audit UPDATE is then denied, so
  the result is Unconfirmed with nothing changed.
- **Lock bounds:**
  - marker row locked: the `FOR SHARE NOWAIT` read fails at once (0.014 s);
  - root row locked: bounded at 2.005 s;
  - `LOCK TABLES` on the marker: bounded at 2.015 s.

### Asserted after every clear phase

- **When released:**
  - the root has `cleared_at` set, `resolved_by = pb59_restart_clearer@localhost`, `resolution_code = 3`
    (`VerifiedRestartRecovered`), and `evidence_digest` = the approval of the attempt that committed;
  - the owner and keys are `0|0`;
  - boot reads `Ready`;
  - the #197 whole-inventory route returns Refused, and the verified-absent route returns Unconfirmed: nothing is left
    to clear.
- **When not released:**
  - the root is uncleared with NULL clearance columns, and the owner and keys are `1|3`;
  - boot reads `Unresolved`;
  - the #197 route still gives the marker no release authority.
- **Always:**
  - the root's identity columns, its members (101, 102, 103), the seal, the candidates (777, 778) and
    `last_generation` are unchanged;
  - every column of every `item_instance`, `character_inventory`, `mail_items`, `auctionhouse` and `character_gifts`
    row is unchanged, by an order-independent row hash;
  - the journal and marker rows are byte-for-byte unchanged;
  - the lease is closed.
- **After every record phase (as in #207):** the root, owner and original keys are still `1|3|1`, and the inventory
  is unchanged, even after a successful marker.

Privilege checks on every clear phase. These statements are denied with 1142, or 1143 at column level:
- the clearance role: journal and member writes, marker writes, the root's identity columns, deleting or inserting
  roots, the store, inserting keys, member deletes, inventory writes, and consuming an approval;
- `acore_world`: custody clearance and key release.

## Mutants

`native_journal_mutants.py` ran 22 single-guard mutants of the exact headers. Each runs on its own disposable
instance, with the two positive cases (`native_commit_records` and `clear_after_marker`). The evidence is under
`/root/pb59-custody-db-evidence/c206m/`. **15 were caught, and the 7 survivors are all expected.** In no mutant run did
a positive case break.

| Mutant (header) | Result |
|---|---|
| `selection_plan_unchecked` (`PB59RestartGrantMarker.h`) | caught: forged plan, re-digested plan and legacy journal |
| `lease_row_wait_unattested` (`PB59MySqlRestartGrantMarker.h`) | caught: `clear_row_wait_mismatch` |
| `clear_zero_row_bound_allowed` (`PB59MySqlRestartGrantClearance.h`) | caught: a zero bound then clears |
| `clear_marker_not_compared` (`PB59RestartGrantClearance.h`) | caught: 25 checks across the marker tamper and forgery cases |
| `clear_marker_approval_reusable` (`PB59RestartGrantClearance.h`) | caught: `clear_same_approval_as_marker` |
| `clear_contents_unverified` (`PB59RestartGrantClearance.h`) | caught: 30 checks across the missing-equipment, candidate and plan cases |
| `clear_review_operator_unchecked` (`PB59MySqlRestartGrantClearance.h`) | survived, expected: `Execute` refuses every mutation whose operator differs from the lease's |
| `clear_children_uncounted` (`PB59RestartGrantClearance.h`) | survived: **not exercised**. No fixture creates a child attempt; this only shows that the positive cases survive |
| the 14 #207 mutants, rerun on #206 | 9 caught, 5 expected survivors, as on #207 (role, principal, position, connection id, commit without journal) |

## Findings and remaining native limits

1. **A writer-forged journal still releases a root, end to end (`writer_forged_journal_clears`).** This is a
   characterization, on #206 with format 2.
   - The grant's COMMIT is dropped. An unrelated writer then recreates 778 with the exact values.
   - The writer principal inserts a format-2 journal with plan serial 28. The marker records, and the clearance
     returns ClearedDurably.
   - #205's documentation puts a compromised materialization writer outside the assurance. This is the concrete
     path: the plan serial is supplied by the writer, so it is not independent provenance unless the approval
     provider binds the plan to its own store.
2. **The clearance role's table privileges are not row-scoped.** The clearance principal can release any root's keys
   with a bare `DELETE` outside the entry point. The harness deleted 3 rows, then rolled back. Credential custody is
   the control; the entry point does not enforce it.
3. **A losing attempt burns its approval.** In both concurrent cases, and in every Unconfirmed attempt after the
   review is served, the one-use approval is consumed. Reconciliation needs a fresh approval, as designed. The
   provider should record the attempt as spent, not retry it.
4. **An applied but unacknowledged clearance reads as Unconfirmed on the fresh lease, not as "already cleared".**
   Reconciliation must read the root: `evidence_digest` holds the approval of the attempt that committed (C here).
5. **Still open from #207:**
   - the grant writer's session attestation (addressed in #208, not tested here);
   - the marker lease skips the row-wait check at 0 (addressed in #208);
   - the stored-journal reread (Codex is keeping it separate).
6. **Not covered here:**
   - a mysqld crash or restart mid-transaction (only client kills and dropped COMMITs);
   - MySQL 8.4;
   - replication or failover;
   - the production approval store and provisioner;
   - a real worldserver.
7. **Style nit:** `PB59MySqlRestartGrantClearance.h` line 124 is 128 columns.

## Run it

Owner approval is required, and only on a disposable host with no other mysqld:

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
python3 tests/pb59/grant_txn_db/native_journal_mutants.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
```
