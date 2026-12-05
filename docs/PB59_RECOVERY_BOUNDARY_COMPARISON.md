# AutoGear recovery boundary comparison

I recommend a dedicated transaction gateway for the first isolated
prototype. It can reuse the exact C++ journal decoder and inventory and
reference collectors exercised by the independent disposable tests.
An execute-only definer procedure can keep release credentials inside
MySQL, but would need a server-side proof equivalent to the complete
C++ verifier and an independently durable way to consume approval.
This recommendation is for Maintenance review. Both candidates are
still open. [Permissions design](PB59_RECOVERY_PERMISSION_DESIGN.md)
[Assignment](https://github.com/CosmicCuddle/Naxxramas-Server-Coordination/issues/81#issuecomment-7445055717)

## Evidence and common invariants

- The pinned native C++ restart transport exercised 106 disposable
  MySQL cases and 7,637 checks. A separate run of the journal readback
  passed 144 cases and 10,396 checks with scoped column SELECT. These
  tests establish existing proof and session behaviour. They do not
  establish production provenance or caller permissions.
  [Restart transport evidence](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/209)
  [Journal readback evidence](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/212)
- Both candidates must reject a writer-controlled journal unless the
  independent authority has authenticated the exact original custody,
  scope, root, epoch, sealed candidates, selected plan and bytes, and
  independently confirmed the commit of that execution. The isolated
  policy verifies record equality and age after authentication. It
  covers forged journal, wrong marker, cross-root claims, stale or
  replayed receipt, and uncertain witness. Authentication and spending
  use fixtures in that draft.
  [Common proof policy](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/216)

## Transaction and lock order

This is the target sequence for either prototype. Validate parity and
blocking behaviour against every cooperating writer before changing
the existing lock queries.

1. Authenticate the requesting operator and the trusted executor. Open
   a fresh dedicated connection to the authoritative primary and
   attest the account, active role, schema, strict mode, connection
   identity, restore timeline and both positive session lock bounds.
   The transaction owner rejects any existing transaction.
2. The independent authority atomically spends the exact approval for
   one execution and a fresh lease. Bind its purpose, review digest,
   operator, scope, root and expiry. The authority transaction finishes
   independently of the custody transaction. A spent attempt needs
   authoritative reconciliation before a new approval can be reviewed.
3. Start one read-write custody transaction under the attested owner.
   Acquire the shared store admission protocol's exclusive lock for
   installation and realm, then verify the store generation and
   restore epoch. Ordinary participating writers must be excluded
   through commit, including detached grant materialization.
4. Lock the exact unresolved root, active owner and original item keys
   in durable order. Check exact member counts, audit preconditions
   and any recovery child before proceeding. Read the sealed candidates
   and the branch-specific evidence under the same gate.
5. For restart release, check the exact prior marker and committed
   selected write set. Compare the bound digest and plan to the
   independent intent and witness for this timeline. Reread the whole
   inventory and every checked reference while holding the current
   lease. For both legacy purposes, use the applicable approved
   original/child evidence, sealed candidate rules and the same complete
   readback. A legacy path cannot substitute for a failed restart proof.
6. Apply the audit compare-and-set and the two scoped key deletes with
   exact counts under the verified lease. Recheck the operator,
   authority, lease and session settings immediately before committing
   once. Any query error, timeout, warning, mismatched count or loss of
   authority aborts the transaction and closes the lease. An uncertain
   acknowledgement enters read-only reconciliation.

Use the store gate already shared by writers and release, or validate a
replacement with all participating paths. A separate root lock alone
does not exclude an ordinary writer. Keep exclusive locking for
mutable keys and the gate. Evaluate shared locking reads on immutable
or protected evidence under that gate to avoid granting write
capability solely for a read. For a required exclusive read on a
SELECT-only table, prove the minimal internal privilege on the
supported versions. Keep broad table locks and store epoch or generation
mutation outside the execution identity. [MySQL locking reads](https://dev.mysql.com/doc/refman/8.4/en/innodb-locking-reads.html)

## Compare the trust and permission boundaries

| Question | Dedicated transaction gateway | Execute-only definer procedure |
| --- | --- | --- |
| Caller identity and privileges | Authenticated typed request. Operator, Worldserver and approval authority never obtain the gateway's MySQL credential or a raw connection. | Dedicated invoker with EXECUTE on the one reviewed operation. A database login alone cannot assert an application operator or any root. The routine resolves an independently authenticated claim bound to the caller and execution. |
| Custody transaction owner | A private process owns a fresh lease, runs the existing verifier and issues a fixed set of scoped statements. It controls commit, rollback and closure. | The reviewed routine must own the full transaction on a dedicated connection and reject pre-existing caller work before a transaction start. The error handler rolls back the whole operation. Prove the caller cannot drive another statement on the lease mid-proof. |
| Effective mutation rights | An isolated boundary connection gets exact evidence reads, column-limited audit UPDATE, and table-level DELETE on the two active key tables. The gateway enforces the root and exact membership. | A dedicated, non-login definer gets the same narrow internal objects and columns. The invoker gets no direct INSERT, UPDATE or DELETE on custody. Attest the exact definer, code, default/mandatory roles and privileges before opening admission. |
| Independent authority | The gateway can call a separate intent, witness and approval service. A consumed claim is usable once on the owned lease. The signing or issuing identity remains separate from all journal credentials. | Requires an independently authenticated claim and trusted evidence accessible to the routine. An authority mirror needs authenticated import, separate write privileges and restore-epoch fencing. Rollback of the routine cannot revive the spent approval. An EXECUTE grant alone supplies none of this. |
| Scope of equivalence | Reuse one C++ proof for restart and legacy with shared invariant checks. Test the boundary wrapper, lock order, fail-closed privilege map and authoritative status lookup. | Implement or share canonical digest checking, exact row and reference coverage, and both legacy rules in the trusted path. Differential-test it against C++ before it may release keys. A procedure that accepts an external proof result and only deletes keys is insufficient. |
| Failure and residual risk | A compromise of the gateway process or its privileged execution credential can bypass the process's root restriction. Isolate those credentials and keep approval and witness authority separate. | A faulty routine or compromised definer/provisioner can bypass the root restriction. The server-side surface limits direct use of caller credentials, but requires review of routine identity, role activation and transaction control. |

MySQL applies definer privileges during execution. The routine path
must attest the effective privilege set even if the invoker has only
EXECUTE. It must prove the connection is fresh before the routine
starts a transaction, as MySQL can implicitly commit existing work
when a new transaction starts.
[MySQL definer security](https://dev.mysql.com/doc/refman/8.4/en/stored-objects-security.html)
[MySQL transaction boundaries](https://dev.mysql.com/doc/refman/8.4/en/implicit-commit.html)

## Witness, replay and rollback

The inventory, links and readback-verified journal commit atomically
on the materialization lease. A separate trusted executor publishes the
witness only after definitive commit on that lease. A crash after
commit and before witness publication, or a lost acknowledgement,
leaves custody held. A later matching journal cannot recreate the
witness. Either candidate must treat an unavailable or conflicted
authority and a moved restore timeline as incomplete proof.

The spent approval is durable outside the clearance transaction.
Keep it spent across rollback, crash and application replay. The
definer option must demonstrate that a repeated invocation cannot
reuse a receipt from an earlier failed call, including on the same
connection. If its execution path relies on a private broker, include
that broker's trust, effective privileges and credential separation in
the comparison.

The status read uses a fresh read-only authoritative snapshot. Match
the exact purpose, audit/evidence digest, scope, restore epoch, root,
operator, original membership and key dispositions, plus the applicable
immutable marker, journal or child. A matched audit and release proves
durable success. Exact retained keys and definitive fencing of the
previous attempt prove still held. Anything incomplete stays conflicting
or unknown. Status cannot mint a witness or restore an approval.

Fence admissions, drain active executions and reconcile unresolved
roots before rollback or restore. Preserve the backed-up custody,
inventory, immutable evidence and independent authority and spent
records. A new attested restore epoch fences old approvals and witnesses
from new writes. Verify restored definitions and grants, including the
exact definer for the procedure candidate. Revoke obsolete execution
paths while fenced. Keep legacy direct release disabled.

## Review decision and next evidence

Review the gateway recommendation against the privilege needed for the
exclusive gate, the independent witness issuer and the one-shot spend
store. With an agreed choice, authorize an isolated prototype and have
Claude run the same differential cases for both legacy purposes and
restart. Include raw caller mutation denials, cross-root and cross-epoch
substitution, proof races, rollback after a partial write, a lost
acknowledgement, and a committed grant with no witness. Full native,
MySQL 8.4, crash/restart, backup/restore and failover tests remain separate
acceptance work. This design adds no credentials, grants, SQL or runtime
authority.
