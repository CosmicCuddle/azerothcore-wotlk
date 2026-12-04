# PB59 least-privilege accounts and roles on a real MySQL (test-only, owner-approved)

**Approval.** The owner approved this in-session (#80 7422774902), on a disposable instance only, as CS01
7412516867 required.

**Setup.** `run_roles_db_acceptance.py` starts a new socket-only MySQL `8.0.46-0ubuntu0.24.04.5` and creates two
databases:
- `acore_pb59_custody`: the exact custody and grant ledger templates;
- `acore_characters`: the exact base character tables, the stable `recovery_item` migration, and synthetic rows.

It then creates disposable accounts with random passwords. The passwords stay in the process and the child's
environment, are sent over stdin, and are never written to disk or the report. The whole instance is deleted
afterwards. Every case runs the **exact** Core code under one account: Writer, `SealGrants`, boot scan,
`OperatorClearance` and the #182 locked collector.

## Grants tested

These come from the #183 plan, extended with the #184 grant ledger. The extras marked **R8** were added by the
runner after the plan-only attempt was denied.

| Account | Grants |
|---|---|
| `pb59_writer` | `SELECT, UPDATE (last_generation)` on `pb59_custody_store`; `SELECT, INSERT` on the other six custody tables; **R8: `LOCK TABLES ON acore_pb59_custody.*`** |
| `pb59_operator` | `SELECT` on all seven custody tables; `UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest)` on `pb59_custody_attempt`; `DELETE` on the two active-key tables; `SELECT` on the eleven character tables; **R8: `LOCK TABLES ON acore_pb59_custody.*`** |
| `acore_world` | `SELECT, INSERT, UPDATE, DELETE ON acore_characters.*`, and nothing on custody |
| `pb59_broad` | `ALL ON acore_pb59_custody.*` (negative control) |
| role `pb59_custody_all` | `ALL ON acore_pb59_custody.*`, granted to `pb59_writer`, **not** a default role |

## Results: 42 checks, 0 failed

| # | Result |
|---|---|
| R1 | As `pb59_writer`, these all succeed: allocation, two forward roots and the boot scan (Unresolved). With the plan grants only, `SealGrants` was **denied (1142)**: its `FOR UPDATE` reads on attempt, member and active-item rows need more than `SELECT, INSERT`. After adding `LOCK TABLES` on the custody schema, the whole flow, including the seal, succeeds from a reset store. |
| R2 | The writer is denied the following: clearing (`UPDATE cleared_at`, 1142); releasing keys (`DELETE`, 1142); changing the epoch (1143); `ALTER` and `DROP` (1142); and any character table (1142). |
| R3 | With the plan grants only, the operator's #179 clearance was **denied (1142)**: `LockStore` is `FOR UPDATE` on a table where the operator has only `SELECT`. With `LOCK TABLES` added, the clearance is `ClearedDurably`. |
| R4 | The operator is denied inserting attempts or active owners (1142), changing `last_generation` (1142), changing the attempt identity (1143) and `DROP` (1142). |
| R5 | `acore_world` is denied every custody `SELECT`, `INSERT`, `UPDATE` and `DELETE` (1142), and `USE acore_pb59_custody` (1044). |
| R6 (partial) | `SHOW GRANTS` is recorded for every account. `acore_world` has no custody grant, and `pb59_broad` has `ALL` on custody. The #151 grant-isolation policy was **not** run here; see the R6 section below for the completed run. |
| R7 | **The writer sees `CURRENT_ROLE() = NONE` and is denied `DELETE` on active keys. It can then run `SET ROLE ALL` itself, after which the same `DELETE` succeeds.** A granted but inactive role is a latent escalation. |
| R8 | On 8.0.46, `FOR SHARE` (including `NOWAIT`) needs only `SELECT`: the #182 collector completed as the operator with `SELECT` alone on the character tables. `FOR UPDATE` needs more than `SELECT`; `LOCK TABLES` on the schema is enough, and it grants no row changes. |
| R9 | Revoking the operator's `DELETE` on both active-key tables just before COMMIT does **not** stop the commit. The clearance is `ClearedDurably`, because privileges are checked per statement. |

## Findings for Codex and CS01

1. **Locking reads need an extra privilege.** The plan's grants are not enough for `FOR UPDATE`. The smallest working
   addition found is `LOCK TABLES ON acore_pb59_custody.*`, for both the writer and the operator. It permits no row
   changes, but it does let those accounts issue `LOCK TABLES` on custody tables they can read, which could stall
   other sessions. The alternative, `UPDATE` or `DELETE` on those tables, is broader.
2. **The grant audit must count every granted role.** A granted role is a privilege path even while inactive, because
   any session can activate it itself. The grant-isolation audit (#151 policy, and the #169 `GrantEvidence` inputs)
   must therefore treat **granted** roles as part of an account's privileges, not only the active role.
   `CURRENT_ROLE() = NONE` alone is not enough.
3. **A revoke during the transaction doesn't undo it.** If an operator's rights are withdrawn during clearance, the
   transaction still commits. Any requirement that the operator still holds its rights at commit needs an explicit
   re-check, or a server-side guard, before COMMIT.

## R6 completed: the actual policy on observed attestations (CS01 #80 7423123607 D2)

`run_grant_policy_r6.py` loads `tests/pb59/grant_isolation_policy.py` byte-for-byte from a git ref
(`--policy-ref`), records the commit and blob, and judges attestations read from a real disposable 8.0.46 server.
The observer runs as the dba, read-only. It reads `mysql.user`, `db`, `tables_priv`, `columns_priv`, `procs_priv`,
`global_grants`, `proxies_priv`, `role_edges`, `default_roles`, `@@mandatory_roles`,
`@@activate_all_roles_on_login`, and every routine, view, trigger and event. The baseline grants are exactly the
R1 plan plus the R8 `LOCK TABLES` (D1 option A).

Every scenario is applied as root, observed and judged. Where an account gains something, the escalation is proved
live under that account. The change is then undone, and the re-observed attestation must equal the baseline.

**Result (policy `3b18fbe2`, blob `3782e384`): 104 checks, 0 failed.**

| Scenario | Policy | Live proof under the affected account |
|---|---|---|
| Baseline, exact R1 grants | ACCEPTED, READY | the exact Core writer flow (allocate, two roots, `SealGrants`, boot scan) and operator clearance pass |
| Writer without `LOCK TABLES` | ACCEPTED, NOT_READY | the Core `SealGrants` is denied, as readiness predicts |
| R7: inactive, non-default role on the writer | REFUSED, naming the role and its custody reach | `CURRENT_ROLE()` = NONE; `DELETE` denied (1142); `SET ROLE ALL`; `DELETE` succeeds |
| Nested roles reach the world account | REFUSED "via role `pb59_inner`" | denied, then `SET ROLE ALL`, then the custody `DELETE` succeeds |
| An ordinary account (the operator) granted as a role | REFUSED "via role `pb59_operator`" | the world account gains clearance `UPDATE` and `DELETE` after `SET ROLE ALL` |
| `mandatory_roles` set | REFUSED | the world account, with no edge in `role_edges`, escalates with `SET ROLE ALL` |
| `activate_all_roles_on_login` ON | REFUSED | a new writer login has the role active and deletes, with no `SET ROLE` |
| Default role on the writer | REFUSED | a new writer login has the role active and deletes |
| Role `WITH ADMIN OPTION` on the operator | REFUSED | the operator grants the role on to the world account |
| A role without privileges on the world account | REFUSED (no service account holds roles) | - |
| A custody role held only by the dba | ACCEPTED, READY | - |
| A role granted to an unbound account | REFUSED | - |
| `LOCK TABLES` on `` `acore%` `` for the writer | REFUSED | - |
| `LOCK TABLES` on custody for the world account | REFUSED | `LOCK TABLES ... READ` is still denied (it also needs SELECT) |
| `GRANT OPTION` on a writer table | REFUSED | the writer grants custody `SELECT` to the world account |
| Clearance column `UPDATE` on the writer | REFUSED | - |
| `INSERT` on the store row for the writer | REFUSED | - |
| `SQL SECURITY DEFINER` procedure defined as the writer, executable by world | REFUSED | world is denied the custody `SELECT` directly but reads it through `CALL` |

**Metadata observer.** The writer reads its whole startup context (`VERSION()`, `@@server_uuid`,
`@@partial_revokes`, `@@lower_case_table_names`, `CURRENT_USER()`, `CURRENT_ROLE()`) and `SHOW GRANTS` with no
extra privilege. It is denied all nine grant tables (1142). Its `information_schema` view is not the inventory: it
sees 48 of 48 routines but 0 of 100 views and 0 of 2 triggers. So the attestation needs the separate dba observer,
and the writer must not be broadened to produce it. Observation changes no grant table (`CHECKSUM TABLE` before
and after), is deterministic, and leaves the writer's `SHOW GRANTS` unchanged.

**Finding: the policy refused every real server.** The first R6 run (policy `2de3d232`) refused the baseline,
because the real built-in accounts hold data-reaching globals (`mysql.infoschema`: SELECT and SYSTEM_USER;
`mysql.session`: SUPER and SYSTEM_USER; `mysql.sys`: SYSTEM_USER). The earlier fixture had invented them.
`3b18fbe2` accepts exactly those pairs for exactly those accounts, refuses anything else, and allows only the
build's two `sys.sys_config` DEFINER triggers to run as a system account. This needs CS01's confirmation.

**CS01 decision applied: exact built-ins, character tables (#68 7425977446 §1 and §4).** The baseline now
includes the writer's proposed `INSERT` on `item_instance` and `character_inventory`, an isolated proposal and not a
live grant. The observer also attests the bound `character_schema` and a `definition_sha256` for every object; it
reads the definitions as the dba, in base64.

**Result (policy `4f733af5`, blob `1d4b4676`): 169 checks, 0 failed** (evidence `r6d`, report sha256
`a8441fb2…`). All 17 earlier scenarios give the same verdicts. New scenarios:

| Scenario | Policy | Live proof |
|---|---|---|
| Writer without the two character `INSERT`s | ACCEPTED, NOT_READY | the writer's item `INSERT` is denied |
| Writer `UPDATE` on `item_instance` | REFUSED | a blind `UPDATE` of every row succeeds; one with a `WHERE` is still denied without `SELECT` |
| Writer `DELETE` on `character_inventory` | REFUSED | `REPLACE` now succeeds, twice on the same key |
| Writer schema-level `INSERT` on `acore_characters` | REFUSED | the writer inserts a `mail_items` row |
| Operator `INSERT` on `item_instance` | REFUSED | the operator creates an item |
| Readback `UPDATE` on `character_inventory` | REFUSED | - |
| Extra grant on `mysql.sys` (`SELECT` on `sys.version`) | REFUSED | - |
| `mysql.sys` grant revoked (`SELECT` on `sys.sys_config`) | UNKNOWN (missing) | - |
| `sys.sys_config_update_set_user` redefined, same name and definer | REFUSED (definition differs) | - |
| Extra INVOKER view defined by `mysql.sys` | UNKNOWN (inventory differs) | - |
| DEFINER view as `mysql.infoschema` over custody | REFUSED | world is denied custody directly but reads its row count through the view |
| `mysql.sys` unlocked | REFUSED | - |

Each scenario is undone. The re-observed attestation, including the restored trigger's digest, must equal the
baseline.

**Writer least privilege under the exact grants (live, as the writer):**
- **Allowed:** `INSERT` of an arbitrary `item_instance` row and its `character_inventory` link. **This is the
  residual trust boundary:** the database does not stop a holder of these credentials from minting a row. A
  second `INSERT` of the same GUID fails with 1062, the duplicate-key backstop.
- **Denied:** blind `UPDATE`, blind `DELETE`, `REPLACE`, `INSERT ... ON DUPLICATE KEY UPDATE`, `SELECT`,
  `INSERT ... SELECT`, `INSERT` into `mail_items` and `character_gifts`, and `LOCK TABLES` on the character
  schema. After `SET ROLE ALL`, which has no role to activate, the blind `UPDATE` is still denied. `CREATE ROLE`,
  granting `INSERT` to world, and granting itself `UPDATE` are all denied.
- **Afterwards:** exactly the one inserted row, unchanged.

Loss of the grant lease (reconnect enabled, a foreign connection id, a killed connection) is covered by W4
(Core #193).

**Also observed (D1-A risk).** With `LOCK TABLES` and SELECT, the writer can take `LOCK TABLES
pb59_custody_store WRITE`. The contention and admission controls are tested separately.
