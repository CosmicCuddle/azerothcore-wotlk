# PB59 W4: Core #190 protected grant transaction on a real MySQL (test-only, owner-approved)

**Scope.** These tests answer Codex's request in #68 7423746917 for database assertions on draft Core #190
(`57a091e9`). They run on a disposable, socket-only MySQL `8.0.46-0ubuntu0.24.04.5`. The owner's approval of the
disposable account and role tests (#80 7422774902) covers them. Nothing here touches a real database. The report
sets `release_acceptance: false`.

**What runs:**
- the exact custody `Writer` seals a grant: root (1,1) for owner 500 with originals 101–103, and candidates 777
  and 778;
- the exact `ProtectedGrantWriter` then drives the exact `MySqlGrantTransaction` on a real libmysqlclient connection,
  as the disposable `pb59_writer`. `acore_pb59_custody` is the default schema and `acore_characters` is named
  explicitly ("two schema pins");
- the runner reads both databases back after every case.

**The native side is a test double.** It owns no `Item` objects, and its `InspectDetachedGrants` deliberately does
**not** look for durable item conflicts. So the collision cases test the database keys as the last line of defence.

**Lost acknowledgement.** A Unix-socket proxy sits between the grant connection and the server:
- `applied` forwards the client's COMMIT, swallows the server's OK, and drops the client;
- `not_applied` drops the COMMIT itself.

The client can't tell the two apart.

## Defect found: #190 doesn't compile against a real MySQL client

`PB59MySqlGrantTransaction.h` calls `mysql_stmt_warning_count()`. libmysqlclient 8.0.46 doesn't declare it; it
exists only in #190's fake `tests/pb59/fixtures/mysql_grant/mysql.h`. So the header can't be built against a real
client, and the fixture hid this.

To exercise the database behaviour anyway, `grant_txn_db_case.cpp` declares a **test-only shim** that returns
`mysql_warning_count()` for the one grant connection. After `mysql_stmt_execute`, that is the last statement's
warning count. A fix belongs in #190, for example `mysql_warning_count(_connection.get())`.

## On #195 (`8d9f0622`): fixed, no shim; 114 checks, 0 failed; 7 of 7 mutants caught

#195 drops `mysql_stmt_warning_count` and refuses warnings at the connection level in `Healthy()`:
`!mysql_errno(connection) && !mysql_warning_count(connection) && !mysql_more_results(connection)`. This branch
merges the #193 harness onto #195 and removes the shim, so the exact header builds against the real libmysqlclient
8.0.46. The report records `"shim": null`.

**New case, `server_warning_on_insert`.** The runner sets `GLOBAL sql_mode = ''` (restored after the case). The
driver appends an invalid utf8mb4 sequence to the first candidate's `charges`. The value passes `InsertGrant`'s own
checks (non-empty, at most 255 bytes), so it reaches the `INSERT`. MySQL then stores it truncated, with warning 1366,
instead of failing. Result: Unconfirmed, custody retained, nothing durable.

An over-long value would not test this: `InsertGrant` rejects `charges` over 255 bytes before any SQL. My first
version of the case did that, and the warning mutant survived it.

**New mutant, `warning_refusal_bypassed`** (drops `!mysql_warning_count(connection)`). Caught: the case reports
Committed, and the truncated `charges` (`0 0 0 0 0 `) are durable.

On 8.0.46, `mysql_warning_count` sees warnings from prepared statements (an `INSERT IGNORE` duplicate, non-strict
truncation). A warning raised inside a trigger is **not** passed to the statement that fired it. Nothing in Core
adds triggers to these tables, so this doesn't affect #195.

Evidence at `6f9ed2d9` plus the driver change in this commit:
- W4: `/root/pb59-custody-db-evidence/w195e`, 114/0, report sha256 `988dd479…`;
- mutants: `w195m3`, 7/7 caught;
- clearance: `gc195b`, 72/0; recovery markers: `rm195b`, 23 cases, 402 checks, 0 failed, the same 3 contract gaps.

## Results on #190 with the shim: 106 checks, 0 failed; 6 of 6 header mutants caught

| Case | Status | Database afterwards |
|---|---|---|
| R1 grants only (plan + `LOCK TABLES`) | Unconfirmed, custody retained | **the instance `INSERT` is denied (1142)**; nothing durable |
| Commit | Committed | exactly 777 and 778, every field as staged, in slots 23 and 24 |
| GUID collision on the first item | Unconfirmed, retained | only the pre-existing foreign 777, unchanged |
| GUID collision on the second item | Unconfirmed, retained | the first item's rows rolled back; the foreign 778 unchanged |
| Slot collision after the second instance `INSERT` | Unconfirmed, retained | **both instance rows rolled back**; the occupant unchanged |
| Inventory `item` key collision (an orphan link holds 778) | Unconfirmed, retained | nothing new; the orphan unchanged |
| Connection killed between the two items | Unconfirmed, retained | nothing durable |
| Connection killed just before COMMIT | Unconfirmed, retained | nothing durable |
| `MYSQL_OPT_RECONNECT` enabled | Refused, no insert | nothing |
| Transaction bound to another physical connection | Refused, no insert | nothing |
| Concurrent writer, same GUID and same slot, before COMMIT | Committed | the concurrent `INSERT`s wait (1205); after commit they are rejected (1062); one copy |
| **Lost acknowledgement, commit applied** | **Unconfirmed, custody retained** | **both items durable exactly once** |
| Lost acknowledgement, COMMIT never reached the server | Unconfirmed, custody retained | nothing durable |

**In every case:**
- the custody rows are unchanged: one uncleared root, 3 members, 1 active owner, 3 active items, 1 grant set and
  2 candidates;
- the boot scan, as the writer, reports `Unresolved`;
- the grant connection is gone by the time `Run` returns, so no open transaction keeps holding custody or row
  locks.

**Mutants** (`grant_txn_db_mutants.py`, each on a new instance):

| Mutant | Caught by |
|---|---|
| Reconnect allowed | the reconnect case commits |
| `REPLACE` instead of `INSERT`, without the affected-rows check | every insert fails: **the INSERT-only grant has no `DELETE`, so `REPLACE` is denied** |
| COMMIT result ignored | both lost-acknowledgement cases report Committed |
| `Abandon` keeps the connection | the connection outlives `Run` |
| `RetainGrantCustody` removed | every Unconfirmed case |
| Both connection-identity checks removed | the foreign connection is caught only at COMMIT (Unconfirmed, not Refused) |

## Findings for Codex and CS01

1. **Compile defect:** `mysql_stmt_warning_count` (above).
2. **The writer needs character grants.** The approved R1 writer can't create the items. The smallest addition
   observed is `INSERT` on `acore_characters.item_instance` and `acore_characters.character_inventory`. It has no
   `SELECT`, `UPDATE` or `DELETE` there, so `REPLACE` and upserts stay impossible. The #151/#191 policy doesn't
   judge character-schema grants, so this needs a CS01 decision and a policy rule.
3. **A lost acknowledgement leaves durable items under an unresolved root.** That is correct: custody is retained.
   But the operator's whole-inventory clearance (#181) must find those GUIDs present, and a second materialization
   must be impossible. Within one process, the receipt is one-shot. The clearance half is now proven on this state
   (next section).
4. **The database keys are the backstop.** A collision always discards the whole transaction, and an earlier row
   never survives. Clean refusal before any creation callback still needs the native `InspectDetachedGrants`
   conflict check.

## Clearance after a lost acknowledgement: 6 cases, 72 checks, 0 failed

`grant_clearance_case.cpp` and `run_grant_clearance_acceptance.py` continue from the lost-acknowledgement state.
In each case the exact Writer seals 777 and 778 for owner 500, and the exact #190 code materializes them through the
lossy proxy (slots 30 and 31). The exact #179/#181/#182 `WholeInventoryClearance` then runs on a direct connection,
with a harness review that claims both grants `InInventory` or `Absent`. Each case uses a new database provisioned
as `run_clearance_e2e_acceptance.py` does. The drivers connect as the disposable instance's root over the socket.

| Database truth | Recovery marker | Resolution | Reviewed | Result |
|---|---|---|---|---|
| applied (2 rows durable) | yes | VerifiedRecovered | InInventory | **ClearedDurably**, keys released and audited, boot Ready |
| applied | no | VerifiedUnchanged | InInventory | refused at the row verdict |
| applied | no | VerifiedUnchanged | Absent | refused at the row verdict |
| applied | yes | VerifiedRecovered | Absent | refused at the row verdict |
| not applied (nothing durable) | no | VerifiedUnchanged | Absent | **ClearedDurably**, boot Ready |
| not applied | yes | VerifiedRecovered | InInventory | refused at the row verdict |

Every case also checks:
- #190 reported Unconfirmed, committed once and retained custody;
- the grant connection was gone before clearance began;
- the collector ran exactly once, so each refusal comes from the locked row verdict;
- clearance left the inventory itself unchanged.

A mutant that drops `resolution == VerifiedRecovered` from the `InInventory` rule is caught: the root clears with
no recovery marker.

**Finding 5 (for CS01 and Codex): a root with durable grants and no recovery marker can't be cleared.** `InInventory`
requires `VerifiedRecovered`, and #179 refuses `VerifiedRecovered` without a recovery marker. So if the COMMIT
applied and no recovery marker exists, no review clears the root, and it stays unresolved until a marker is written.
This is safe: nothing is lost or duplicated. But it needs a decision. Either the runbook writes a recovery marker
before clearing such a root, or `InInventory` is accepted under `VerifiedUnchanged` for sealed grants. Until it is
decided, the operator can't clear this state.

Evidence: `/root/pb59-custody-db-evidence/gc2` (report sha256 `72c5f9d3…`). The W4 suite was re-run after the
shared session moved to `grant_txn_session.h`: 106 checks, 0 failed (`w4c`, sha256 `3eea3f9d…`).

## Recovery-marker procedure (CS01 §5): 16 cases, 279 checks, 0 failed; mutant caught

CS01 accepted option (a) only as a verified procedure: the marker must be its own authenticated durable action,
bound to the same unresolved attempt and evidence, and never a hand-written SQL bypass.
`recovery_marker_case.cpp` and `run_recovery_marker_acceptance.py` test what the exact Core marker writer
(`Writer::ReserveRecoveryAttempt` and `InsertRecovery`) and the exact clearance guarantee.

Each case runs as two processes on one new database:
- **setup** writes the root, seals 777 and 778, has #190 materialize them, writes markers with the same Writer,
  applies the case's fault, then exits. Exiting models a crash before clearance.
- **clear** is the restarted operator. It:
  1. checks boot is `Unresolved`;
  2. checks a restarted Writer can't reserve a marker before or after trying `AllocateGeneration`;
  3. rebuilds any marker from `pb59_custody_attempt` and `pb59_custody_member` alone;
  4. runs `WholeInventoryClearance`.

Faults come from the shared proxy, which can now pass a number of COMMITs before the fault.

| Case | Database truth | Marker | Resolution / review | Result |
|---|---|---|---|---|
| applied, marker | grants durable | written by the same Writer after the lost grant ack | Recovered / InInventory | **cleared** |
| applied, no marker | grants durable | none; the restarted Writer can't write one | Recovered / InInventory | not cleared (Refused) |
| not applied, marker | nothing durable | written | Recovered / Absent | **cleared** |
| not applied, marker, review claims items | nothing durable | written | Recovered / InInventory | not cleared |
| not applied, no marker | nothing durable | none | Unchanged / Absent | **cleared** |
| partial, review claims both | 778 deleted | written | Recovered / InInventory ×2 | not cleared |
| partial, review describes it | 778 deleted | written | Recovered / InInventory + Absent | **cleared** |
| attribute changed | 777 durability 1 | written | Recovered / InInventory | not cleared |
| wrong owner | grants moved to 600 | written | Recovered / InInventory | not cleared |
| duplicate marker | grants durable | second refused by `uq_pb59_recovery_root` | Recovered / InInventory | **cleared** with the one marker |
| forged marker | grants durable | invented `{1,99}` | Recovered / InInventory | not cleared |
| replayed marker | grants durable | owner 501's real marker | Recovered / InInventory | not cleared |
| mismatched evidence | grants durable | real marker, `receipt_serial` + 1 | Recovered / InInventory | not cleared |
| marker present, Unchanged claimed | grants durable | written, not supplied | Unchanged / InInventory | not cleared |
| marker ack lost, applied | grants durable | durable, writer saw Unconfirmed | Recovered / InInventory | **cleared** |
| marker ack lost, not applied | grants durable | never durable; the writer has dropped its generation | Recovered / InInventory | not cleared |

Every case checks:
- the grant and marker statuses, and how many markers are durable;
- the restarted Writer, and boot before clearance;
- that the root is still held, or released and audited;
- that clearance left the inventory unchanged.

A mutant that skips `LockRecovery` is caught: the root clears with the altered marker.

### Findings for CS01 and Codex

6. **No marker can be written after a restart.** `ReserveRecoveryAttempt` needs the Writer's own generation.
   `AllocateGeneration` sets that generation, and it refuses while any custody is unresolved. So only the process
   that allocated the root can mark it. Once that process crashes or loses a marker acknowledgement, a root with
   durable grants stays unresolved: nothing is lost or duplicated, but nothing clears it either. This is the
   `applied, no marker` and `marker ack lost, not applied` rows.
7. **The marker attests nothing about grants.** Its evidence is the root, the original items, a receipt slot and
   serial, and a save sequence. The same marker clears both the applied and the not-applied state. Only the review
   and the locked collector separate the two. The marker records that a recovery was attempted, not what it found.
8. **Duplicates are refused by the key.** `uq_pb59_recovery_root` refuses a second marker for a root (`Unconfirmed`,
   nothing durable). `CountChildren` then sees exactly one child, so a duplicate attempt doesn't make the root
   unclearable.
9. **A partial state clears when the review describes it exactly.** With 778 gone, a review of `InInventory` plus
   `Absent` clears the root. CS01 ruled this is not acceptable for protected grants (#68 7429362201), so it is now a
   contract gap. See the next section.

### Proposed runbook (for CS01's decision; nothing here is implemented)

- If the grants were not applied (the locked collector finds neither 777 nor 778): clear with `VerifiedUnchanged`
  and `Absent`. No marker is needed. This works today after a restart.
- If the grants are durable: there is no supported path after a restart. Leave the root unresolved, and do not write
  the marker by hand. A reviewed path needs a Core change, which is Codex's to make if CS01 approves. For example: a
  marker writer that locks the unresolved root and its sealed grant set in its own transaction, without owning the
  generation, and binds the sealed receipt into the marker evidence.
- A partial, mixed or mismatched state: leave it unresolved and escalate, even if a review describes it exactly
  (CS01 #68 7429362201).
- CS01 chose a reviewed native restart path (#68 7429362201). Codex designs it; I test it on a disposable DB.

Evidence (all at `9db220b9`):
- recovery-marker suite: `/root/pb59-custody-db-evidence/rm3`, report sha256 `ffc309bd…`;
- mutant: `rmm2`, sha256 `9dcb68bf…`;
- re-runs after the proxy change: W4 106/0 (`w4d`, `c3aaac98…`) and clearance 72/0 (`gc3`, `277d125c…`).

## Partial and mixed sealed-grant sets (CS01 #68 7429362201): 23 cases, 402 checks, 0 failed; 3 contract gaps

CS01 ruled that a sealed set is materialized atomically. After a #190 attempt, a partial or mixed set therefore
means an intervening mutation or an unknown cause. Custody must be retained until a reconciliation is explicitly
authorized; a review that matches the rows is not enough.

Each case keeps its characterization of today's code, and those checks still pass. A separate `contract:` check
records what the contract requires. The runner reports it apart (`contract`, `contract_gaps`) and doesn't count it as
a harness failure.

| Case | Database state | Review | Today | Contract |
|---|---|---|---|---|
| `partial_review_describes_it` | 778 deleted | InInventory, Absent (Recovered) | cleared | **retain: gap** |
| `partial_first_missing_described` | 777 deleted | Absent, InInventory (Recovered) | cleared | **retain: gap** |
| `mixed_after_not_applied` | nothing applied; then 778 inserted with #190's exact values | Absent, InInventory (Recovered) | cleared | **retain: gap** |
| `partial_review_claims_both_absent` | 778 deleted | Absent ×2 | not cleared | retain: met |
| `partial_unchanged_without_marker` | 778 deleted, no marker | InInventory, Absent (Unchanged) | not cleared | retain: met |
| `partial_orphan_instance` | 778's inventory link deleted | InInventory, Absent | not cleared | retain: met |
| `partial_dangling_link` | 778's instance deleted | InInventory, Absent | not cleared | retain: met |
| `not_applied_no_marker_unchanged` | nothing applied | Absent ×2 (Unchanged) | cleared | cleared: met |
| `applied_then_both_removed_absent` | applied, then both deleted | Absent ×2 (Unchanged) | cleared | cleared: met |

The last row pins the verified-absent route that CS01 keeps. To the database, "both rows removed after an applied
COMMIT" is the same as "never applied". Nothing is duplicated either way.

**Prototype gate (test-only; not committed to Core).** The gate goes in `VerifyRows`: refuse unless every reviewed
candidate has the same disposition. It touches only the sealed-candidate comparison. An empty grant list is uniform,
so unrelated recovery flows are unaffected. With the patched header supplied through `--override`:
- all 9 contract checks are met;
- the only characterization changes are the 3 gap cases, each now retaining custody;
- the 72-check clearance suite still passes.

The gate itself is Codex's to write (CS01's instruction).

Evidence, at `89d59be1`:
- characterization: `/root/pb59-custody-db-evidence/rm5`, report sha256 `4c383c8c…`;
- prototype: `rmg2`, report sha256 `b819c43a…`. The patched header is kept beside its report, sha256 `6c405143…`.
- clearance suite with the prototype: 72/0, `gcg1`, sha256 `95060908…`.

## On #197 (`22769e48`): the exact gate meets the contract

Codex asked for the 23 cases to be rerun on the exact #197 header (#81). This branch merges #198 onto #197; the
headers under `src/` are byte-identical to `22769e48`. The suites are unchanged.

- **Recovery markers:** 23 cases, 402 checks. **All 9 contract checks are met; 0 gaps.** 9 characterization
  checks now fail, and only the expected ones: `clear_exit_status_0`, `cleared_durably` and
  `root_released_and_audited` in each of `partial_review_describes_it`, `partial_first_missing_described` and
  `mixed_after_not_applied`. Each now retains custody (Unconfirmed, root still unresolved, no audit row). These are
  exactly the 9 that flipped under my test-only prototype (`rmg2`).
- **Gate removed** (the disposition comparison replaced with `false`, through `--override`): 402 checks, 0 failed, and the same 3
  contract gaps as before #197. So the 9 changes come from the gate alone.
- **Clearance:** 6 cases, 72 checks, 0 failed.
- **W4:** 114 checks, 0 failed, including the #195 warning case.

So #197 does what the prototype did, with no other change in behaviour on these fixtures. The characterization
checks of the 3 gap cases describe the pre-#197 behaviour, so their expectations would change if #197 lands.

Evidence:
- recovery: `/root/pb59-custody-db-evidence/rm197a`, report sha256 `15d2a11b…`;
- gate removed: `rm197m`, `ea4879e4…`; mutated header beside it, `af326c3f…`;
- clearance: `gc197a`, `7fd77329…`;
- W4: `w197a`, `68f40bc2…`.

## Running

```bash
python3 tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```

```bash
python3 tests/pb59/grant_txn_db/grant_txn_db_mutants.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```

```bash
python3 tests/pb59/grant_txn_db/run_grant_clearance_acceptance.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```

```bash
python3 tests/pb59/grant_txn_db/run_recovery_marker_acceptance.py --root <new dir> --approval "owner-approved:<ref>" --allow-root-daemon
```
