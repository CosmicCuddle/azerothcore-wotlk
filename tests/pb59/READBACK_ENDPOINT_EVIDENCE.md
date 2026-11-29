# Readback endpoint evidence policy (U1–U5): limits, native prerequisites and follow-on experiments

Coordination #80 7258556032. This is test-only development on Core138 `a2f17937990b54f0ea4589f2b89358935a73011e`.
`PB59ReadbackEndpointEvidence.h` is a pure policy over records the caller supplies. It has no caller and does no
file-system, socket, `/proc` or credential access. It doesn't change `PB59ReadbackConnectionSetup.h`,
`PB59ReadbackSessionIdentity.h` or the decoder and retained-gate lane, and it grants no authentication, release or
custody authority.

## What the policy decides

| Check | Input record | Trusted only when | Otherwise |
|---|---|---|---|
| Path syntax | configured string | absolute, ≤107 bytes, no empty, `.` or `..` component, no control character, no trailing `/` | Refused |
| U1–U3 socket entry | lstat of the final path | a socket (not a symlink or other type), owned by the server uid | Refused |
| U4 directories | lstat of every prefix from `/` | a directory owned by root or the server uid, with no group or other write (sticky world-writable directories are refused) | Refused |
| Reviewed alias, e.g. `/var/run → /run` | lstat of the alias link and its parents | the link is a root-owned symlink whose `readlink` is exactly the reviewed target, and its parents are trusted; it matches whole components only, with no chained or relative resolution | Refused |
| Evidence completeness | records | exactly one known record per prefix | missing or unreadable is **Unknown**; a duplicate is Refused |
| U5 peer | post-handshake uid, pid, start time, executable | all four observed and equal to a complete expectation | an observed mismatch is Refused, which takes priority over a missing field (Unknown) |
| Combine | path, peer | both Trusted | Refused dominates Unknown, which dominates Trusted |

Tests: `tests/pb59/readback_endpoint_evidence_checks.cpp`, 47 checks. Passes on GCC and Clang with
`-Wall -Wextra -Werror`, and with GCC ASan+UBSan. 11 mutants were injected and all are caught.

## Residuals (TOCTOU and what this cannot prove)

- The path records are a snapshot. A trusted directory chain makes replacement need root or the server account,
  but the socket can still be replaced between the lstat and the connect by that account, or by root.
- The peer record is gathered **after** the client handshake. It detects a wrong peer; it doesn't authenticate the
  server before the client offers credentials. Whether a credential is exposed depends on the authentication
  plugin and transport. It is not universally plaintext, and needs native proof.
- `Trusted` says the evidence is consistent. It isn't a proof of least privilege, schema stability or writer
  exclusion.
- A caller that gathers records non-atomically, or from a different mount namespace, can feed consistent but wrong
  records. Gathering them is a separate reviewed collector, not part of this header.

## Native prerequisites (isolated environment only; none approved here)

1. The installed client library exposes the connected fd (`mysql_get_socket` or an equivalent) on both the MySQL and
   MariaDB connectors, and `getsockopt(SO_PEERCRED)` works on it.
2. A reviewed collector that does lstat per prefix with `O_PATH` or `openat`, reads the peer credential, and reads
   `/proc/<pid>/stat` start time and `exe` of the *recorded* server only.
3. The actual socket path, its alias layout (`/var/run`, `/run`) and the server uid on the target host.
4. The behaviour of the authentication plugin (`unix_socket` or `auth_socket`, versus a password plugin) and of
   client plugin negotiation, per server flavor and version.

## Flavor-aware grant verification (documentation only; U6 is not implemented)

- `SHOW GRANTS` output differs between MySQL 8 and MariaDB: quoting, `IDENTIFIED BY`/`VIA` clauses, role grants
  (`GRANT role TO user`), default roles, and `PROXY` rows.
- Inherited privileges, through roles or anonymous accounts, don't appear as the user's own rows.
- **Proposal:**
  - parse per flavor against an exact allowlist: `USAGE ON *.*` plus `SELECT` on the three named tables of one
    schema;
  - require `CURRENT_ROLE()` = `NONE`, no default roles and no `PROXY`;
  - cross-check with `information_schema.USER_PRIVILEGES` / `SCHEMA_PRIVILEGES` / `TABLE_PRIVILEGES`, filtered to
    `CURRENT_USER()`.
- **Never copy grant rows that carry authentication material into a report.** Redact the `IDENTIFIED …` and
  `VIA … USING …` clauses before comparing.
- A server reached without peer trust can fabricate all of this. Grants are a consistency check, never trust.

## Metadata-lock experiments (hypotheses only; U7 is not implemented)

1. **H1:** in a `READ ONLY` consistent-snapshot transaction, `SELECT 1 FROM t LIMIT 0` takes a shared metadata lock
   on `t` that is held until the transaction ends. Concurrent `ALTER TABLE t` waits on it.
2. **H2:** DDL committed after the snapshot starts but before the first access to `t` makes that access fail with
   "table definition has changed" (MySQL `ER_TABLE_DEF_CHANGED`; check MariaDB's equivalent).
3. **H3:** a waiting `ALTER` doesn't affect our read result. "The ALTER waited" is not evidence that our read failed
   or was protected.
4. **H4:** a snapshot doesn't exclude writers. A writer committing after the snapshot starts isn't visible, and isn't
   detected, without a separate save-ordering proof.

**Each needs a controlled native check on MySQL 8 and MariaDB** (two sessions, scripted timing, a disposable
schema) before any reordering of `Inspect`/`Begin` is proposed for runtime use.
