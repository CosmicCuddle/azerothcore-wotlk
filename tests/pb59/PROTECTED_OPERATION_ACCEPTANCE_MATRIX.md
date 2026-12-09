# PB59 protected operation: full-schema acceptance matrix (prepared, not run)

CS01 assigned this matrix in #80 7552488168. It belongs to the P0 that CS01 described in #81 7552487158: integrating
the fixed-operation protected boundary with the actual Core marker and clearance transactions.

## Status

- **Prepared only. No runs.** CS01: wait for Codex's exact native integration pin, a child of #262 that also contains
  #259. Finished suites are not repeated. The pins of #255, #256, #258, #259, #260, #261, #262 and #263 are frozen.
- **This branch** starts at #258 `ade0e6a8`, the native harness and its `Proxy`, with #263 `85d115b6` (the E4
  runner) merged. It contains #259 `351297f5` and #262 `e1640d82`.
- **Venue:** MySQL 8.0.46, under the standing disposable approval. **MySQL 8.4 is a separate venue and approval
  decision.**
- **Binding to the pin:** the cases below name behaviour, not the API. When the pin lands, each row is bound to its
  exact entry point and schema. If a row cannot be expressed on the pin, it is reported as not covered and not
  dropped.

## Evidence classes (kept separate in every report)

| Class | Meaning |
|---|---|
| `REAL_MYSQL` | Asserted from MySQL itself: grants as the server enforces them, rows read back by root after the operation, Performance Schema, InnoDB locks, commit and rollback. |
| `REAL_NATIVE` | The exact Core entry point and adapter from the pin, compiled unchanged. |
| `SIM_AUTHORITY` | The issuer key, the topology and fence authority, the SQLite spend and settlement callers, and the clock, where the pin does not supply a production one. These are always labelled, and never counted as production authority. |
| `FIXTURE_EFFECT` | An inert fixture row (as in #260 to #263). **Never** counted as custody mutation. A positive row in this matrix must show actual custody, inventory, journal or marker rows. |
| `FORGED` | A state written directly by root to reach a condition, restored after its check. |
| `HARNESS` | Plumbing: logins, passwords (environment only), the proxy, and process control. |

Every refusal row asserts, by root read-back:
- no change to custody (`pb59_custody_store`, `_attempt`, `_member`, `_active_owner`, `_active_item`, `_grant_set`,
  `_grant_candidate`);
- no change to the journal (`pb59_custody_grant_write_set` and `_member`) or to `pb59_custody_restart_marker`;
- no change to the Characters inventory and reference tables (`character_inventory`, `item_instance`,
  `character_gifts`, `mail_items`, `auctionhouse`, `guild_bank_item`, `item_refund_instance`,
  `item_soulbound_trade_data`, `item_loot_storage`, `character_aura`, `recovery_item`);
- no change to the permit table (consumed flag and rows) or the ledger, apart from what the row itself expects;
- the worker's transaction did not commit anything.

## A. Privileges: direct and inherited DML denial (`REAL_MYSQL`)

| ID | Check | Expected |
|---|---|---|
| A1 | For every login in the pin's role matrix (marker executor, clearance executor, writer, gameplay/world, status, startup, operator, issuer, fence authority, and the routine definers), `SHOW GRANTS ... USING` every role it can activate. Walk `mysql.role_edges` and `default_roles` transitively. | Effective privileges equal the pin's matrix exactly. Each executor holds only `EXECUTE` on its own fixed routine. |
| A2 | Each executor login: direct SELECT, INSERT, UPDATE, DELETE and REPLACE on every table listed above, plus `LOCK TABLES` and `SELECT ... FOR UPDATE`. | Denied. No row changes. |
| A3 | Inherited paths: `SET ROLE ALL`, `SET ROLE DEFAULT`, `SET ROLE <every granted role>`; the login reconnected with `activate_all_roles_on_login=ON` (disposable server variable, restored after); a disposable `mandatory_roles` set to a custody-capable role. | Still denied, or the adapter or startup gate refuses because the role environment is not the pinned one. Which applies is recorded. |
| A4 | Privilege escalation surfaces for each executor: `CREATE` or `ALTER ROUTINE`, `TRIGGER`, `EVENT`, `CREATE VIEW`, `CREATE TEMPORARY TABLES` shadowing a custody table name, `PROXY`, `GRANT OPTION`, `SET_USER_ID`/`SYSTEM_USER`/`SUPER`, `FILE`, and `EXECUTE` on the other operation. | All denied. A temporary table with a custody name does not redirect the routine, which uses schema-qualified names. |
| A5 | Definers: account locked, no login plugin usable, no roles, privileges exactly as the matrix states. | Holds. |
| A6 | Gameplay, world and operator logins (actual Core roles) on custody, journal, marker and permit tables. | Denied, or exactly the pinned rights. Any extra right is reported, not accepted. |

## B. Exact authorized record (`REAL_NATIVE` and `REAL_MYSQL`, with `SIM_AUTHORITY` labelled)

| ID | Check | Expected |
|---|---|---|
| B1 | Grant committed (actual grant transaction), restart, exact marker approval spend, permit bound to the executor's open read-write transaction, native adapter calls the fixed routine, worker commits. | Exactly one `pb59_custody_restart_marker` row with the exact root, journal digest, generation, ordinal, epoch and approval. The permit is consumed. Custody, inventory and journal are otherwise unchanged. The ledger reads pending until settlement. |
| B2 | B1, then settlement. | Exact success, then `Ready` after clearance (chain into C1). |
| B3 | A second record for the same root and approval; a second approval for the same root while the first is pending or successful. | Refused before any write (the one-marker rule). |

### B-stage rows from Codex's proof map (#81 7553047783): two-stage authorization and the prepared CALL

| ID | Check | Expected |
|---|---|---|
| B4 | The reservation alone: the worker calls the mutating routine holding only the post-BEGIN reservation, with no final authorization, or with a final authorization for another scope, transaction or approval. | Refused. A reservation never authorizes mutation. |
| B5 | Lock order: the mutating call without the transaction-local store-lock acknowledgement; with an acknowledgement from an earlier transaction; or after the exclusive `pb59_custody_store` lock was released through a savepoint rollback. | Refused, with no write. |
| B6 | The final authorization issued before the owned verifier succeeded, or by the caller rather than the independent issuer; issued twice; or consumed in one transaction and then presented in another. | Refused, or not issuable. One-use. |
| B7 | Phantoms under `FOR SHARE`: while the worker holds the exclusive store lock, a second session tries to insert a missing-range row that the verifier's predicate depends on (a new member, a new inventory row, a new reference) through the registrar, materialization and normal writer paths. | The insert blocks or fails until the worker's commit or rollback, or the verifier refuses. The marker never commits over a changed predicate. |
| B8 | Prepared CALL result handling: an extra result set, a missing scalar, a warning, or an error after the scalar. | Not `Committed`. A definite refusal is returned only before any new spend; otherwise `Unconfirmed` until settlement. |

## C. Exact authorized clear

| ID | Check | Expected |
|---|---|---|
| C1 | Marker settled to exact success (E3), a fresh clearance approval, a permit bound to the clearer's transaction, the fixed clearance routine, commit. | The root is cleared exactly (`cleared_at`, `resolved_by`, `resolution_code`, `evidence_digest`), the active keys are deleted, nothing else changes, the permit is consumed, and settlement leads to `Ready`. |
| C2 | The F1 sibling rule through the protected path: pending, unknown or successful sibling; exact StillHeld retry. | As on #259: refused before BEGIN; retry only after exact StillHeld. |
| C3 | Clearance before the marker has settled, or with the marker's settlement held or unknown. | Refused (E3). |

## D. Complete inventory and journal mismatch (each before issuance, and again between issuance and the call)

Every row is a refusal with no write. Each mutation is applied by root, as `FORGED`, either before the permit is
issued or after issuance and before the routine's locking read.

| ID | Mutation |
|---|---|
| D1 | Journal header: each column of `pb59_custody_grant_write_set` (epoch, allocator, selection digest, format, count, plan serial). |
| D2 | Journal members: a member missing, an extra member, members reordered, a payload byte changed, an `item_guid` swapped. |
| D3 | `item_instance`: each compared column of a granted item (entry, owner, count, flags, enchantments, durability, text); the item deleted; an extra item for the owner. |
| D4 | `character_inventory`: bag, slot or owner changed; the row deleted; an extra row; the item moved into a bag the journal does not know. |
| D5 | References: a granted item also referenced from `mail_items`, `auctionhouse`, `guild_bank_item`, `character_gifts`, `item_refund_instance`, `item_soulbound_trade_data`, `item_loot_storage`, `recovery_item`, or another character's inventory. |
| D6 | Row counts: the item, inventory or member count differs by one in either direction, with otherwise valid rows. |
| D7 | Root and seal: generation, ordinal, epoch, store `last_generation`, attempt state, and active owner or item keys altered. |
| D8 | Marker (for clear): marker row altered or deleted, or a second marker present. |

## E. Permit use

| ID | Check | Expected |
|---|---|---|
| E1 | One-use: replay after commit in a new transaction, on a new connection, and after restart. | Refused. |
| E2 | Concurrent use: two sessions present the same permit at once (the bound one, and an unbound one with the same login); the bound session calls twice in one transaction; the bound session calls while another holds the root lock (`NOWAIT`). | At most one admission. The unbound session is refused. The second call in the same transaction is refused because the permit is consumed. A lock conflict refuses without waiting and without a write. |
| E3 | Concurrent issuance: two issuers mint for the same approval, or for the same physical transaction. | Exactly one permit (unique keys); the other fails. |
| E4 | Expiry, wrong purpose, wrong root, wrong ledger instance or approval, clearance without its prior, prior mismatch. | Refused. |
| E5 | Savepoint: `SAVEPOINT s`; call; `ROLLBACK TO s`; call again; commit. | At most one committed operation. Never a consumed permit without its custody write, or a custody write without its consumed permit. |
| E6 | XA: the call inside `XA START`, then `XA END`, `XA PREPARE` and disconnect, with another session's `XA COMMIT` after the fence moves. | Refused inside XA, or the prepared branch cannot commit custody after the fence or permit is invalid. The actual behaviour is recorded. |

## F. Commit, rollback and reconnect

| ID | Check | Expected |
|---|---|---|
| F1 | A successful call then `ROLLBACK`; also `ROLLBACK AND CHAIN` and `COMMIT AND CHAIN`, followed by reuse. | The rollback leaves nothing. The chained transaction has a new event and is refused. |
| F2 | `KILL QUERY` and `KILL CONNECTION` on the executor mid-call (a lock is held by a second session to widen the window). | No partial write. The permit is not consumed. The adapter reports an uncertain or definite outcome only as the evidence allows. |
| F3 | Reconnect with the same login and a new transaction. | The old permit is refused. |
| F4 | mysqld restart between issuance and call, without the fence advancing. Connection, thread and event IDs restart, and the server UUID is unchanged. | **Characterize** whether a stale unconsumed permit can match a new physical tuple. With the external fence advanced, as the README requires: refused. This row records whether the fence is the only barrier. |

## G. Observation failure (no custody write)

| ID | Check | Expected |
|---|---|---|
| G1 | Each of the five observation switches from #262, turned off after binding, through the actual routine. | Refused with **no custody, inventory, journal or marker write**, rather than only no fixture effect. |
| G2 | Observation off before the transaction. | The issuer cannot bind. |
| G3 | The caller's session time zone after success and refusal. | Unchanged. |

## H. Applied-but-unacknowledged COMMIT, real, through the existing `Proxy` (`HARNESS` proxy, `REAL_MYSQL` commit)

| ID | Check | Expected |
|---|---|---|
| H1 | The executor's connection runs through `Proxy(mode="applied")`. The worker's COMMIT reaches the server and the reply is swallowed. | The marker or clearance rows **did** commit (root read-back), and the permit is consumed. The adapter returns uncertain, neither refused nor success. The ledger stays pending and startup is held. Settlement from primary observation and termination proves success and leads to `Ready`. No second permit can be minted for the approval. |
| H2 | `Proxy(mode="not_applied")`: the COMMIT is dropped before the server. | Nothing committed and the permit is unconsumed, but its transaction is gone, so it can never be used. Settlement proves StillHeld, and only a fresh approval proceeds (the F1 rule). |
| H3 | H1 for the clearance; sibling clearances while it is uncertain. | Refused until it is settled. |

Feasibility: the `Proxy` already exists in `tests/pb59/grant_txn_db/run_grant_txn_db_acceptance.py` and is used by
the native runner. It matches a short `COM_QUERY` "commit" (`mysql_commit` sends one). If the pin's adapter commits by another route
(`COM_STMT_EXECUTE`, `mysql_commit`, or `COMMIT` with attributes), the matcher must be extended; the row stays.

## I. Role and topology invalidation

| ID | Check | Expected |
|---|---|---|
| I1 | REVOKE of the executor's role between issuance and the call; `ACCOUNT LOCK` of the executor; the definer dropped or locked; the role definition altered. | Refused, or the external fence is required. The actual behaviour is recorded, and in-flight statements are distinguished from new ones. |
| I2 | The fence authority advances the fence mid-transaction, after the routine's check and before commit. | Recorded. The fence check is a shared lock, so this must block or refuse. |

## Not covered by this matrix

- Coordinated rollback of both stores (needs external restore attestation).
- Production ledger migration to format 3.
- A real host or mysqld crash.
- MySQL 8.4.
- The player-facing progression-capped command, which is part of CS01's separate runtime checklist.

## Run plan when the pin lands

1. Merge the exact pin and bind each row.
2. Run once on a fresh disposable server per group.
3. Report each row as `REAL_*` or `SIM_*`, with counts, a `report.json` digest and the not-covered list.
