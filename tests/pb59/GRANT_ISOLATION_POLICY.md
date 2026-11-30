# PB59 custody grant isolation and U6 identity normalization

Coordination #80 7281538815, and F1 of the custody security review (#68 7278742784).

**Design and pure tests only.** No grant was issued, no SQL was run, and no database was touched. Nothing here
changes authority or wires in a native connection.

## 1. Identity normalization (`PB59ReadbackIdentity.h`)

The disposable MySQL 8.0.46 run (#80 7278689423) showed one account spelled two ways:

- `CURRENT_USER()` returns `rbreader@localhost`;
- `information_schema` `GRANTEE` returns `'rbreader'@'localhost'`.

Compared raw, `EvaluatePrivileges` correctly refuses them as "wrong account identity". The collector therefore runs
`NormalizeFacts` before evaluating.

**What normalization does:**

- It accepts exactly those two forms and returns `'user'@'host'`.
- It refuses everything ambiguous:
  - backticks, double quotes or mixed quoting;
  - an embedded quote, backslash or second `@`;
  - whitespace, control or NUL bytes, or non-ASCII;
  - an empty (anonymous) user or an empty host;
  - wildcard or pattern hosts (`%`, `_`, `/` netmasks);
  - upper-case hosts (host comparison is case-insensitive in the server);
  - a leading or trailing dot in the host;
  - a user over 32 bytes or a host over 255.
- One refused identity anywhere refuses the whole fact set. Nothing is dropped.
- Absent facts stay absent, so the result stays Unknown.

**What normalization does not do:** a valid but different account (`rbother`, or `rbreader` at `127.0.0.1`)
still normalizes, and the evaluator then refuses it. Normalization never merges two accounts.

**Tests:** `tests/pb59/readback_identity_checks.cpp`, 56 checks.

- The run's **exact privilege rows** are refused raw and give LeastPrivilege once normalized.
- They pass under g++ 13 with ASan+UBSan, and under clang++ 18.
- 10 mutants: 9 killed. The survivor removes the second-`@` guard, which is equivalent because the host character
  set already refuses `@`.

## 2. Grant isolation (`grant_isolation_policy.py`)

**Problem.** MySQL and MariaDB cannot exclude one table from a schema-level or global grant. Stock AzerothCore gives
its service account ALL on `acore_characters`. Custody tables in that schema are therefore writable, droppable and
clearable by every worldserver, GM, module and updater path. That is F1.

**Policy.** The five custody tables go in their own schema, `acore_pb59_custody`. There is no foreign key into the
game schemas, and the store references only itself.

| Role | `acore_pb59_custody` | Notes |
|---|---|---|
| world: worldserver, GM commands, modules | **nothing**, not even SELECT | its stock ALL on the game schemas is unaffected |
| updater: DB updater, dbimport | **nothing** | custody DDL is provisioned by the DBA, never by the updater |
| writer: the custody writer, a separate connection | SELECT and INSERT on the five tables; `UPDATE (last_generation)` on the store | no DELETE, no other UPDATE, no DDL |
| resolver: operator-only clearance tool | SELECT; `UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest)` on attempts; DELETE on the two `active_*` tables | never configured in worldserver |
| readback (U6) | — | exactly SELECT on the three readback tables, judged by `EvaluatePrivileges` |
| dba: provisioning only | anything | never used by a service |

**Rules for every role except dba:**

- no global privilege beyond USAGE (a global SELECT or DELETE reaches the custody schema);
- no GRANT OPTION;
- no role, granted or active;
- no PROXY;
- at most one writer account and at most one resolver account;
- every account with a grant has an attested role.

**Design-only statements** (not executed; the account names are placeholders):

```sql
-- DBA, once:
--   CREATE DATABASE acore_pb59_custody;   (tables from Codex's pb59_custody_v1.sql.in, retargeted to this schema)
--   GRANT SELECT, INSERT ON acore_pb59_custody.<each of the five tables> TO 'pb59writer'@'localhost';
--   GRANT UPDATE (last_generation) ON acore_pb59_custody.pb59_custody_store TO 'pb59writer'@'localhost';
--   GRANT SELECT ON acore_pb59_custody.<each of the five tables> TO 'pb59resolver'@'localhost';
--   GRANT UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest)
--         ON acore_pb59_custody.pb59_custody_attempt TO 'pb59resolver'@'localhost';
--   GRANT DELETE ON acore_pb59_custody.pb59_custody_active_owner TO 'pb59resolver'@'localhost';
--   GRANT DELETE ON acore_pb59_custody.pb59_custody_active_item  TO 'pb59resolver'@'localhost';
```

**Negative tests** (`test_grant_isolation_policy.py`, 10 tests) model ordinary paths as grants on the role's
account:

- world: any DELETE, UPDATE or SELECT on custody, any global ALL/DELETE/DROP, a clearance-column UPDATE;
- updater: DROP, ALTER, CREATE or DELETE on custody, and a global ALTER or SUPER;
- writer: DELETE, a full or clearance UPDATE, a schema-level INSERT, an unknown table, ALTER;
- resolver: INSERT, DELETE on attempts or members, an UPDATE outside the clearance columns;
- GRANT OPTION, a role, PROXY, a global grant on a service, an unattested account, a second writer, an unknown
  role, a missing required privilege, a duplicate fact.

The stock ALL on `acore_characters` passes, because custody is separate. 14 mutants: 13 killed. The survivor
allows a *column*-level SELECT or INSERT for the writer, which is narrower than the table-level grant and therefore
equivalent.

**Limits.**

- The account-to-role mapping is an operator attestation for one run. It is not proof and not continuous trust.
- The facts come from privilege reads that are only as trustworthy as the endpoint (U1–U5).
- `mysql.role_edges` and `mysql.proxies_priv` need an operator read. The run showed `role_edges` is not
  self-readable (1142).
- This judges grants, not row content. Triggers or tamper evidence (F1, options 2 and 3) remain Codex's store
  design.

## 3. Coordination with Codex (F1)

There is no competing store implementation here. The one design change this policy needs from the store is to
**provision the five tables in a dedicated schema**, not `pending_db_characters`, and to have the writer connect
with its own account. The writer's statements are schema-unqualified, so the schema is a connection choice.
