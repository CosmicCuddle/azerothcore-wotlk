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
| R6 (partial) | `SHOW GRANTS` is recorded for every account. `acore_world` has no custody grant, and `pb59_broad` has `ALL` on custody. The #151 grant-isolation policy was **not** run here. |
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
