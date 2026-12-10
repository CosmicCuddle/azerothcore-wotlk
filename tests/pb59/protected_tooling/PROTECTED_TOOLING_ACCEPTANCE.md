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

### Results (A)

Run from tooling commit `598bddbd` against a disposable stock mysqld 8.0.46 (`--skip-networking`, socket only).

| Run | Evidence | Exit | Result |
|---|---|---|---|
| Acceptance | `tool-a1/privilege_walker_report.json` sha256 `92f653cd33dbb602884ec955c1e777e31ad1a87fb3b7248df85903c8b2332787` | 0 | 246 checks, 0 failed; 3,024 server probes; 22 cases, every verdict as expected |
| Mutants | `tool-am1/privilege_walker_mutants.json` sha256 `d8514beb932f31399c465516a7cf8ab49235be4421e61c1d3c877b8c1229b078` | 0 | 11 of 11 killed |

Checks by evidence class: 178 `REAL_MYSQL` (server login, `CURRENT_USER`, `CURRENT_ROLE`, SHOW GRANTS and probe
results), 22 `VERDICT`, 20 `REFUSE` reason checks, 24 `HARNESS` (grant-table checksums before and after, parser and
vocabulary), and 2 `FORGED` (the cycle, written into `mysql.role_edges` because the server refuses a circular grant
with error 4027).

Verdicts: 7 cases accept (exact recursive roles, multiple declared roles, exact host identity, anonymous account
removed, `activate_all_roles_on_login` OFF and ON, mandatory role declared). 15 refuse: a second role hidden by the
default state, `WITH GRANT OPTION`, `WITH ADMIN OPTION`, a global privilege, `PROXY`, a wrong declared host, an
anonymous account shadowing the worker, a reachable role that can log in, an undeclared mandatory role, a mandatory
role reached by `SET ROLE ALL`, root declared as the worker, a wildcard schema grant, unknown vocabulary, a partial
revoke, and a role cycle.

Each mutant removes one rule: role recursion, mandatory roles, the `all`/`none` states, the admin option, proxy grants,
unknown observations, probe disagreement, cycle detection, `activate_all_roles_on_login`, the identity prediction, or
unlocked roles. A mutant counts as killed only when its run exits 1 and prints `FAIL` lines.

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

### Results (H)

Run from tooling commit `598bddbd` against the same kind of disposable mysqld 8.0.46.

| Run | Evidence | Exit | Result |
|---|---|---|---|
| Acceptance | `tool-h1/commit_proxy_report.json` sha256 `7d21dc32560ba6a161db48b006bdd3e1f57a42d06b294c28fa61023989174ea0` | 0 | 255 checks, 0 failed; 34 relay cases |
| Mutants | `tool-hm1/commit_proxy_mutants.json` sha256 `604b24782ab82344707ff537c181d10c7b563fca8fd1738ceb60aea4c5c66f4b` | 0 | 14 of 14 killed |

Checks by evidence class: 143 `REAL_MYSQL` (server replies, lost acknowledgements, oracle readback of rows, Performance
Schema transaction state, worker sessions gone), 45 `RELAY` (fault and outcome records), 5 `NO_FALLBACK` (the outcome
fails on ambiguous or opaque traffic), and 62 `HARNESS` (57 parser checks with no server: 38 classification,
11 attribute blocks, 7 statement lifecycle, 1 framing; plus the legacy matcher comparison).

Real-MySQL relay cases:
- **Applied and not applied, each with independent readback by the root oracle:**
  - `COMMIT` with a query attribute, `COMMIT` without the attribute capability, a prepared `COMMIT` run by statement
    ID, and `COMMIT RELEASE` (raw client);
  - the same through libmysqlclient: plain, with `mysql_bind_param` attributes, and prepared;
  - `COMMIT AND CHAIN` as the first commit; and at the chain boundary (`skip=1`: the first chained COMMIT passes and
    the Performance Schema shows the new transaction `ACTIVE`; the second is faulted). Through libmysqlclient, the
    first and the second COMMIT of a chain, in both modes.

  In `applied` mode the row is committed and the client gets no acknowledgement. In `not_applied` mode the row is
  absent. In both, the worker sessions are gone.
- **Statement lifecycle:** `COM_STMT_RESET` keeps the ID; `COM_STMT_CLOSE`, `COM_RESET_CONNECTION` and
  `COM_CHANGE_USER` drop it, and the server confirms with error 1243; the same ID on another connection is a different
  statement.
- **Negative controls:** eight non-COMMIT statements (`SELECT 'commit'`, `` SELECT `commit` ``, `#commit`,
  `/* commit */ SELECT 1`, `SELECT 1 -- commit`, `SET @commit = 1`, `COMMITTED`, `SELECT 1`) and a `ROLLBACK` with a
  commit comment are never faulted; the rolled-back row is absent, and the armed relay then faults the real COMMIT
  that follows. An executable comment (`/*!...*/`), several statements in one packet and a malformed attribute block
  are recorded as ambiguous, are never faulted, and make the outcome fail.
- **Opaque:** a raw TLS connection and a compressed CLI connection are opaque; nothing is faulted and the outcome
  fails.
- **Unarmed:** with no fault armed, every statement passes through unchanged.

The legacy matcher used by the frozen suites, compared on the same packets: it matches a plain COMMIT with an empty
attribute block, misses COMMIT with one attribute, `AND CHAIN` and a prepared COMMIT run by ID, and matches
`#commit`, a comment.

Each mutant removes one rule: attribute parsing, statement close, `COM_RESET_CONNECTION` and `COM_CHANGE_USER`
dropping IDs, per-connection IDs, the outcome's uncertain-traffic check, line comments, executable comments, several
statements, the chain kind, `not_applied` not forwarding, `applied` forwarding, `skip`, and TLS detection.

## Remaining limitations

A (walker):
- **Privileges with no effect-free probe** are judged from the grant tables and SHOW GRANTS only:
  - `REFERENCES`, `TRIGGER`, `SHOW VIEW`, `EVENT`, `ALTER ROUTINE`, `CREATE TEMPORARY TABLES`, `SHOW DATABASES`;
  - `RELOAD`, `SHUTDOWN` and the replication privileges;
  - `PROXY`, `SET_USER_ID`, and most dynamic privileges. `ROLE_ADMIN` and `SYSTEM_VARIABLES_ADMIN` are probed.

  The verdict still requires each of these to be on the allow-list, so none is accepted silently.
- **Two probes act when they are allowed.** `SET GLOBAL max_connections` writes its own current value, and
  `LOCK TABLES` takes and releases a read lock. All other probes change nothing.
- **Routine EXECUTE.** Probes call only routines the caller marks safe. When the pin's role matrix is run, the E4 and
  marker routines are not called by the walker; their EXECUTE is judged from metadata and SHOW GRANTS, and the routine
  runners prove the behaviour.
- **Identity** is modelled for socket logins (`localhost`) only. TCP host, IP and DNS matching is not.
- **Schema names in schema-level grants are patterns.** An unescaped `_` is a wildcard, so
  `GRANT ... ON pb59_e4_fixture.*` reads as unknown and refuses. A pin that uses schema-level grants must escape the
  name (`pb59\_e4\_fixture`) or use table-level grants.
- **Role states.** `login`, `all` and `none` are evaluated. `all` is the superset, so any `SET ROLE <subset>` is covered
  by the verdict. Subsets are not probed one by one.
- **Not modelled; these refuse:** partial revokes, `PROXY`, unknown account attributes, cycles, and roles that can log
  in. `DEFINER` routines are reported as surfaces but not judged.
- **Vocabulary** is the static privilege columns and dynamic privileges of a stock 8.0.46 server. MySQL 8.4 needs its
  own vocabulary check; it is not run here.

H (relay):
- **Implicit commits are never faulted.** DDL, `BEGIN` or `START TRANSACTION` while a transaction is open,
  `SET autocommit = 1`, `LOCK TABLES` and similar statements are recorded only. A COMMIT inside a stored procedure
  (`CALL`) is invisible to the relay.
- **Not tracked:** SQL-level `PREPARE` and `EXECUTE`, and `XA COMMIT`, are flagged `unsupported`.
- **TLS and compression connections are opaque.** The relay cannot fault them, and its outcome fails if they appear.
  Fault runs must use plain socket connections; the matrix runs already do.
- **Applied-mode server error.** The case where the server answers the faulted COMMIT with an error is checked by
  `Proxy.outcome()` but not produced by any case, because a COMMIT error cannot be produced on demand here.
- **Finding: the server ran a "malformed" block as a COMMIT.** In `raw_malformed_attributes`, the server accepted an
  attribute block with an unknown type byte (`0x63`), ran the COMMIT and committed the row. The relay classed it
  `ambiguous`, did not fault it, and its outcome failed. So the server is more lenient than the relay's parser, and
  the relay errs on the side of refusing.
- **Frozen suites unchanged.** They keep `run_grant_txn_db_acceptance.Proxy`. This relay is meant for the matrix's H
  rows on the integration pin; binding it there is pin work, not done here.
