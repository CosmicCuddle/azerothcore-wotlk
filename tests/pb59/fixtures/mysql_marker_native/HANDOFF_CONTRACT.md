# Two-stage native restart marker handoff (design checkpoint)

Status: isolated review draft; no SQL or application operation is enabled.
Parent: Core #277 at 6944ea9163a96ca85b40e294618bb0acefc666b0.
Owner: CosmicCuddle. Preserve existing custody and inventory proof semantics.

## Why the current E4 fixture cannot be reused unchanged

The current fixture `mysql_e4/schema.sql.in` has blob
`the exact parent revision (see schema path below)`. Its e4_permit has both a unique (ledger_instance,
approval_id) key and a unique (server_uuid, connection_id, thread_id,
transaction_event_id) key. The paired operation consumes one permit and
inserts an inert effect. It does not establish a store lock that remains
held for a subsequent independently authorized final mutation.

The native marker path requires two distinct stages on the same active
worker transaction. Reusing the same permit, issuing two rows into
e4_permit, or mutating the original reservation from another connection
while the worker locks it is not a valid integration.

## Native mapping (unchanged proof predicates)

| Stage | Existing source responsibility | Required protected equivalent |
| --- | --- | --- |
| Admission | MySqlRestartGrantLease::Admit authenticates retained evidence and spends the approval independently before BEGIN | Newly acknowledged spend, current external fence; reservation alone grants no write authority |
| Open | BeginRestartRecovery, session settings, physical thread | Pin the active event and reviewed root generation, preserve exclusive ownership |
| Store lock | RestartGrantMarker::Record compares LockStore result to request.root.generation | Fixed lock CALL, exact scope/format/epoch/generation, transaction-local acknowledgement |
| Original proof | LockGrantOriginals, CountChildren, IsRecorded | Preserve every current locking read; prove any changed locking semantics before adoption |
| Materialization | VerifyLockedContents, ReadLockedGrantSelection and VerifyInventory | Complete journal, plan, selected rows, original inventory and prohibited-reference verification under the held transaction |
| Final handoff | InsertMarker follows the successful complete verifier | Independent issuer validates exact retained proof and held lease, authorizes only the immutable marker row for this reservation |
| Commit | Existing status distinguishes unconfirmed and recorded | Exact final response, same event, held authority fence and commit acknowledgement; uncertain outcome requires independent settlement |

Relevant files on the parent pin:
- src/server/game/Entities/Player/PB59RestartGrantMarker.h
- src/server/game/Entities/Player/PB59MySqlRestartGrantMarker.h
- src/server/database/Database/Implementation/PB59MySqlCustodyConnection.h
- tests/pb59/fixtures/mysql_e4/schema.sql.in
- tests/pb59/fixtures/mysql_e4/operation.sql.in
- data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in

## Proposed isolated data ownership

The accompanying DDL is only an inert fixture schema sketch. It has no
grants, routines, production table references or migration hooks. Review
its exact definitions before writing a disposable test runner.

- Reservation: independent issuer, immutable scope, original spend and
  exact worker physical transaction. One reservation per spend and event.
- Lock acknowledgement: worker transaction, created only by the future
  fixed lock routine after acquiring the store lock. Retained in that
  transaction until completion. This row is not proof visible to the
  independent issuer before commit.
- Final authorization: separate issuer-owned row; exact reservation,
  complete proof digest and exact immutable marker row identity. No FK,
  trigger or issuer lookup requiring a lock on the worker-held
  reservation/acknowledgement row. The worker must check the full linkage
  under its transaction before consuming it. No implicit reliance on
  foreign-key absence for correctness.
- Inert effect: fixture only, records identity without touching custody
  keys, character inventory or the real marker table.

The issuer must not accept a caller boolean as evidence of successful
native verification. A canonical final handoff and independently verified
authority and held-lock evidence must be implemented. A proof digest
column does not define the encoding or establish that evidence. The
initial and final permits must be separate and purpose/phase bound.
The final authorization must be visible to the worker via an appropriate
current locking read; a stale repeatable-read snapshot is insufficient.

## Mandatory acceptance before real marker SQL

1. Validate native proof equivalence and exact lock ordering against every
   ordinary custody and journal writer. No relaxation of the exclusive
   store lock or missing-row protection without evidence.
2. Establish how the issuer authenticates the completed verifier and
   independently observes the active event, current fence, and held
   store lock. Do not require it to read an uncommitted acknowledgement.
3. Verify issuer final insert can complete while the worker holds the
   reservation and store locks, with no FK-induced blocking or deadlock.
4. Verify wrong event/scope/spend/epoch/fence, premature or missing final
   authorization, duplicate authorization, expired permit, altered proof,
   failed commit and disconnected worker all refuse or remain unconfirmed
   as appropriate. Verify both actual database effects and retained holds.
5. Verify exact generation scalar then exact one-row completion scalar,
   transaction continuity, committed effect and no unexpected statements.
6. Only after these gates, implement the real immutable nine-column
   marker insert and compare its resulting row and timestamp through the
   existing independent recovery status observer. No clearance, inventory
   writes, release of active keys, raw DML fallback or new live grants.

No production or disposable database was touched in this design step.
Do not load the sketch into a real server. No release acceptance.
