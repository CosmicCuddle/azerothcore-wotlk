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

### Checker contract (corrected per CS01 #80 7282155414 and 7308591977)

There are two separate verdicts:

- `evaluate_security(attestation)` returns `(ACCEPTED | REFUSED | UNKNOWN, reasons)` for **custody isolation
  only**: can any ordinary path reach the custody tables? Refusals are collected first, so an incomplete
  attestation never masks an observed violation.
- `evaluate(attestation)` returns `{"security": ..., "readiness": (READY | NOT_READY | UNKNOWN, reasons)}`.
  Readiness asks whether the bound accounts can operate:
  - exactly one readback account is bound (its own least privilege is judged separately by U6
    `EvaluatePrivileges`);
  - the writer and the resolver hold every required privilege;
  - the writer is not locked.

  A **locked resolver is READY**: operator clearance may be intentionally disabled while inactive, and the checker
  never asks for an operator account to be unlocked just to pass. READY implies ACCEPTED. Refused isolation gives
  NOT_READY, and unknown isolation gives UNKNOWN.
- **Typed failure.** Malformed input of any shape yields UNKNOWN or REFUSED: lists, dicts, sets, numbers, bytes,
  None, or well-typed strings that no pattern accepts, anywhere in the profile, bindings, account facts, grants or
  stored objects. It never raises an exception. Only validated accounts are ever used as keys or iterated later.
  Reasons never echo an unvalidated value. A catch-all returns UNKNOWN for anything unforeseen, and tests show it
  is not what handles the known malformed shapes.
- **Exact version binding.** The profile must name an exactly reviewed product and `VERSION()` string from
  `SUPPORTED_PROFILES`; today that is only `mysql` / `8.0.46-0ubuntu0.24.04.5`, the build of the 30 Nov run.
  A missing version, `8.0.46` alone, any other build, or another flavour is UNKNOWN. The bound `system` accounts
  must equal that build's built-ins (`mysql.infoschema`, `mysql.session`, `mysql.sys`); otherwise the inventory
  is incomplete and the result is UNKNOWN.

- **Typed, complete attestation.** It must include all of the following, or the result is UNKNOWN:
  - `profile`;
  - `bindings` for every role: world, updater, writer, resolver, readback, dba, system and role (MySQL roles);
  - role, proxy and lock facts for exactly the bound accounts;
  - the full grant inventory;
  - the stored-object inventory, even if it is empty;
  - the `role_graph` (D2): every `mysql.role_edges` edge (role, grantee, admin option), every
    `mysql.default_roles` row, and the global `mandatory_roles` and `activate_all_roles_on_login` values.

  Exactly one writer and one resolver must be bound. A missing one is UNKNOWN; two of either is REFUSED.
  Missing *required* privileges no longer refuse isolation (a missing right weakens nothing); they make readiness
  NOT_READY.
- **Supported profile only.** The attested profile must be MySQL 8.0 with `partial_revokes` OFF and
  `lower_case_table_names` 0, 1 or 2. Anything else is UNKNOWN, and is still judged case-insensitively so that real
  violations refuse. MariaDB and partial revokes would need their own rules and are not guessed.
- **Schema-level grants are LIKE patterns.** `%` and `_` are wildcards and `\` escapes. Case folding follows
  `lower_case_table_names`. A pattern that reaches `acore_pb59_custody` (for example `acore%`, `%`, or an unescaped
  `acore_pb59_custody`) is REFUSED for every non-dba role. A dangling escape is UNKNOWN. Table and column names
  are literal, compared under the same case rule.
- **Every required privilege.** The custody set is seven tables: the five custody tables plus the #184 grant
  ledger (`pb59_custody_grant_set`, `pb59_custody_grant_candidate`). The writer needs SELECT on all seven, INSERT
  on all but `pb59_custody_store` (the dba provisions the store row; disposable R1 showed the writer never inserts
  it), `UPDATE(last_generation)`, and the schema `LOCK TABLES` below. The resolver needs SELECT on all seven, the
  four clearance-column UPDATEs, DELETE on both `active_*` tables, and the schema `LOCK TABLES`. Anything missing is
  NOT_READY; anything beyond is REFUSED.
- **Locking-read exception (CS01 #80 7423123607 D1, option A).** On 8.0.46 `SELECT ... FOR UPDATE` needs more than
  SELECT (disposable R1, R3, R8). Exactly `LOCK TABLES`, at schema level, on the literal custody schema
  (`acore_pb59_custody`, or escaped `acore\_pb59\_custody`), without GRANT OPTION, is allowed for the writer
  and the resolver only. Any wildcard pattern, any other privilege at schema level, any other role, a table-level
  form, or a grant through a role stays REFUSED.
- **Role graph (CS01 D2; disposable R7).** A granted role is part of the holder's rights whether or not it is
  active or default, because the holder can run `SET ROLE ALL`. So:
  - no service or system account may hold any role. Each one's effective rights are its own grants plus the grants
    of every role it can reach transitively (roles granted to roles, cycles tolerated, and ordinary accounts granted
    as roles), judged by the same rules, so a reason names the role that reaches custody
    (`... (world) via role 'pb59_inner'@'%': custody privilege not allowed`);
  - `WITH ADMIN OPTION` is named;
  - `mandatory_roles` must be empty, and `activate_all_roles_on_login` OFF;
  - a role edge whose role is not a bound account has unknown rights: UNKNOWN, unless a refusal already applies.
    An edge granted to an unbound account is REFUSED;
  - role accounts must be locked and unproxied, and a role account as the definer of a definer-context object is
    REFUSED;
  - an `any_role` fact that contradicts the graph is UNKNOWN, and the graph is still judged;
  - roles held only by the dba, and roles nobody holds, are accepted.
- **Global grants.** A service may hold no global privilege except USAGE. Dynamic privileges count:
  `SET_USER_ID` and `SYSTEM_USER` are refused.
- **The `system` role: an exact built-in exception (CS01 #68 7425977446 §1).** It covers the built-in
  `mysql.sys`, `mysql.session` and `mysql.infoschema` of exactly the supported build, and only exact facts:
  - each must be attested locked and unproxied, and must hold no role (the role graph refuses any edge to it);
  - **grants:** exactly the build's 24 grant facts, global and object-level, as the R6 observer read them on a
    fresh 8.0.46 (for example `mysql.infoschema` global SELECT, `mysql.session` SUPER and SELECT on `mysql.user`,
    `mysql.sys` TRIGGER on `sys`). Any extra fact is REFUSED, even an administrative global or a narrower column
    grant. A GRANT OPTION is REFUSED. A missing fact is UNKNOWN: it is no longer the reviewed build;
  - **objects:** the objects whose definer is a built-in must be exactly the build's inventory of 150 (100 views,
    26 procedures, 22 functions, all INVOKER, plus two DEFINER triggers), compared as a digest of their (type,
    schema, name, definer, SQL SECURITY). A difference is UNKNOWN. Definer-context objects may run as a built-in
    only if they are the build's own: any other, including an INVOKER object turned DEFINER, is REFUSED. Those two
    triggers must also match their reviewed definition digests (timing, event, table, orientation and statement);
    a changed definition is REFUSED;
  - under an unsupported build, no built-in grant or object is judged: UNKNOWN. The exception is never extended by
    account name or version alone.
  Every stored-object fact now carries `definition_sha256`, so the observer must read definitions as the dba.
- **Character tables (CS01 #68 7425977446 §4: an isolated least-privilege proposal, not a live grant).** The
  attestation names the bound `character_schema`: a literal name, distinct from the custody schema. The format-2
  record refuses to emit unless it is exactly the startup binding's character schema.
  - The protected-grant writer must hold exactly table-level `INSERT` on `item_instance` and `character_inventory`
    there, which readiness requires. Any other right in that schema is REFUSED: another table, `SELECT`, `UPDATE`,
    `DELETE`, `TRIGGER`, a column-level `INSERT`, a schema-level grant matching it, or `GRANT OPTION`. Without
    `UPDATE` and `DELETE`, `REPLACE` and upserts are impossible (disposable W4).
  - The operator (resolver) and readback accounts may hold nothing there beyond `SELECT` and schema-level
    `LOCK TABLES`. Their reads are justified separately (U6, clearance), and any write is REFUSED. These additions
    are never for the operator, world or observer.
  - World and updater write character data by design and are not judged on that schema. **Not judged does not
    mean attested safe** (CS01 #68 7426481252): their character permissions are outside this narrow rule. What
    the policy requires of them is binding uniqueness and no protected-custody right. Their ordinary schema
    mutations remain subject to the enforced writer exclusion.
  - **Residual trust boundary.** `INSERT` can still mint arbitrary rows outside the application. These grants do
    not authenticate a grant, and the database will not reject such a row. The dedicated principal and session,
    inaccessible credentials, the bound sealed ledger, the native write owner, admission and drain, and the
    duplicate-key refusal remain mandatory.
  - **Separation (confirmed by CS01, #68 7426481252, for the initial isolated design):** the custody `writer` is
    the one dedicated principal, and it also performs the two protected-grant `INSERT`s, on the exact physical
    lease that holds custody. It is distinct from the world, updater, operator and readback accounts. No ordinary
    server connection or shared credential may hold grant authority. If the provider can't keep this separation,
    activation is refused and the design goes back for review.
- **Stored objects.** Every trigger and event, and every `SQL SECURITY DEFINER` routine or view, runs with its
  definer's rights. If the definer holds custody rights (writer, resolver, dba or a role), or is not a bound
  account, the object is a bridge and is REFUSED. INVOKER objects are judged by their caller's grants.
- **DBA credential reuse.** An account bound to two roles, for example dba plus world, is REFUSED.

**Tests:** `test_grant_isolation_policy.py`, 22 tests. Every rule is covered by an adversarial case that fails for
that rule's own reason. 29 targeted mutants: all killed (first round). The 7308591977 corrections add 10 tests:
- typed failure: 232 malformed shapes, CS01's two reported crashes, top-level garbage and the catch-all;
- version binding;
- readiness.

All 19 targeted mutants on the new logic are killed; a 20th found a redundant check, which was removed.

The D2 and D1-A extension (CS01 #80 7423123607) adds 15 tests, for 37 in total: R7's inactive role, nested roles,
cycles, an ordinary account granted as a role, the lock exception not passing through a role, admin option, dba
roles, the two global settings, unknown and unbound edges, fact/graph agreement, role account lock, proxy and
definer, the exact lock exception and its boundaries, the store-row INSERT, and the grant ledger tables. Of 19
targeted mutants, 18 are killed. The survivor stops a writer's `LOCK TABLES` reached through a role from counting
for readiness; it is equivalent today, because any role on a service account is already refused.

The R6 built-in correction adds 4 tests (41 in total) and makes the fixture's system accounts exactly the observed
built-ins. 7 targeted mutants: 6 killed; the seventh found a redundant GRANT OPTION guard, which was removed.

The CS01 §1/§4 extension (format change: `character_schema`, `definition_sha256`) adds 14 tests, for 55 in total.
The fixture's built-in objects are the 150 observed (`builtin_objects_mysql_8.0.46.json`). 12 targeted mutants on
the new rules: all killed. The format-2 vectors were regenerated with the new checker blob, and the handoff gained
a test that the attested character schema must be the bound one.

**Still needs an operator.** The checker judges only what it is given. Completeness of the grant and stored-object
inventories, including dynamic and routine grants (`mysql.procs_priv`, `mysql.global_grants`), and the
account-to-role mapping are per-run operator attestations, never continuous trust.

**Lifecycle (for Codex).** The custody schema must stay on the **same authoritative instance, in the same
backup/restore unit,** as `acore_characters`. A restore that brings back one without the other breaks the custody
invariants. Stock game-schema rights are unchanged; changing them needs owner review.

## 3. Coordination with Codex (F1)

There is no competing store implementation here. The one design change this policy needs from the store is to
**provision the five tables in a dedicated schema**, not `pending_db_characters`, and to have the writer connect
with its own account. The writer's statements are schema-unqualified, so the schema is a connection choice.
