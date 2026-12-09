# E4 protected-operation fixture: independent disposable MySQL acceptance on Core #260

The fixture is Codex's (Core #260 `c7dd4d5e`; threat model and schema/role specification in #81 7548897896). CS01
approved it for isolated design and prototype review only, not production DDL (#80 7548432783). This runner renders
the fixture unchanged and adds only what its README leaves to the runner:
- one test login per fixed role, with that role as its default role;
- the fence row and the proof row.

## Result

- **Run `e260c`: 254 checks, 4 failed.**
  - By label: 125 REFUSE, 19 POSITIVE, 53 LAYER, 56 HARNESS, plus `no_sessions_left`.
  - MySQL 8.0.46.
  - Fixture render sha256 `dfc62088cac78f9aafb319c7d550ee46b4bd948968865392692b8c05cb7cfbb5`.
  - `report.json` sha256 `c002194446eec734497473eff2ebe5736f1066a3feef76938ec6978e83108365`.
  - Standing approval `owner-approved:#80-7422774902`.
  - Scoped fixture review, not Core integration and not a release.
- **Not run on MySQL 8.4.** 8.4 is planning-only for this lane.
- `python -B test_render_fixture.py` (Codex's static checks): 4 passed.

## What held

- **Grants:**
  - Each worker role holds exactly `USAGE` and `EXECUTE` on its own routine.
  - Both definers are locked, with no roles.
  - Both routines are `SQL SECURITY DEFINER` with their own definer.
  - There are no mandatory roles, and role edges are only the four test logins.
- **Direct attempts outside the grants are denied.** Every one of these failed with an access error and changed
  nothing:
  - Workers on SELECT, INSERT, UPDATE or DELETE of each of the four tables, on Performance Schema, `SET ROLE` to the
    issuer, and the other worker's routine.
  - The issuer on updating or setting `consumed`, reading permits, inserting effects or proof, updating the fence,
    and either routine.
  - The fence authority on permits, effects and proof, on fence keys and deletes, and on routines.
- **Positive path (each routine):**
  1. An explicit read-write transaction (Performance Schema `READ WRITE|NO`).
  2. A permit committed by the issuer on its own session.
  3. The call is admitted, and its writes are invisible to others until COMMIT.
  4. After the worker's COMMIT: exactly one effect, with the permit's scope, approval and materialization, and one
     consumed permit.
  5. A replay in the next transaction is refused.
- **Refusals with no effect and no consume:**
  - the permit: missing, 31 bytes long, expired, consumed, or the wrong purpose (in either direction);
  - the fence: advanced after issue, or a wrong token, realm, epoch, timeline or server UUID;
  - the proof: a root generation or ordinal without proof, or a materialization mismatch;
  - the physical transaction: another connection's open transaction, a thread mismatch, an earlier transaction of
    the same connection (the event changes per transaction), autocommit, or a read-only transaction (refused by MySQL
    error 1792);
  - the issuer itself: it cannot mint a second permit for the same approval or the same physical transaction, or a
    clearance permit without its prior.
  - Each refusal also rolled back the caller's transaction.
- **Rollback and reconnect:**
  - A successful call that is rolled back leaves no effect and no consumed permit.
  - The old permit is then refused in the next transaction on the same connection and after a reconnect, and it is
    never consumed.
- **Instrumentation removed before a transaction starts:** the issuer cannot observe the new transaction, so no
  permit can be bound. With the consumer or the instrument disabled after binding, a rollback followed by a new
  transaction presenting the old permit is refused: Performance Schema still marks the old event `ROLLED BACK`.

## Findings

- **E4-a: "fails closed" holds only before binding** (the 4 failed checks). With the `events_transactions_current`
  consumer, or the `transaction` instrument, disabled after the permit was bound, a call inside that same bound
  transaction was admitted and committed: one effect, one consumed permit.
  - This is not a replay. The transaction is the genuine bound one, and the cross-transaction replay above was
    refused.
  - But it does not meet the README's "remove transaction observation … confirm admission fails closed".
  - A fix, or a narrower README claim, is a decision for Codex and CS01.
- **E4-b: the routine changes the caller's session.** `SET SESSION time_zone = '+00:00'` persists after the call. A
  caller that set `+10:00` reads `+00:00` afterwards. Expiry is still evaluated in UTC, so this is a side effect, not
  an authorization error.

## Real versus simulated

- **Real:**
  - MySQL 8.0 roles, column grants, definer security and account locks;
  - Performance Schema transaction events;
  - InnoDB locking reads, and commit and rollback;
  - separate client sessions per identity.
- **Harness:**
  - the test logins and their random passwords (passed to the client through its environment only, never written
    out);
  - the fence and proof rows;
  - the permit field values;
  - root clean-up of effects between cases.
- **Out of the fixture's scope:**
  - inert effects only, with no custody, inventory or Core path;
  - the proof row stands in for an independent verifier;
  - no SQLite ledger, issuer key or topology authority.

## Re-running

```
python3 tests/pb59/e4_db/run_e4_fixture_acceptance.py --root /root/pb59-custody-db-evidence/<short> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
```

## Not covered

- MySQL 8.4.
- Concurrent callers on one permit (only the bound transaction can present it).
- A worker credential used from a second connection while the bound one is open, beyond the other-connection refusal.
- Fence-authority and issuer compromise.
- Production roles outside the fixture, which the specification leaves to a separate audited verification.

## Retest on Core #262 (E4-a and E4-b follow-up)

Codex's follow-up #262 is `e1640d82`, with parent #260 `c7dd4d5e` (#80 7550631454). It does two things:
- each routine now also requires current observation before writing: the `transaction` instrument, the three consumers
  `global_instrumentation`, `thread_instrumentation` and `events_transactions_current`, and the worker thread's
  `INSTRUMENTED`;
- the UTC clock sample restores the caller's time zone.

The runner detects #262 and adds:
- three observation switches: the two parent consumers, and the worker thread uninstrumented;
- caller time-zone checks after success (`+10:00`), after every refusal (`-03:00`), and after each observation
  refusal (`+05:30`).

**Run `e262a`: 309 checks, 0 failed.**
- By label: 140 REFUSE, 45 POSITIVE, 61 LAYER, 62 HARNESS, plus `no_sessions_left`.
- MySQL 8.0.46. Fixture render sha256 `ec30573b85b906faa20e375b3a18b4cd53fbf21ef62a7899cc597812711f9987`.
- `report.json` sha256 `72d1b02ed42b00fd3c6a6aba34ae7e3f2f2f71b025e201e9bb9006e0e567476f`.

**Results:**
- **E4-a is closed.** For each of the five switches turned off after binding, the routine refused before writing: no
  effect and no consume. The bound event row was still `ACTIVE` each time, so the refusal comes from #262's new checks
  and not from a missing row.
  - With each switch off, the replay in a new transaction is still refused, and the issuer cannot observe a new
    transaction.
  - With observation restored, the call is admitted again.
- **E4-b is closed.** The caller's zone is unchanged after success and after all 26 refusal paths checked, including
  the expiry refusal that follows the clock read.
- **Unchanged from #260:** the grants, positive path, refusals, rollback and reconnect all still hold. The definers
  gained only column reads on `setup_consumers`, `setup_instruments` and `threads` (recorded as `LAYER`).
- **Still not run on MySQL 8.4.** Observation changes made between the routine's check and its writes remain the
  external fence's job, as #262's README states.
