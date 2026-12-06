# Isolated restart recovery gateway prototype

The draft runs the existing `RestartGrantMarker` and
`RestartGrantClearance` gates through the same one-attempt gateway.
Production use requires a separate decision.
[Maintenance scope](https://github.com/CosmicCuddle/Naxxramas-Server-Coordination/issues/68#issuecomment-7445324052)

## Interfaces for independent tests

| Interface | Contract |
| --- | --- |
| `RestartRecoveryGateway<Authority, Lease>::Run(GatewayRequest)` | Accepts a typed purpose, exact scope and root, and opaque approval ID. Trusted infrastructure is supplied at construction. Returns `Refused`, `Unconfirmed`, `RecordedDurably` or `ClearedDurably`. |
| `RestartGatewayAuthority::Spend(request, execution)` | Returns an independently durable, globally once-issued `PreSpentRestartReview`. Authenticate the materialization intent, commit witness and prior marker witness before returning. Bind the receipt to the already attested execution. |
| `RestartGatewayAuthority::VerifyReview(issuer, canonicalBytes, signature, auditDigest)` | Verify the allowed issuer, key version and signature on exactly these bytes. Verify that SHA-256 of the same bytes equals the audit digest. The standalone lifecycle mock checks exact approved values. |
| `ConfirmTerminated(ExecutionLease)` | Independent authority check after acknowledged commit. Confirm the exact execution has terminated and is fenced. A local closed flag alone is insufficient. |
| `RestartGatewayAuthority::PublishMarker(AcknowledgedMarker)` | Publish the exact marker, its spent approval ID and timeline only after acknowledged commit and independent termination proof. Publication failure returns `Unconfirmed`. |
| `RestartGatewayLease` | `TryClaimOwner` atomically claims the physical lease once for its lifetime. Attest the dedicated identity before starting a transaction. Derive the live local executor, timeline, connection, operator and trusted time. Recompute the journal digest from exact bytes on the same locked transaction as the inventory collector. Close without retry. |

The opaque approval ID addresses the durable spend. The canonical
review digest becomes the existing Core request approval, marker
`review_digest` and final clearance audit evidence digest. These
values may differ. The encoding fixes the version and restart purpose,
issuer and key version, exact operator and original stamp, ordered
sealed items, selected journal digest and plan, and the previous marker
where applicable. It includes all typed inventory values as item-keyed
rows, with distinct SQL NULL and present encodings. The version fixes
the existing complete reference scan and requires absence of external
references.

Canonical integers use their fixed-width little-endian representation.
Byte arrays keep their fixed widths. Variable strings and lists carry
32-bit lengths, and optional columns carry a one-byte presence tag.
The field order is `EncodeRestartReview` and the existing inventory
column tuples. Original and sealed member orders stay as approved.

## Ordering and hold

1. Attest the private lease. Spend the approval and verify the signed
   review before opening the custody transaction. All independent
   authority reads complete outside the database lock.
2. Open the same lease and get the store lock. Existing Core verifies
   root, originals, child absence and seal. It reads the journal and
   prior marker where applicable. The gateway compares the selected
   journal and authenticated intent/witness on this exact root and
   timeline, with no authority service I/O under the lock.
3. Existing Core performs its complete inventory and reference proof.
   The gateway checks the lease, clock and operator continuously.
   Core runs the marker INSERT, or the single audit update and exact key
   releases, and commits once. A missing or uncertain acknowledgement
   stays unconfirmed, with no implicit retry. Closure follows all exits.

The separate marker witness prevents a raw row standing alone from
authorizing release. Independent publication can fail after the marker
has committed. Retain custody in that case and reconcile the exact
state before issuing any new approval.

Both gateways reject concurrent calls on the same object before opening
the backend. Two objects that reference the same backend must share
one lease owner claim. A losing caller leaves the winner's provider
request and lease alone. The deterministic fixture blocks the winner
in its first spend to test both cases.

## Legacy parity

`RecoveryGateway<Authority, Lease>::Run` routes one typed attempt to
the same private lease and independent authority interfaces. Both
legacy purposes use `SpendLegacy` and the distinct
`EncodeLegacyReview` domain, then run existing
`WholeInventoryClearance` on the guarded session. The same authority
store must enforce one-use IDs across `Spend` and `SpendLegacy`.

With the exclusive store gate and existing root and child history checks
complete, the legacy verifier reads the restart marker, grant journal
header and grant journal members for the exact root. These three fixed
queries use shared locking reads. Any row, missing permission, or
incomplete result refuses the fallback. An old-epoch artifact for the
same root also blocks it.

`ClearUnchanged` preserves the existing verified-absent and no-child
rules. For `ClearRecovered`, the pre-spent review also requires an
independently authenticated `AcknowledgedLegacyChild` with the exact
root, child, receipt, save sequence, timeline and canonical inventory
observed after the acknowledged recovery execution. A row written by
the journal principal alone cannot authorize legacy release. The Core
verifier still checks the exact seal, whole inventory, references and
mixed-set rule on the locked lease.

## Status and startup

`RecoveryStatusReader::Inspect` returns `MatchingDurableSuccess`,
`StillHeld` or `ConflictingOrUnknown`. It requires independently
authenticated attempt evidence and exact terminal fencing before and
after its one authoritative read-only snapshot. Match the requested
root and timeline, original membership, relevant immutable journal,
marker or child, and exact audit and keys. A status observation cannot
issue an approval or publish a marker witness.

`AuthenticateRecoveryStatusAttempt` reconstructs the expected attempt from
retained signed records for all four purposes. It checks the requested
root, purpose and opaque approval ID against the signed spend, verifies the
operator review under a separately pinned key, and checks the review
against the signed journal or legacy child evidence. The legacy child
check includes the exact canonical inventory. The spend's historical time
window stays signed, so a valid past spend can be inspected after expiry.
The status owner must still authorize the caller and prove the execution
terminal under the current fence.

`DurableRecoveryStatusSource` connects that verifier to the exact spend
read in `DurableApprovalLedger` and to `RecoveryStatusReader`. A source
accepts one request under its configured purpose, pinned keys and fence.
It rejects a missing, conflicting or unreadable receipt before opening
the primary snapshot. An exact pending or settled receipt can be
inspected. The source verifies the original fence around evidence
retrieval, the ledger read, both terminal checks and snapshot handoff.
The trusted owner still provides caller authorization, immutable
evidence retrieval and the native read-only observer. It keeps the
original fence held through durable reconciliation.

`ReadNativeLegacyRecoverySnapshot` supplies the native consistent
snapshot for `ClearUnchanged` and `ClearRecovered`. It reads the exact custody store epoch,
original root and ordered members, separate active keys and the
clearance audit. It requires absence of restart marker and both
grant-journal tables' rows for that root. Unchanged requires absence of
any child. Recovered requires one exact linked child with the observed
receipt, save sequence and ordered members, with no child audit or
active custody keys.
It borrows one authenticated read-only observer under the original
status fence. The trusted owner must finish that snapshot before
handing off the observation.

`ReadNativeRestartRecoverySnapshot` uses that same observer for
`RecordRestartMarker` and `ClearRestart`. It requires no recovery
child and reads the sealed candidates, exact format-2 header and
ordered journal payloads from the original root. It recomputes
SHA-256 over those bytes. A matching stored digest still needs to
match the independent materialization record. The reader observes
the marker or confirms its absence. The classifier decides whether
absence means an unrecorded marker or conflicts with an approved
clearance. This observation has no marker publication authority.

`MySqlRecoveryStatusSession` owns the dedicated observer for either
native snapshot. It shares connection attestation and rollback with
startup. The session pins the schema, server UUID, effective account and
role, connection and Performance Schema thread, and rejects a connection
ID that matches the worker. It checks all ten custody tables are InnoDB
base tables and reads the chosen status path at REPEATABLE READ in one
read-only transaction. It closes on every outcome. A complete observation
requires the same physical observer at rollback and the original fence
after closure. Caller authorization and independent worker termination
still come from the trusted runtime owner.

`CallerBoundRecoveryStatusProvider` takes the caller identity from its
trusted authenticated session source. The request contains the original
root, purpose and opaque approval ID. The independently held read grant
binds those fields to the caller principal and session, a revision, and
an exclusive expiry. The provider requires the current caller, original
fence and exact unexpired grant before and after retrieving retained
evidence. An absent grant, changed record or denied read shuts that
provider for the rest of the inspection. A current read grant can
authorize inspection of a valid historical spend whose approval expired.

The retained bundle is the signed review and spent receipt, with the
legacy child witness or restart intent, materialization and marker
witness where applicable. The existing verifier checks those signatures
and the independent immutable receipt in the approval ledger. The caller
identity is separate from the operator ID in that historical record.
The repository contains the ledger, record encodings and gateway
verifiers. Worldserver still needs a trusted caller session source,
current grant source and retained evidence reader.

`MySqlRecoveryStatusOwner::Inspect` connects the ledger-backed source,
the existing `MySqlRecoveryFence` and the separate native status observer.
The caller-bound authority authorizes the exact request before it releases
any retained signed evidence. It rechecks access around the terminal
observations and snapshot. The physical observer must have tracked the
exact worker before BEGIN and have a different connection ID from the
status observer. There is no substitute for a missing binding or lost
terminal observation. The owner's status connection is closed even if
authorization or ledger verification fails before starting a snapshot.
The caller-bound authority, independently retained terminal evidence across
process restarts, and the Worldserver entry point still require integration.

`MySqlRecoveryFence::ObserveTermination` exports the captured worker and
observer identities only when its original pre-BEGIN observer positively
confirms that the worker is absent. The attester can bind this observation
to the SHA-256 digest of the exact canonical spent receipt and sign the
versioned `TerminalRecoveryWitness` with its separately pinned key.
`VerifyTerminalRecoveryWitness` requires the same lease, receipt, primary
UUID and timeline, plus an observation made between the spend and the
inspection. The approval may have expired in the meantime.

The format preserves a previously recorded positive observation across
gateway process loss. When the observer was lost before the absence
check, the outcome remains unknown. A runtime owner must authorize the
caller, read the exact durable receipt and witness from trusted storage,
and hold the current topology fence. The owner supplies the signer,
authority and store. Custody settlement still requires a separate
authoritative readback.

The read-only status owner can use a live physical observer or an
explicitly configured retained-witness mode. The retained mode reads
the witness through the same current caller grant and verifies it
against the signed spend already matched to the durable ledger. It
requires the currently attested primary and timeline, a separate status
observer, and the same signed witness before and after readback.
Missing proof, a changed record or lost authorization leaves the
outcome unresolved. The live path continues to require its original
observer. The result is a read-only observation for the settlement flow.

`InspectGatewayStartup` composes the existing custody boot check with
the independent execution store under a startup-owned fence. Both must
be reconciled before calling the database updater. In particular, an
applied clearance with a lost acknowledgement can leave the active
tables empty. Its unresolved execution still blocks startup. The
startup owner must hold the fence through the loader callback and
admission.

`MakeGatewayDatabaseLoader` composes the existing `DatabaseLoader`
with this pre-update check and a continuation check pinned to the
original startup fence. It rechecks that fence before each populate,
update and statement preparation operation and before returning success.
A lost or replaced fence closes the open pools and refuses admission.
An already-running database operation finishes or fails under its
existing contract. The real startup owner must prevent writes on both
stores for the full admission interval. The ordinary Worldserver
entry point still needs an authenticated authority and reader to use
this guarded loader.

`MySqlGatewayStartupSession` supplies the native custody half of that
decision. It owns a dedicated connection and checks the pinned schema,
effective account and role, primary UUID and Performance Schema thread.
It uses one consistent read-only snapshot at REPEATABLE READ, checks
that the four custody tables are InnoDB base tables, and accepts only
the three expected statements in order with the exact scope bindings.
The original authority fence must be current throughout the snapshot.
The reader ends with rollback and closes on all outcomes.

The trusted startup owner must supply the independent endpoint, full
schema and effective-grant audit and exclude DDL, restores and writers
through the admission interval. This reader does not bootstrap that
trust from SQL. Disposable MySQL must still verify the native result
and session flags.
[MySQL consistent read-only transactions](https://dev.mysql.com/doc/refman/8.4/en/commit.html)

## Signed evidence

`VerifyEvidenceSignature` verifies the SHA-256 audit digest and an Ed25519
signature over the same canonical bytes using OpenSSL. The authority
must choose a pinned issuer, version and public key from trusted
configuration for the record kind and purpose. Approval review, claimed
intent, acknowledged materialization, spent receipt, acknowledged marker
and acknowledged legacy child use distinct domains. Verification of an
envelope is separate from the policy checks for the current root and lease.

The provider can use `VerifyRestartEvidence` and `VerifyLegacyEvidence`
before returning a pre-spent review. They require all provenance records
for the exact purpose, authenticate each with its configured role key,
and reject mixed roots or timelines. The restart acknowledgement must
precede or coincide with the spend on that timeline. The gateway still
verifies the separate operator review, attested lease and exact locked
rows. The store remains responsible for durably consuming each approval
ID only once across both paths.

The `gateway_signature_checks.cpp` fixture uses disposable keys and real
OpenSSL verification. It covers changed evidence even when the digest is
recomputed, issuer and key mismatch, and replay between record types.
Run it with `test_readback_request.py --test gateway_signature_checks.cpp`
and `--crypto-library` to select the library when necessary.

## Disposable approval ledger

`DurableApprovalLedger` is the prototype provider's independent SQLite
storage. It opens an existing trusted local file, pins its instance
and format, inserts one row keyed only by the opaque approval ID and
reads back the exact canonical spent receipt before commit. A competing
purpose, root, timeline or execution cannot spend the same ID. The
durable result requires an acknowledged commit in DELETE journal mode
with EXTRA synchronous writes. The provider can then sign the
committed receipt and hand it to the custody gateway.

An unavailable, unrecognized or busy ledger never authorizes custody
work. An uncertain commit must be investigated with the exact read-only
status. A matching row means pending even after process exit. An absent
row does not authorize retry. This component has no issuance, reset or
restore method. It depends on a trusted,
dedicated file and filesystem. Choosing a safe restore boundary and
preventing old or cloned copies from reviving spent IDs remain provider
integration requirements.

The version 2 disposable ledger appends a terminal disposition only
after the authenticated status reader checks the same exact spent
receipt and execution. It rechecks the stored receipt in its own write
transaction and preserves the original spend. Success and still held
remain distinct. Ambiguous status or an unconfirmed write leaves the
attempt pending until authoritative readback. Existing version 1 files
are refused. No operational migration is supplied.

`LedgerBootAuthority` gives the startup check a consistent read-only
view of all retained spends under the startup owner's fence. A pending
receipt from an older timeline, mismatched durable evidence or a lost
fence still blocks admission. A terminal still-held disposition settles
the independent execution only. The custody snapshot separately keeps
startup held while the inventory keys or unresolved root remain.

The `approval_ledger_fixture.cpp` target links real SQLite. A disposable
Python driver initializes only test databases and exercises concurrent
spending, custody rollback, committed process exit and failed commit.
Select the fixture with `test_readback_request.py --test approval_ledger_fixture.cpp`
and `--sqlite-library` when necessary.

## Physical MySQL session observation

`MySqlRecoveryFence` uses a separate, exclusively owned observer
connection with reconnect disabled. Before the worker's BEGIN it reads
each connection's own server UUID, connection ID and Performance
Schema thread ID. A fixed prepared observer query also requires the
worker's exact foreground row. This binds the positive observation to
the exact execution and externally attested primary timeline.

After the worker closes, the same observer must still see its own exact
foreground row on that primary. No thread may match either worker ID.
The observer refuses missing, incomplete or ambiguous results. A change
of topology, observer loss or a reused connection ID leaves the
execution pending. This observation proves physical termination only.
It does not decide whether an uncertain transaction committed.

The restart transport pins its own Performance Schema thread before
BEGIN and checks it after BEGIN, around mutations, and around COMMIT.
Gateway settings also require the separate physical bind before BEGIN.
The marker and clearance entry points accept the trusted fence binding
and close the worker on a refused bind. Direct restart calls still
require a verified worker thread. The separate observer supplies
independent terminal evidence for reconciliation. A lost identity or
uncertain commit leaves any spent approval consumed and unresolved.

The prototype needs a bounded, nonreconnecting observer with a dedicated
read-only account and SELECT on `performance_schema.threads`. The
authority must keep its topology fence from pre-BEGIN binding through
termination and publication, and supply fresh externally attested
primary data. The fixture simulates the MySQL client API. Executing
the fixed queries and proving actual visibility and termination on a
disposable primary still require MySQL acceptance.
[MySQL thread visibility and lifetime](https://dev.mysql.com/doc/refman/8.4/en/performance-schema-threads-table.html)
[MySQL current thread function](https://dev.mysql.com/doc/refman/8.0/en/performance-schema-functions.html)

## Worldserver runtime ownership

The Core authentication path already supplies a server-resolved account
and a process-local session incarnation. The independent recovery
authority must supply the current per-request read grant, signed recovery
records and topology fence. The ledger and MySQL custody rows cover
different parts of that contract.

| Seam | Runtime integration |
| --- | --- |
| [WorldSocket authentication](../../src/server/game/Server/WorldSocket.cpp) and [WorldSession](../../src/server/game/Server/WorldSession.h) | `HandleAuthSessionCallback` validates the login and constructs `WorldSession` with the server-resolved account ID and account security. `GetAccountId` and `GetPB59SessionIncarnation` provide the account and session inputs without using the character GUID or submitted operator name. |
| [PB59 session identity](../../src/server/game/Server/PB59SessionIdentity.h) and [WorldSessionMgr](../../src/server/game/Server/WorldSessionMgr.cpp) | The counter starts at zero each process. A caller binding must include a trusted server process incarnation as well as the account and nonzero session incarnation. Resolve the active session on the world thread when admitting a request and delivering its result. A reconnect creates a different session, and an old quarantined session can remain in the offline set. |
| [ChatCommand permission check](../../src/server/game/Chat/ChatCommands/ChatCommand.cpp), [ChatHandler](../../src/server/game/Chat/Chat.cpp) and [WorldSession RBAC](../../src/server/game/Server/WorldSession.cpp) | A session-backed `ChatHandler` is the candidate operator entry. Command visibility and cached RBAC provide the existing command gate. Recovery additionally requires the live, independently revocable grant for the same account, session, root, purpose and approval. The operation should run off the world thread with owned values and check the active session again before replying. |
| [Console dispatch](../../src/server/game/World/World.cpp), [RA](../../src/server/apps/worldserver/RemoteAccess/RASession.cpp) and [SOAP](../../src/server/apps/worldserver/ACSoap/ACSoap.cpp) | These routes deliver a command and callbacks to `ProcessCliCommands`. The resulting `CliHandler` has no `WorldSession` caller binding. The proposed session-backed entry uses `Console::No` and verifies the session inside the handler. |
| [Worldserver startup](../../src/server/apps/worldserver/Main.cpp), [DatabaseLoader](../../src/server/database/Database/DatabaseLoader.cpp) and [guarded loader](../../src/server/database/Database/Implementation/PB59GatewayDatabaseAdmission.h) | `StartDB` currently constructs the ordinary loader and reads `RealmID` after `Load`. A reviewed recovery-enabled startup must resolve installation, realm and epoch and acquire the authority fence before loading. The guarded loader's check runs after pool open and before populate, update and statement preparation. `OnModuleDatabasesLoading` runs after `Load`; the pre-update gate belongs in the loader. Missing authority or a lost fence produces unconfirmed admission in the guarded flow. |

The [SQLite ledger](../../src/server/game/Entities/Player/PB59DurableApprovalLedger.h)
opens an existing independently identified store and compares the exact
canonical spend. The [fixture schema](test_approval_ledger.py) contains
an identity, a spend and its disposition. It holds canonical receipt
bytes for comparison against a supplied signed receipt. The signed
reviews, provenance bundles, current caller grants and terminal
signatures require an independently retained record source. The
Characters custody and inventory rows can establish observed effects
and provide the separate primary snapshot.

1. The authority retains the signed review and its provenance for the
   exact request. It binds the original worker and observer and makes
   the exact signed spend available for later lookup before allowing the
   worker to begin. A failed durable handoff closes the worker and leaves
   any acknowledged spend unresolved.
2. When the original observer positively confirms absence, the terminal
   authority records a signature over that observation and the exact
   spend digest. If the process or observer is lost before capture or
   durable retention, the attempt remains unresolved.
3. The status owner reads the current caller grant, the retained signed
   bundle and the exact ledger receipt. It checks terminal evidence
   around the authoritative MySQL snapshot. The separate settlement
   path can append the disposition only for the same spend under its
   own authorization. The spend remains recorded in every outcome.

The Core tree has the transport and the candidate WorldSession entry
seam. Runtime activation requires reviewed answers for these ownership
decisions.

- Which authority supplies the authenticated process incarnation and
  issues and revokes the scoped operator read grants.
- Which independent signer and durable store own signed bundles and
  terminal records, including retention, coordinated restore and key
  rotation.
- Which startup owner supplies the installation and epoch, holds the
  topology fence across admission, and provisions the bounded status
  and terminal observers. The build integration must also supply the
  reviewed SQLite dependency if the runtime uses the current ledger.

## Operator entry when startup is blocked

A failed guarded startup occurs before a `WorldSession` can authenticate
an operator. The online session-backed command and a maintenance entry
outside Worldserver therefore have separate caller identities. Both
use an exact request grant, independent evidence and an authoritative
topology fence.
[Maintenance decision](https://github.com/CosmicCuddle/Naxxramas-Server-Coordination/issues/81#issuecomment-7458969135)

### Existing tools

- [Startup scripts](../../apps/startup-scripts/README.md) start and
  restart server processes. Recovery still needs independent custody evidence.
- The [database exporter](../../apps/DatabaseSquash/DatabaseExporter/databaseexporter.md)
  and [config merger](../../apps/config-merger/README.md) handle exports
  and configuration. The scoped recovery grant, signer and terminal
  records belong to the separate authority.
- [Remote access](../../src/server/apps/worldserver/RemoteAccess/RASession.cpp)
  and [SOAP](../../src/server/apps/worldserver/ACSoap/ACSoap.cpp) run
  inside Worldserver and dispatch through the CLI queue after startup.
- The [identity diagnostic](test_recovery_identity_diagnostic.py),
  [ledger fixture](test_approval_ledger.py) and
  [native snapshot fixture](test_real_gate_snapshot.py) exercise custody
  contracts against fixture records.

The distributed [Worldserver config](../../src/server/apps/worldserver/worldserver.conf.dist)
contains the PB59 character-save evidence diagnostic switch. The Core
tree and the coordination records reviewed here identify no standalone
operator, runtime grant source, signed bundle store, terminal signer or
during-startup topology authority. An existing host-managed equivalent
can satisfy a boundary once its owner and exact interface are confirmed.

### One-shot maintenance option

Use a local one-shot runner on an approved maintenance host. A trusted
host login and command broker admit a named maintainer and provide a
short-lived authenticated operator session to the runner. The broker owns
the operation allowlist and the runner uses a dedicated identity.
Operator inputs select the exact case and the requested operation.
The authority resolves installation, realm, restore epoch, root,
purpose and approval from its trusted records. It checks a current grant
for that caller and session and approves the exact operation. The runner
uses the configured database endpoints, trust pins and ledger instance.
Its configuration and credentials belong to the reviewed host service
identity. The authority receives the caller assertion from the broker
and records the operation, exact request and outcome with the
maintenance audit. Operator output can use the approval ID and status
without including signed payloads or credential material.

- **Inspect status** requires a current read grant, exact signed bundle
  and spend, valid terminal evidence, and one authoritative read-only
  custody snapshot. Report matching success, still held or unresolved.
- **Reconcile a spent attempt** requires a distinct settlement grant and
  a current topology fence consistent with the terminal proof. Run the
  same status checks and recheck the exact receipt before the ledger
  appends its disposition.
- **Recover an unresolved custody root** requires a fresh, purpose-bound
  approval for the existing fenced recovery gateway when active custody
  still blocks startup. The gateway checks the independent evidence and
  binds the physical worker before executing.

The record authority keeps the current grants, signed bundles and
terminal witnesses in an independently managed store. A separate,
versioned SQLite evidence store alongside the existing approval ledger is
the proposed minimum for a single maintenance host. The broker and
read-only runner use read access for their lookups. The signing
identities and separately authorized ledger writer own publication and
settlement. The runner admits an execution only after its exact signed
bundle and spend are durably available and its worker is fenced. A
committed spend with an incomplete bundle stays unresolved. Retain
signed records and ledger dispositions with custody backups. A restore
requires a newly attested restore epoch and coordinated verification of
the authority records before recovery admission.

### Fail-closed cases

- **Wrong caller or grant.** Refuse before reading evidence when the
  maintainer, session or root differs, or the grant has expired or been
  revoked. Recheck before returning status or persisting a disposition.
- **Caller-controlled inputs.** The runner accepts a typed case
  reference and operation. Trusted configuration and retained records
  supply every connection, key and evidence input.
- **Changed trust or storage.** Refuse a wrong signer, ledger instance,
  signed spend, bundle, timeline or witness. The independent authority
  owns the trust path outside the Characters database login.
- **Missing terminal proof.** Require the independently signed terminal
  witness for the exact positive observation and spend. Its absence
  keeps the attempt unresolved through process or observer loss.
- **Startup still blocked.** Report the outstanding gate. The loader
  requires reconciled execution state and a clear custody snapshot
  under its fence. A settled still-held spend can coexist with active
  custody and leave startup blocked.

The owner decision is to approve or name the host authentication broker,
the scoped grant and signing authority, the two stores and their restore
owner, and the topology fence owner. Implementation review should pin
those identities and verify session revocation, forbidden operations and
loss of each proof dependency on disposable infrastructure before any
runtime entry or production privileges are provisioned.
