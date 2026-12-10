# Two-stage marker handoff sketch on a real MySQL 8.0.46

TEST-ONLY review and two-session evidence for CS01's Core #279 design draft. The subject is an inert fixture schema
sketch. This is not a real marker, not an issuer or authority fence, not proof of the complete verifier and not
release acceptance. Nothing under `src/` changes, and the pinned sketch is never edited.

## What is under test

Both files come from `16dfd713819f3ffa069212427df035c42f727761` (Core #279) and are blob-checked on every run:

| File | Blob |
|---|---|
| `tests/pb59/fixtures/mysql_marker_native/HANDOFF_CONTRACT.md` | `5fc8dc95e8876055fa0ccd2bf62af3d18030a79d` |
| `tests/pb59/fixtures/mysql_marker_native/schema.design.sql.in` | `8281280bace0835b81b51bb3eea13565a853fadf` |

The runner first checks the sketch text: it creates only `pb59_marker_handoff_fixture`, and has no grant, user,
role, routine, trigger, event, foreign key or real table name. It then loads the file verbatim as root into a
disposable server, and confirms five tables with no foreign keys, routines or triggers.

**Sessions.** Two synthetic accounts, with table grants chosen for this test only:

- `pb59_mh_issuer`: `SELECT, INSERT` on reservation and final authorization; `SELECT` on store and
  acknowledgement.
- `pb59_mh_worker`: `SELECT, UPDATE` on reservation and store (for `FOR UPDATE`); `SELECT, INSERT` on
  acknowledgement and effect; `SELECT, UPDATE` on final authorization (to consume it).

The worker's transaction is `REPEATABLE READ`. "Holding" means: `SELECT ... FOR UPDATE` on its reservation row by
primary key, `SELECT ... FOR UPDATE` on the store row, and its own acknowledgement insert. The thread identity
columns hold synthetic values; the active-event pin itself was covered by #277.

**Oracle.** A root connection reads rows, `performance_schema.data_locks`, `data_lock_waits` and
`information_schema.innodb_trx`, separate from what each session got back. Lock ownership is matched by InnoDB
transaction id, not thread id: on this server, a lock converted from another transaction's implicit insert lock is
reported under the waiting thread's id. Each case starts from `TRUNCATE`d tables, so no delete-marked index record
from an earlier case bounds a gap lock.

## Static review

1. **No cross-stage constraint.** The acknowledgement, final authorization and effect carry no foreign key or check
   against the reservation or each other. The contract says this is deliberate and that the routine must verify
   every link. The tests below show what the schema alone accepts.
2. **Format version is not bound.** `fixture_store` has `format_version`, but neither the reservation nor the final
   authorization carries one, so the contract's "exact scope/format/epoch/generation" cannot be checked against
   either stage's row.
3. **The final authorization reuses the reservation's spend.** Its unique `(ledger_instance, approval_id)` and
   thread-identity keys are the reservation's. Purpose separation between the two permits comes only from the
   separate table and `permit_id`; there is no own final spend and no phase column.
4. **Consumption is a mutable flag in an issuer-owned row.** The worker needs `UPDATE` on that table, and nothing in
   the schema stops the flag being cleared again.
5. **`CHECK (permit_id != reservation_id)` is per row only.** A permit id may equal another reservation's id.

## Cases

- **handoff_commit:** Worker holds; issuer reads reservation and store plainly, inserts and commits its authorization;
  worker finds it, consumes it, inserts the receipt and commits. Result: issuer never waits (0.02 s) and holds only an
  `IX` on the authorization table; one receipt, authorization consumed, no locks left.
- **handoff_rollback:** Same, worker rolls back; a new worker transaction then consumes the same authorization. Result:
  Nothing kept after rollback, authorization unconsumed; the retry consumes it and commits one receipt.
- **worker_disconnect:** Root kills the worker after it consumed and inserted the receipt. Result: everything rolled
  back, no lock left.
- **premature_locking_read_blocks_issuer:** On an empty authorization table, the worker's `FOR UPDATE` look-up of its
  authorization runs before the issuer inserts. Result: worker holds `X` on the supremum of `reservation_id`; the
  issuer's own insert and an unrelated reservation's insert both wait on it (`INSERT_INTENTION`); a reservation insert
  does not; both finish once the worker ends.
- **premature_locking_read_gap_range:** Same, with committed neighbour authorizations at reservation ids `0x10...`
  and `0x30...`. Result: the worker holds `X,GAP` up to `0x30...`; an insert for `0x40...` completes, the insert for
  its own `0x20...` waits.
- **uncommitted_authorization_commit:** Issuer inserts without committing; worker's locking read. Result: worker waits
  on the issuer; after commit it sees 1 row.
- **uncommitted_authorization_rollback:** Same; issuer rolls back. Result: worker sees 0 rows and now holds `X` on the
  supremum; a fresh authorization insert waits on the worker until it ends.
- **uniqueness_and_checks:** Duplicate and out-of-range rows in each table. Result: every unique key gives 1062 and
  every CHECK gives 3819; a permit id equal to another reservation's id is accepted.
- **concurrent_duplicate_commit / _rollback:** Two issuers insert for the same reservation. Result: the second waits on
  the first; it gets 1062 after a commit, succeeds after a rollback.
- **cross_stage_identity_not_enforced:** Authorizations that differ from their reservation in one shared column each,
  one with no reservation, acknowledgements and a receipt with no linkage. Result: all stored. The test's own linkage
  query, as a locking read in the worker, rejects each of the 12 and accepts the matching row.
- **double_consume_commit / _rollback:** Two workers consume the same authorization. Result: the second waits; after a
  commit its conditional update changes 0 rows, after a rollback 1. After a commit, the worker can set `consumed` back
  to false.
- **issuer_locking_read_waits:** Issuer reads the held reservation `FOR SHARE`. Result: waits on the worker until it
  ends.

## Findings

1. **Gate 3 holds for plain issuer reads and the issuer's insert.** While the worker held its reservation and store
   row locks and its uncommitted acknowledgement, the issuer read the reservation and store without waiting, could
   not see the acknowledgement, and inserted and committed its authorization at once. It locked nothing but its own
   table. A locking read by the issuer on a held row does wait, so the issuer must use consistent reads only.
2. **A stale snapshot is insufficient, as the contract says.** The worker's repeatable-read snapshot, taken before
   the issuer committed, never shows the authorization, even after a locking read in the same transaction has seen
   it. Only the current locking read does.
3. **Sketch hazard: an early or retried locking read by the worker blocks the issuer.** If the worker's
   `FOR UPDATE` look-up of its authorization runs before the issuer's row is committed, it returns nothing and keeps
   a next-key or gap lock on the `reservation_id` index. That lock blocks the issuer's insert of exactly the
   authorization the worker needs until the worker's transaction ends. The same lock is left when the worker waited
   on an uncommitted issuer insert that was then rolled back. On an empty or sparse table the lock covers the
   supremum or a wide gap, so other reservations' authorizations wait too. This is not foreign-key blocking; the
   sketch has none. It follows from the contract's own requirement of a current locking read under repeatable read.
4. **Uniqueness and checks behave as written**, including under concurrency, and each removed constraint is caught by
   the mutants below. Cross-stage identity is not enforced by the schema at all, so the routine's linkage check is the
   only guard. An all-columns linkage predicate under a locking read is sufficient to reject each tried mismatch.
5. **A conditional update prevents double consumption, but consumption is not monotonic.** A second concurrent
   consumer waits and then updates 0 rows. A rolled-back attempt leaves the authorization reusable by a later worker
   transaction, and the worker account can clear the flag after a commit.
6. **A disconnected worker leaves nothing behind**: receipt, acknowledgement and consumption roll back and no lock
   remains.

## Proposed test-only correction (not applied to the sketch)

Finding 3 needs no schema change, but it does need a protocol rule and an acceptance case in the contract, for
example:

- The worker performs exactly one locking read of its final authorization, and only after it has been told that the
  issuer's insert committed. An empty or mismatched answer ends the worker's transaction with a rollback; the worker
  never waits for, polls or retries the authorization inside the transaction that holds the store lock.
- Gate 3 adds the two cases above as refusals to keep: a premature locking read, and a locking read that waited on a
  rolled-back issuer insert, each followed by an issuer insert that must not be left blocked behind a live worker.

Looking the row up by `permit_id` instead would not avoid it: a missing primary-key match under repeatable read also
leaves a gap lock that the issuer's insert has to pass. That variant is not run here.

## Sketch mutants

`mh_mutants.py` loads scratch copies of the pinned sketch with one constraint removed. A mutant counts as killed only
when the run exits 1 with FAIL lines.

| Mutant | Constraint removed | Killed by |
|---|---|---|
| `no_authorization_reservation_unique` | authorization `UNIQUE (reservation_id)` | duplicate reservation stored; gap range widens |
| `no_authorization_spend_unique` | authorization `UNIQUE (ledger_instance, approval_id)` | duplicate spend stored |
| `no_authorization_event_unique` | authorization thread-identity key | duplicate event stored |
| `no_permit_reservation_check` | `CHECK (permit_id != reservation_id)` | permit equal to its reservation stored |
| `no_reservation_spend_unique` | reservation `UNIQUE (ledger_instance, approval_id)` | duplicate spend stored |
| `no_ack_primary_key` | acknowledgement primary key | second acknowledgement stored |
| `no_effect_permit_unique` | receipt `UNIQUE (permit_id)` | second receipt for one permit stored |
| `no_effect_review_unique` | receipt `UNIQUE (..., review_digest)` | second receipt for one review stored |
| `no_operator_length_check` | operator length check | empty operator stored |
| `no_consumed_domain_check` | `consumed IN (0,1)` | `consumed = 2` stored |

All 10 are killed. Without the authorization's `reservation_id` key the worker's look-up has no unique index to
use, and its locking read then also blocks an insert outside the gap it held before: the key both refuses
duplicates and narrows finding 3's lock. A first final mutant run (`mh-fm1`, 10 / 10) killed that mutant through the
gap-range case only, because the duplicate-reservation row also reused the spend and was refused by the spend key;
`dadb90bf` adds a duplicate that only the reservation key can refuse, and `mh-f2`/`mh-fm2` are the complete reruns.

## Final runs

From the harness at `dadb90bf`, with the pinned files read from `16dfd713` and hash-checked.

| Run | Exit | Result | Evidence sha256 |
|---|---|---|---|
| `mh-f2` | 0 | 306 checks / 0 failed, 15 cases | report `e9149fdf…f2f6` |
| `mh-fm2`, sketch mutants | 0 | 10 / 10 killed | log `b4346ee5…a7ea` |

Checks by class: SESSION 216, ORACLE 78, HARNESS 12. `mh-f1` (305 / 0) ran the same suite before `dadb90bf`.

## Limitations

- One server version (8.0.46). MySQL 8.4 is a separate decision.
- Inert sketch only. The future lock, final and issuer routines, their linkage checks and the real nine-column
  marker are not tested; the locking reads and linkage query here are the test's own.
- The issuer is a synthetic session. No real independent authority, fence or verifier proof is established.
- Thread identity columns are synthetic; the session's actual event is not compared here.
- The accounts' grants are test choices, not proposed production grants.
- No real custody or character tables, production routines or grants, dependencies, worldserver build or CI.
