# AutoGear recovery permissions and provenance

This design is for review. It covers the restart and legacy clearance
paths. [Maintenance decision](https://github.com/CosmicCuddle/Naxxramas-Server-Coordination/issues/68#issuecomment-7440166192)

Core #209 demonstrated that an actor holding the journal writer's
database privileges could produce internally consistent format 2
evidence that led to a marker and clearance. Core #210 checks the
staged journal bytes and inventory before materialization commits.
Clearance also needs proof from an authority outside the journal writer.
The native clearance transport's current SQL allowlist constrains the
adapter. It gives no row-level protection against direct use of its
database login. These are release gates.
[Disposable MySQL results](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/209)
[Journal readback](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/210)

The subsequent disposable run verified the staged-journal readback
with only the documented evidence-column SELECT. It reported 144
cases and 10,396 checks. That result covers stored-value drift and
read privilege failures. Independent provenance and trusted-boundary
acceptance remain open. [Readback acceptance evidence](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/212)

## Materialization provenance

Use independent records for intent and actual commit. Both use typed,
versioned canonical bytes with distinct purposes. Verify their issuer
and key or authority version against the reviewed trust configuration.

1. An independent authority registers a one-use materialization intent
   before any write. It binds installation, realm, restore epoch, root,
   owner and original custody stamp, allocator and exact sealed candidate
   receipt, plan identity, ordered selected GUIDs and exact canonical item
   values and links. The record carries the expected journal digest and
   an expiry. The original custody history and the server-side approved
   plan provide the inputs. The journal writer cannot create or modify
   this authority record.
2. An isolated materialization executor claims the intent atomically in
   the authority store and binds it to one authenticated execution. It
   checks expiry at claim and records the claim time. Later recovery
   verifies that claim without treating an expired intent as fresh.
   The executor's authority is unavailable through its database login. It
   owns the admitted physical database lease, checks the intent against
   the locked root and seal, and observes the item and journal writes
   and the pre-commit readback. The writer's database principal and the
   approval callers have no ability to publish a commit witness.
3. After acknowledged durable commit on that lease, the trusted executor
   records an authenticated commit witness with the independent authority.
   The witness binds the consumed intent identifier, execution identifier,
   exact scope, root, sealed receipt, stored journal digest and configured
   authoritative database timeline. It is generated from the owned
   execution and acknowledged result. A separate service that only
   observes matching database rows after the fact cannot supply this
   witness. The executor closes its lease on an uncertain outcome.
4. Marker recording and restart clearance load both independent records
   while validating the exact locked journal, seal and root on their own
   attested database lease. Each operation verifies the issuer, purpose,
   timeline and complete equality of the authority evidence. Each also
   repeats the full applicable inventory and reference proof. A matching
   hash or writer-supplied serial alone grants no authority.

The journal transaction is atomic. Publishing the independently
authenticated witness is a separate durability step. A crash after
commit and before witness publication therefore retains custody. A
lost acknowledgement, missing witness, untrusted issuer, restore
timeline mismatch or conflicting readback requires reviewed manual
reconciliation. Manual reconciliation cannot fabricate old materialization
witnesses or use the legacy path to release a mixed grant. A design for
recovering verified commit provenance after witness loss needs its own
review and evidence. An administrator or compromised trusted executor or
issuer can subvert the guarantees of the authority they control. A
compromised writer database login alone must be unable to create either
trusted record.

## Approval and trusted release

The caller submits a verified operator session, the exact scope and root,
the purpose, and an opaque approval identifier. The trusted boundary
loads the approved evidence. It does not accept SQL, rows to delete,
an asserted result of verification, a role name to adopt, or a connection
supplied by the caller.

The approval authority binds the operator, purpose, version and expiry,
exact original and active-key evidence, expected whole inventory,
and the applicable sealed candidates, child evidence or restart marker
and authenticated journal. Distinct approvals are required for marker
recording and for release. The approval authority durably records an
atomic one-use spend independently of the custody transaction. Bind the
spend to a single authenticated executor and lease for that attempt.
Neither an error nor rollback restores that approval. Retransmission and
parallel use of the same approval are refused. A new approval may be
issued only after authoritative reconciliation of the previous attempt.

The trusted boundary owns a fresh, positively bounded, nonreconnecting
primary lease. It checks the active role, account, strict mode, approved
schema and both lock timeouts before proof and before commit. It takes
the same exclusive store gate used to exclude admitted writers. Under
that gate it locks and checks the current generation and restore epoch,
exact unresolved root, active owner and full original key membership.
It checks child cardinality including unexpected legacy children,
authenticates the purpose-specific evidence, and performs the complete
inventory and cross-owner, gift, mail and auction reference readback
on that same lease. A grant candidate or protected original may appear
only where the applicable proof permits it.

| Clearance purpose | Additional proof required |
| --- | --- |
| Legacy verified unchanged | Existing no-child and exact original proof. For sealed candidates require verified absence from all checked rows and references. |
| Legacy verified recovered | Exact linked in-uptime recovery child, receipt and save sequence, original and child membership and full recovery evidence. Preserve the existing all-absent or fully recovered disposition rules and mixed-set hold. |
| Verified restart recovered | No legacy child. Exact prior immutable marker, independent materialization intent and commit witness, locked format 2 journal and freshly approved inventory. Every selected row must match its committed payload and every unselected candidate must be absent. |

Only after the applicable proof succeeds, write the scoped root audit
and remove the exact active item and owner keys in one transaction.
The audit compare-and-set and both deletes must affect their exact
expected counts. Recheck the authenticated executor, operator and lease
before acknowledging commit. Preserve custody history, marker, journal
and inventory. A timeout, warning, changed evidence, wrong count,
authorization loss or failed statement closes the lease and rolls back
any incomplete transaction. An unknown acknowledgement records uncertainty
and does not retry. Every legacy entry point must use this same boundary,
including the verified-absent route. The dormant direct mutation path
cannot be an alternate production entry point.

## Proposed permission split

| Identity | Allowed through the proposed boundary | Direct database access |
| --- | --- | --- |
| Operator or automated caller | Request a single reviewed operation or query its status | No custody table writes, grant administration, raw database session or boundary credential |
| Approval and witness authorities | Issue authenticated intent, witness, approvals and spent records for their assigned purposes | Isolated authority store only. Read-only authenticated evidence interfaces as required. No custody or inventory mutation |
| Grant materialization writer | Authorized materialization and same-transaction readback | Exact existing item and link inserts and proof reads. Journal evidence-column SELECT and INSERT only. No journal UPDATE or DELETE and no marker or custody-release writes |
| Marker recorder | Validate independent evidence and append one marker for the exact root | Through the reviewed boundary. Proof reads and marker INSERT only. No journal writes, marker UPDATE or DELETE, or release authority |
| Trusted clearance execution identity | The one audited release after full proof | Proof reads, UPDATE of the root audit columns only, DELETE on the two active key tables only. Credentials are unavailable to callers and other services |
| Status reader | Authenticated, root-bound reconciliation | Read-only authoritative snapshots through a separate identity. No approval minting, spend, marker or clearance authority |
| Provisioner | Install and attest the reviewed definitions and role manifest while fenced | Separate owner-approved administrative role. No operational login inherits provisioning privileges |

MySQL privileges accumulate across account, table, schema, column and
role grants. DELETE is table-scoped at its narrowest. The trusted
clearance execution identity's DELETE capability therefore covers more
rows than a request, and is restricted by the trusted transaction
boundary. Test the effective grants, including underlying logins, default
and mandatory roles, dynamic privileges and inherited grants. The Worldserver,
updater and legacy operator must have no alternate way to mutate the
journal or release keys. [MySQL GRANT reference](https://dev.mysql.com/doc/refman/8.4/en/grant.html)

Some current proof statements use `FOR UPDATE` on tables whose evidence
readers should have SELECT only. MySQL requires an additional privilege
for these exclusive reads. Keep the exclusive store gate under the
trusted boundary and validate which immutable or protected proof rows can
use `FOR SHARE` under that gate. Use the same store gate for legacy and
restart paths and all cooperating writers. The reviewed design needs a
proven least-privilege way to acquire an exclusive lock on that gate
without granting UPDATE on the store's epoch or generation to callers.
Verify exact statement privileges and lock order on both supported MySQL
versions before adopting either option. [MySQL locking reads](https://dev.mysql.com/doc/refman/8.4/en/innodb-locking-reads.html)

## Boundary options for review

| Option | Enforcement | Design work and residual risk |
| --- | --- | --- |
| Dedicated privileged transaction gateway | Expose fixed typed operations over an authenticated private interface. The gateway independently reads spent approval, intent and witness, owns the only privileged connection, runs the complete locked proof and issues the scoped audit and key release. | Reuses the existing C++ verifier. Requires isolation of the gateway account, credentials and process from callers and from Worldserver, plus its own fencing and drain. Compromise of that privileged process can bypass the root restriction. |
| Purpose-bound MySQL definer procedure | Give the dedicated request identity EXECUTE on only the reviewed operation. The routine resolves the exact spent approval and validates authoritative evidence available to the server, locks and verifies every applicable row, then performs the audited release as a least-privilege definer. A caller cannot choose a root beyond the authorized request. | The complete proof must run at the trusted boundary under one transaction. Translating C++ canonical values and verifying independent authority records requires equivalence tests. A procedure that receives a caller-supplied proof or only wraps the writes is insufficient. The definer is a dedicated identity without an application login or administrative authority, and its privileges and object lifecycle need attestation. |

For either option, approve a single owner for the custody transaction.
Reject a connection with pending caller work. Permit no nested start,
implicit commit, dynamic SQL or caller-controlled execution after a
partial proof. A procedure must fail closed when it cannot establish
transaction ownership, a single-use lease binding, full evidence parity,
or an explicit rollback on every error. Select a boundary after
Maintenance reviews the proof and grant model.
[MySQL definer security](https://dev.mysql.com/doc/refman/8.4/en/stored-objects-security.html)
[MySQL implicit commits](https://dev.mysql.com/doc/refman/8.4/en/implicit-commit.html)

## Lost acknowledgement and lifecycle

Authenticated status lookup uses a fresh read-only lease, one
authoritative consistent snapshot and the original approval or attempt
identifier. Match installation, realm, epoch, root, exact audit
resolution, operator and evidence digest, exact original and active-key
dispositions, and the relevant immutable journal, marker or child.
The status reader has three outcomes.

| Outcome | Required observation |
| --- | --- |
| Matching durable success | Complete matching audit and immutable evidence, with the exact expected keys released from that root. |
| Still held | Exact unresolved root, custody keys intact and no matching or partial release audit, after the prior execution is fenced and conclusively finished. |
| Conflicting or unknown | Incomplete or inconsistent rows, changed timeline, unknown or still-active execution, unresolved backup divergence, or missing authority evidence. Hold and escalate for review. |

Status lookup never consumes, issues or restores an approval. A cleared
timestamp alone cannot establish success. Reconciliation uses the
authoritative primary, with verified fencing and history after failover.

Before enabling a reviewed design, close admissions and drain all old
operator sessions. Attest effective privileges, indexes, InnoDB tables,
expected definitions, absence of unreviewed triggers, immutable
evidence and role isolation on the primary. For the procedure candidate,
verify the exact routine body, definer existence and grant manifest before
opening the gate. The provisioner must fence and drain before replacing
or rotating a routine or definer, then attest its replacement and remove
obsolete invocation paths. Keep definer objects and account definitions
together so restore cannot silently adopt a stale or orphaned definer.
Fence and drain before restore, upgrade or rollback. Keep a coordinated
backup of custody and inventory together with the independent authority
records, keys and spent state. Restore
under a new attested restore epoch, reject earlier authority for new
writes, and reconcile unresolved roots and spent approvals with their
archived timelines. Restoring an older snapshot must never revive an
old approval or publish a witness on the new timeline. Rollback closes
admission, reconciles outstanding attempts and preserves evidence.
Keep prior direct mutation routes disabled and retain spent approvals.

## Disposable acceptance

- Prove that raw table DELETE, audit UPDATE, role escalation and
  cross-root requests fail for each caller, including legacy sessions.
- Prove that a journal that agrees with current inventory but lacks an
  independent witness cannot produce a marker or clearance. Exercise
  wrong purpose, actor, epoch, root, selected payload and replay.
- Exercise unexpected recovery children, missing or mixed grants,
  altered originals and references, stale locks, changed settings,
  proof interruption and approval races across separate sessions.
- Exercise both ambiguous commit outcomes, missing witness publication,
  read-only status reconciliation, crash/restart, failover and restore.
  A failed attempt consumes its approval and makes no partial release.
- Verify effective grants and lock behaviour on real disposable MySQL 8.0
  and 8.4. Before any live work, submit the selected design, exact test
  evidence, grant manifest and recoverability plan to Maintenance.
