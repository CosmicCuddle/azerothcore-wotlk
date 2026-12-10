# PB59 stored-program definition attestation (tooling task D)

TEST-ONLY. Approved by CS01 in #80 7592511863. This is a child of the protected tooling branch (#266, `7d257382`),
which is unchanged, and it extends that branch's read-only privilege-walker oracle. Nothing under `src/` changes.

It covers the "definer definitions" half of #81 7553047783 item 2, as test tooling only. **It does not prove a runtime
fence.** It attests the definitions at one instant. Something else must serialize definition changes against the
protected transaction through COMMIT.

## Files

| File | Role |
|---|---|
| `definition_attestation.py` | `snapshot()` takes the authority manifest; `attest()` compares the server with a pinned manifest. |
| `run_definition_attestation.py` | Disposable-server acceptance: 36 cases, each changing one thing, attesting, restoring and re-attesting. |
| `definition_attestation_mutants.py` | Removes one rule from a copy of the module and reruns the acceptance. |

## What is attested

Everything is read from `information_schema` by the oracle, with free text read as `HEX()` so the comparison is on
exact bytes.

- **Routines (`ROUTINES` and `PARAMETERS`):**
  - identity (schema, name, type) and return type;
  - body, language and parameter style;
  - `DETERMINISTIC`, SQL data access and `SQL SECURITY`;
  - `sql_mode`, comment and definer;
  - `character_set_client`, `collation_connection` and database collation;
  - every parameter's position, mode, name, type, charset and collation.
- **Triggers (`TRIGGERS`):** identity, event, table, `ACTION_ORDER`, timing, condition, body, `sql_mode`, definer,
  charset and collations. Triggers are selected by their own schema or by the schema of the table they fire on.
- **Events (`EVENTS`):**
  - identity, definer, time zone and body;
  - type, `EXECUTE_AT`, interval, `STARTS` and `ENDS`;
  - status, on-completion, comment and originator;
  - `sql_mode`, charset and collations.

  The global `event_scheduler` is attested too.
- **Not in the manifest:** creation and alteration timestamps, so the manifest stays deterministic.
- **Definer accounts:** every definer must exist in `mysql.user`. A definer account that cannot be read refuses.

## Authority rules

1. **Pin.** The manifest is taken by the authority account (root here) and pinned by the sha256 of its canonical
   bytes. The pin is passed separately. A manifest whose bytes do not match the pin refuses before anything is read,
   even when the server was changed to match a tampered manifest.
2. **Identity.** The oracle must be the manifest's authority account (`CURRENT_USER()`).
3. **Visibility.** The oracle must hold global `SELECT`, `TRIGGER` and `EVENT`, and `SHOW_ROUTINE`, from its own
   `SHOW GRANTS`. Without them `information_schema` hides triggers and events and returns NULL definitions.
4. **Exact match.** Refuse on any of:
   - an unknown or missing object;
   - a changed field;
   - an unreadable (NULL) definition;
   - a missing or unreadable definer account;
   - a changed event scheduler.
5. **No self-attestation.** A digest supplied by anyone else, for example the worker's own claim, is recorded in the
   report and never consulted. Every digest is computed by the tool from its own reads.

## Results

Run from commit `3158af0e` (module and harness unchanged since `3c6ca1e5`) on a disposable stock mysqld 8.0.46.

| Run | Evidence | Exit | Result |
|---|---|---|---|
| Acceptance | `tool-d1/definition_attestation_report.json` sha256 `e4a8be3131ee93d6e79d4244c4d5522623450bed9d09e310760e9ee1d4100d3c` | 0 | 196 checks, 0 failed; 36 cases (2 accept, 34 refuse) |
| Mutants | `tool-dm1/definition_attestation_mutants.json` sha256 `f0ce904757fbe4b3214d7a001acaab22c30bea567f8f50860a8b6edb49490d8d` | 0 | 16 of 16 killed (exit 1 with FAIL lines) |

**Determinism.** The authority manifest pin was the same,
`cc9543dbfa45ce35481e756a0985bc6249f567e109dcb9d020d45d4284a339bc`, on three separately initialized disposable
servers built from the same source: two development runs and `tool-d1`. Within a run, a second snapshot and a full
drop-and-recreate of every object give the same bytes.

**Checks by class:** 187 `REAL_MYSQL` and 9 `HARNESS`.
- **REAL_MYSQL:** the server change, the verdict and each expected reason, acceptance before the change, and acceptance
  after restore with the observed digest equal to the manifest's.
- **HARNESS:** cases that change the tool's inputs rather than the server: a tampered manifest, a claimed worker
  digest, and visibility checking switched off.

**Cases.**
- **Accepted:** the baseline, and all objects recreated identically.
- **Refused:**
  - **unknown objects:** a procedure, a function, a trigger, an event;
  - **missing objects:** a procedure, a trigger, an event;
  - **changed routine fields:**
    - body (a comment only), definer, `SQL SECURITY`, SQL data access, comment, `sql_mode`;
    - `character_set_client`, `collation_connection`, and database collation (recreated after `ALTER DATABASE`);
    - parameter type, parameter mode, `DETERMINISTIC`, return type;
  - **changed trigger fields:** body, timing, order (`FOLLOWS` to `PRECEDES`), definer;
  - **changed event fields:** schedule, status, body;
  - **server and account state:** the event scheduler switched off; a definer account dropped while every definition is
    unchanged;
  - **visibility and authority:**
    - an oracle that is not the authority;
    - the authority without visibility privileges;
    - with the visibility check off (HARNESS): NULL definitions are unreadable, and triggers and events are hidden, so
      they read as missing;
  - **manifest and claims:**
    - a tampered manifest together with a server changed to match it, refused on the pin;
    - a changed body together with a worker's claim of the manifest digest. The claim is recorded and ignored.

**Mutants.** Each removes one rule:
- unknown objects, missing objects;
- the routine definer, security type, `sql_mode`, charset and collations, and parameters;
- trigger order, event status;
- trusting a claimed digest;
- the manifest pin, authority identity, visibility, the unreadable-definition check, the definer-existence check and
  the event scheduler.

## Remaining limitations

- **Not a runtime fence.**
  - Timestamps are not attested, so dropping an object and recreating it identically is accepted, which is correct by
    definition.
  - A change made between two attestations, or after the last one, is not seen.
  - Serializing definition changes through COMMIT remains a runtime-fence requirement.
- **Scope is stored programs, triggers and events in the declared schemas.** Not covered:
  - views;
  - table definitions (columns, constraints, foreign keys and their actions, generated columns);
  - loadable functions, plugins and components;
  - routines in other schemas that a protected routine calls.
- **The authority is in-process.** The pin is handed over by the harness. A separately authenticated authority and
  signature are part of #81 7553047783 item 2 and are not implemented here.
- **Visibility is judged from the oracle's own SHOW GRANTS text.** Visibility granted only through roles or reduced
  by partial revokes is not modelled; the privilege walker refuses partial revokes separately.
- **Definer accounts are checked for existence only.** Their lock state and privileges are the walker's job.
- **The manifest is specific to one server.** `ORIGINATOR` is the server_id, so a server with another id produces a
  different manifest.
- **`information_schema` only.** It is not compared with `SHOW CREATE` output, and the data dictionary is not read
  directly. Column sets are those of MySQL 8.0.46; MySQL 8.4 is not run.
