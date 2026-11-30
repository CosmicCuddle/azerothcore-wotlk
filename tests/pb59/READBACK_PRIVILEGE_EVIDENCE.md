# U6 least-privilege evidence contract and native authentication evidence plan

Coordination #80 7275221839, item 2. This is test-only development. `PB59ReadbackPrivilegeEvidence.h` is a dormant,
pure judgement over normalized facts. It retrieves no grants, runs no SQL, holds no credentials and has no caller.

## The contract

The verdict is `LeastPrivilege` only when **every** fact is known and:
- `CURRENT_USER()` equals the expected `'user'@'host'` exactly;
- global privileges are exactly one `USAGE` row, with no grant option;
- there are no schema-level and no column-level privileges;
- table privileges are exactly `SELECT` on the three expected tables (`character_inventory`, `item_instance`,
  `character_gifts`) in the expected schema, one row each, with no grant option;
- no role is granted or active, and there is no `PROXY` grant in either direction.

It **refuses** on any observed violation: a wrong identity, a fact for another grantee, any other or unknown privilege
type, a fourth table, another schema, a duplicate fact, a grant option, a role, a proxy grant, a control character,
or any field carrying authentication material. Authentication material means the whole words IDENTIFIED, PASSWORD,
VIA or USING, an `AS '…'` clause, or a `*` hash marker, matched case-insensitively. Refusal reasons are static text
and never echo the input.

Observed refusals are checked first, so an unknown fact can't mask them. A missing fact otherwise gives `Unknown`,
and so does an absent or repeated `USAGE` row.

**Tests:** `tests/pb59/readback_privilege_evidence_checks.cpp`, 57 checks, covering MySQL and MariaDB controls.

## Why facts, not `SHOW GRANTS` (flavor differences)

| Topic | MySQL 8 | MariaDB 10.x/11.x | Consequence |
|---|---|---|---|
| `SHOW GRANTS` text | quoting and backticks; `GRANT role TO user` rows; partial revokes | different quoting; `IDENTIFIED VIA plugin USING '…'` may appear on the USAGE row in older versions | **Not parsed.** It can carry authentication material. |
| Structured privileges | `information_schema.USER_/SCHEMA_/TABLE_/COLUMN_PRIVILEGES` (GRANTEE, PRIVILEGE_TYPE, IS_GRANTABLE) | the same views | the proposed collector source |
| Role-inherited privileges | not shown as the user's own rows; `CURRENT_ROLE()` returns `NONE` | not shown; `CURRENT_ROLE()` returns `NULL` | the collector normalizes this to `anyRoleActive`. Granted roles (`mysql.role_edges` or `mysql.roles_mapping`) are usually **unreadable** to a least-privileged account, so `anyRoleGranted` stays **Unknown** unless an operator-attested fact is supplied |
| PROXY | `mysql.proxies_priv`, unreadable to the account | the same | `anyProxyGrant` stays **Unknown** unless operator-attested |

**Collector status: UNRESOLVED.** Without operator-attested role and proxy facts, the verdict is `Unknown`, never
`LeastPrivilege`. That is deliberate. No collector is implemented here, and none should run before endpoint trust
holds (`PB59ReadbackEndpointEvidence.h`), because a fake server can fabricate every fact.

## Native authentication evidence plan (minimal; nothing executed, nothing approved)

Goal: establish whether the readback account can authenticate **without sending a reusable secret**, and what the
connector exposes, before any runtime design relies on it. All of it runs in an isolated disposable environment with
fictional accounts.

| # | Question | Minimal experiment | Pass criterion |
|---|---|---|---|
| A1 | Socket-credential auth works for a dedicated OS user | MariaDB: `IDENTIFIED VIA unix_socket`; MySQL: `IDENTIFIED WITH auth_socket`; connect over the Unix socket as that OS user | login succeeds, and the same account from another OS user fails |
| A2 | No secret crosses the socket | capture the client side of the handshake (strace or a socket shim) for A1 | no password-derived bytes are sent |
| A3 | The client refuses a plugin downgrade | point the client at a fake socket server that requests `mysql_clear_password` or `mysql_native_password` | the client sends nothing secret, or the connection is refused (connector options such as `MYSQL_ENABLE_CLEARTEXT_PLUGIN` off; record the defaults) |
| A4 | Connector fd access | call `mysql_get_socket` (or the equivalent) after connect, on both connectors | an fd is returned, and `SO_PEERCRED` gives the server's pid, uid and gid |
| A5 | Pre-credential vs post-handshake | record which checks are possible before `mysql_real_connect` (path evidence only) and which only after (peer credentials) | written result; peer evidence is never called pre-auth |
| A6 | Verified TLS alternative, TCP only | `SSL_MODE_VERIFY_IDENTITY` with a pinned CA and server certificate; the Core client today offers only DISABLED or REQUIRED | the handshake fails with a wrong certificate or name, and succeeds with the pinned one |

None of these is approved by this document. The combined native approval scope is in `READBACK_MDL_EXPERIMENTS.md`.
