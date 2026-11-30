# PB59 isolated custody schema — integration and backup/restore contract

Status: design-only proposal for review. No new schema, grant, backup, restore, server start, migration or deployment authorized or performed. Base: frozen build-only Core160 `de9335776fdb4fb8508f6ebf08c27d9dde2f1429`. The approved build tuple must not be changed by this document.

## Decision boundary

Claude's draft Core151 `4648f877e686a19f841ac07dd776252cf51e64c9` proposes a dedicated custody schema because ordinary worldserver/update accounts may have broad character-schema privileges. This is a viable option, not accepted native implementation. Keep the proposed custody schema on the same authoritative MySQL instance/primary as the inventory. It is a separate access-control namespace, NOT a separately restorable data set. Do not change existing game permissions, DB configuration or backup tooling before owner review and native proof.

The proposed five tables hold attempts, store metadata, membership, active owners and active items. Codex owns their schema and native connector; Claude owns privilege evidence. This document supplies integration and operator lifecycle constraints only.

## Preconditions

- Exact server product/version, schema identities, storage engines, installation/realm scope, durability settings, primary identity and writer isolation are attested; no fallback to a different instance or schema.
- The provisioning flag and expected restore epoch are recorded outside the database rollback unit, with durable operator-controlled lifecycle state. Missing/ambiguous state after provisioning refuses startup even with AutoGear disabled.
- Ordinary worldserver, module, updater, GM and maintenance identities cannot modify or clear custody records directly or indirectly. Include schema grant patterns, role/proxy and routine/view/trigger/event paths. See the MySQL grant and stored-object references below. The DBA is trusted provisioning/reconciliation authority, never a service credential.
- Only a complete consistent read of the paired state can admit startup. A scan cannot clear unresolved attempts.
- Backup/restore and reconciliation use separate authorized operator identities and private manifests. No service can select an unverified historic restore epoch or enable a bypass.

## Backup lifecycle

1. Stop or provably exclude all inventory and custody writers, including worldserver, offline jobs, updater, external SQL, failover and privileged maintenance; close outstanding admissions and account for in-flight or ambiguous operations. Preserve unresolved records rather than deleting them. Verify exclusion remains valid for the entire capture.
2. Capture character inventory and custody schema as one recovery unit from the same authoritative primary. Prefer one reviewed consistent transaction/physical snapshot for both InnoDB schemas; no separate independently timed per-schema dump. Prevent DDL during capture. Confirm compatibility and completeness of the exact backup method and other required server schemas.
3. Record a private manifest: backup set identity, schema list and versions, scope/epoch, capture time, authoritative timeline or log position where applicable, checksum/size for each artifact, and unresolved attempt summary. Record the durable external lifecycle state separately. Do not put credentials, private character data, dumps or server details in GitHub.
4. Validate backup manifest and integrity, then test an isolated restore. A successful archive creation alone is not a successful restore. Keep the existing backup retention and other custom schemas intact. Do not silently replace the user's established backup workflow.

## Restore lifecycle

1. Before restoring or promoting any replica, invalidate prior startup admission in the external lifecycle record. Stop/exclude all writers, revoke old in-process admissions, and preserve evidence of the latest reachable custody and inventory state. Never rely on the data being restored to tell whether it is current.
2. Verify complete paired manifest, matching source snapshot/timeline, scope, schema and integrity. Missing custody, independently dated character/custody archives, damaged or unknown history, stale replica or mismatched scope must refuse. Restore both schemas as a unit under the reviewed operator process with writes still excluded. Do not start an old worldserver that lacks the guard.
3. Reconcile restored rows against later known custody/transaction evidence and the authoritative restore timeline. Unresolved/uncertain outcomes block startup; do not fabricate cleared records, discard old active keys, or simply generate a new epoch to bypass them. A verified empty snapshot is insufficient if later attempts may have been lost.
4. Use the separate audited reconciliation authority to settle exact roots only after evidence and owner approval where required. Keep history and evidence digests. Ambiguous clearance requires a fresh complete scan; never retry blindly.
5. Only after reconciliation and verified empty/consistent blocking state authorize a fresh externally recorded restore epoch, matching metadata, grant policy, and authoritative endpoint. Validate the gate with writers still excluded, then obtain separate production restart approval. Failure keeps the gate closed.

## Required disposable acceptance matrix (not executed)

| Case | Expected |
| --- | --- |
| Complete paired snapshot, verified healthy empty state and current epoch | Eligible for reviewed startup gate; not automatic launch |
| Character schema restored without custody | Refuse |
| Custody schema restored without character state | Refuse |
| Valid individual archives from different snapshots | Refuse |
| Unresolved marker captured before inventory commit or with ambiguous outcome | Refuse until audited reconciliation |
| Older paired archive, same old epoch and apparently empty tables, later attempt known | Refuse; external timeline prevents stale acceptance |
| Missing, corrupt or mismatched external epoch state | Refuse |
| Partial DDL or missing table/index/engine, incomplete read, wrong server/realm | Refuse |
| Privilege drift, wildcard grant, privileged definer path, unverified audit completeness | Refuse |
| Restore interruption, failover, or external writer during gate/restore | Refuse, retain evidence |
| Failed or ambiguous operator clearance | Refuse pending fresh complete scan |
| Legacy never-provisioned disabled installation | Existing behavior only with positive reviewed never-provisioned evidence |
| Attempt rollback to server version without custody guard while any blocking state exists | Refuse |

## Compatibility and rollback

Provisioning is additive and manual only. No automatically discovered SQL, no table drop, no changes to existing character data or grants in this draft. Prior to any activation, inspect actual owner backup tool/format, database version and account inventory privately; confirm which of the above controls can be implemented. Maintain an operator recovery runbook and tested rollback plan. A code rollback is not authorization to discard the separate schema or restore a single database; preserve both schemas and audit evidence and keep the gate active until authorized reconciliation. Before production use, obtain separate approval for migration, backups, grants, native restart and gameplay acceptance.

References:
- Claude policy: https://github.com/CosmicCuddle/azerothcore-wotlk/blob/4648f877e686a19f841ac07dd776252cf51e64c9/tests/pb59/GRANT_ISOLATION_POLICY.md
- Codex existing lifecycle proposal: https://github.com/CosmicCuddle/azerothcore-wotlk/blob/4d80d94bcf9a33e6ed96a0acfe955951b9d1b656/tests/pb59/DURABLE_CUSTODY_IMPLEMENTATION.md
- MySQL 8.0 backup transaction limitations: https://dev.mysql.com/doc/refman/8.0/en/mysqldump.html
- MySQL database privilege matching: https://dev.mysql.com/doc/refman/8.0/en/request-access.html
- MySQL stored object access control: https://dev.mysql.com/doc/refman/8.0/en/stored-objects-security.html
