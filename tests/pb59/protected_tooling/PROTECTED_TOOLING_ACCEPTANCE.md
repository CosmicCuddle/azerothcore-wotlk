# PB59 protected-operation test tooling: privilege walker (A) and COMMIT relay (H)

TEST-ONLY. Bounded tooling task approved by CS01 (#80 7590080485), proposed in #80 7565036153. Nothing under `src/`
changes and nothing here is integration code. The frozen protected-operation matrix
(`tests/pb59/PROTECTED_OPERATION_ACCEPTANCE_MATRIX.md`, `04ccaf21`, B-rows added in `9cf0711a`), #258, #263 and every
earlier fixture, runner and evidence directory are unchanged. The frozen suites keep their own `Proxy`; this relay is a
separate module for the matrix's group H rows when Codex's integration pin lands.

All runs used a fresh disposable mysqld 8.0.46 (`--skip-networking`, socket and datadir under the run's `--root`), one
server at a time, under the standing disposable approval (`owner-approved:#80-7422774902`). Passwords are random per run
and reach clients only through the environment. No MySQL 8.4, live DB, hosted CI, new dependency, merge or deploy.
Every report sets `release_acceptance: false`.

## Files

| File | Role |
| --- | --- |
| `disposable_mysql.py` | Fresh mysqld, read-write root oracle, persistent `mysql` CLI sessions with a per-statement timeout. |
| `privilege_walker.py` | A: walk of one declared account, SHOW GRANTS cross-check, worker probes, verdict. |
| `run_privilege_walker_acceptance.py` | A: fixture schema, roles and logins, 22 cases with hand-written allow-lists. |
| `privilege_walker_mutants.py` | A: 11 mutants, each removing one safeguard from a copy of the walker. |
| `commit_proxy.py` | H: protocol-aware relay that loses one COMMIT acknowledgement. |
| `raw_mysql.py` | H: minimal classic-protocol client for exact packets (prepared IDs, stale IDs, TLS, malformed blocks). |
| `commit_client.cpp` | H: stock libmysqlclient paths (`mysql_commit`, `mysql_bind_param`, `mysql_stmt_execute`, chain). |
| `run_commit_proxy_acceptance.py` | H: parser checks and 34 relay cases with independent root read-back. |
| `commit_proxy_mutants.py` | H: 14 mutants, each removing one safeguard from a copy of the relay. |

## Evidence classes

- `REAL_MYSQL`: read from, or observed on, the disposable server: root-oracle reads, worker probes and login
  identity (A); root read-back on the server's own socket, never through the relay, and client results (H).
- `FORGED` (A only): the case writes the grant tables directly to build a state that the server's own statements refuse.
- `HARNESS`: in-memory checks with no server: the walker vocabulary change (A); classifier, attribute parser,
  framing and lifecycle bookkeeping (H).
- `RELAY` / `NO_FALLBACK` (H): the relay's own record of what it saw and whether it fired.

## A. Effective-privilege walker

**Two parties.**
- **The root oracle** only reads. Each statement must start with `SELECT` or `SHOW`, and anything else raises an error.
- **The restricted worker** is a separate login, and every probe runs on it. If the worker login resolves to the
  oracle's own account, the walker refuses.
- **No grant changes.** For every case, a `CHECKSUM TABLE` of the nine grant tables is taken before and after the walk
  and probes, and the two must match.

**What is walked.** For one declared `user@host`:
- **Identity.** The walker predicts which account a socket login lands on: literal hosts before patterns, then named
  users before anonymous ones. The worker's `CURRENT_USER()` must agree. If the login lands elsewhere, probing stops,
  because the probes would describe another account.
- **Account attributes.** Any unknown `User_attributes` key refuses. A partial-revoke `Restrictions` key is one.
- **Role graph.** The walker reads `mysql.role_edges` and `default_roles`, `@@mandatory_roles` and
  `@@activate_all_roles_on_login`, and expands roles recursively with cycle detection. Three states are computed:
  - **login:** the default roles, or every granted role when `activate_all_roles_on_login` is ON;
  - **all:** `SET ROLE ALL`, the most a worker can reach on its own, mandatory roles included;
  - **none:** `SET ROLE NONE`.
- **Privileges.** Global static (`mysql.user` `*_priv` columns) and dynamic (`global_grants`, with grant option);
  schema (`mysql.db`); table; column; routine; `PROXY`; and `WITH ADMIN OPTION` on role edges. Anything outside the
  8.0.46 vocabulary is unknown. So is a schema grant whose name is a pattern (`%` or an unescaped `_`).
- **Surfaces.** `SQL SECURITY DEFINER` routines the worker can execute are reported with their definer.

**Cross-checks.**
- **SHOW GRANTS.** The server's own `SHOW GRANTS FOR <account> USING <active roles>` is parsed for every state and must
  equal the walk. An unparsed line, such as a partial-revoke `REVOKE`, counts as a disagreement.
- **Probes.** In each state the worker runs effect-free probes, and each result is predicted from the walk alone:
  - DML: per-column `SELECT`, `INSERT` and `UPDATE`, all `WHERE FALSE`, plus `DELETE`;
  - DDL that the server checks for privilege before failing on the object: `DROP VIEW` on a base table (1347),
    `CREATE TABLE IF NOT EXISTS` on an existing table, `ALTER ... RENAME COLUMN` of an absent column (1054),
    `CREATE INDEX` on an absent column (1072), `CREATE VIEW` over an existing name (1050), and `CREATE PROCEDURE` or
    `FUNCTION` over an existing name (1304);
  - `LOCK TABLES` followed by `UNLOCK`;
  - grants to an absent account: `GRANT ... TO` (1410 when allowed) and role `GRANT` (3523 when allowed);
  - global privileges: `SHOW ENGINE INNODB MUTEX`, `INTO OUTFILE` an impossible path (1290 with FILE),
    `SET GLOBAL max_connections` to its own value, and `CREATE USER IF NOT EXISTS root`;
  - reads of `performance_schema.threads` and `mysql.user`;
  - `CALL` or `SELECT` of routines the caller marks safe.

  A server error outside the recognised allow and deny codes is an unknown observation.

**Verdict.** ACCEPT only when all of the following hold. Allow-lists are written by hand per case and never derived
from the walk.
- The identity is exact.
- Nothing is unknown.
- The role graph has no cycle.
- No reachable role can log in.
- Every privilege in every state is on the allow-list.
- SHOW GRANTS agrees in every state.
- Every probe agrees.

RESULTS_A

## H. Protocol-aware COMMIT relay

**Recognition.**
- **Framing.** The relay frames both directions and follows the greeting, the handshake response (negotiated
  capabilities) and authentication, including `COM_CHANGE_USER`. In the command phase only packets with sequence 0 are
  commands.
- **COM_QUERY.** The text is found after the query-attribute block when `CLIENT_QUERY_ATTRIBUTES` is negotiated. The
  block is parsed by count, set count, null bitmap, bind flag, types, names and values.
- **Prepared statements.** For `COM_STMT_PREPARE`, the statement is classified and its ID is taken from the server's
  `PREPARE_OK`. A failed prepare is not tracked. `COM_STMT_EXECUTE` looks the ID up on that connection only.
  `COM_STMT_CLOSE`, `COM_RESET_CONNECTION` and `COM_CHANGE_USER` drop IDs; `COM_STMT_RESET` keeps them.
- **What counts as a COMMIT.** `COMMIT [WORK] [AND [NO] CHAIN] [[NO] RELEASE] [;]`, with only whitespace, `/* */`,
  `-- ` and `#` comments around it. Quoted strings and identifiers are skipped, never parsed for keywords.
- **Kinds.** The relay records one of:
  - `commit`, `commit_chain` or `commit_release`;
  - `not_commit`;
  - `implicit_commit`: `BEGIN`, `START`, DDL, `SET` and similar. These are recorded and never faulted;
  - `unsupported`: `XA COMMIT`, and SQL-level `PREPARE`, `EXECUTE` and `DEALLOCATE`;
  - `ambiguous`: `/*!` and `/*+` comments, several statements, unterminated comments or strings, malformed COMMIT
    grammar, non-UTF-8 text, malformed attribute blocks, split or unknown commands;
  - `opaque` connections: TLS requested, compression negotiated, or a pre-4.1 protocol.
- **Faults.** A fault is only ever injected on a recognised COMMIT kind:
  - `applied`: the COMMIT is relayed, the server's reply is read and recorded as OK or an error, and both sides are
    closed;
  - `not_applied`: both sides are closed without sending it.

  `skip=N` lets N matching COMMITs through first. The relay fires at most once.
- **No fallback.** `Proxy.outcome(kind)` passes only when all of these hold:
  - exactly one fault fired;
  - it was of the expected kind;
  - in `applied` mode, the server reply was OK;
  - no `ambiguous`, `unsupported`, `opaque` or socket-error event was seen.

  Uncertain traffic is relayed unchanged and recorded, so it can never be counted as a fault.

RESULTS_H

## Remaining limitations

LIMITS
