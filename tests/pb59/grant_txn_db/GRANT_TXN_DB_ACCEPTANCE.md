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

## Results: 106 checks, 0 failed; 6 of 6 header mutants caught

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
