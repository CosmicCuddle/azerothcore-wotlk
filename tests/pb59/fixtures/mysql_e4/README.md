# PB59 E4 protected operation fixture

This disposable MySQL fixture exercises an execute-only database boundary.
Both operations record inert effects and leave Core custody, inventory and
startup paths outside the fixture. Its proof table stands in for evidence
already verified by an independent owner while holding the native locks.
The production candidate still needs the complete existing C++ verifier on
the same owned MySQL transaction and separate review of the schema and roles.

`render_fixture.py` emits the schema and two fixed definer procedures for
a new disposable instance. The renderer creates no connection. The
fixtures must use their own schemas, throwaway login identities and a
server with Performance Schema transaction instrumentation enabled. Use
the normal real-time `SYSDATE` behavior and omit `--sysdate-is-now`.
The fixture ACL creates role
definitions and locked definers. The disposable runner supplies its own
test login assignments and the schema setup role.

The caller supplies just the exact 32-byte permit ID. The independent issuer inserts
the immutable scope, prior approval for clearance, exact spend and
materialization, active fence and bound physical transaction. The
procedure checks the active read-write event under the current connection,
then locks the fence and fixture proof. It consumes the permit and writes
the inert effect in one transaction. The owner commits that transaction.
An error rolls it back. A different transaction does not inherit a
permit. The external authority must invalidate the fence before admitting
operations after restart, restore, primary replacement or role changes.
The UTC clock sample restores the caller's time zone before any effect.

Run `python -B test_render_fixture.py` for static fixture checks. Run the
following acceptance cases separately on disposable MySQL 8.0 and 8.4.

- Review effective grants for each worker, issuer, fence authority and
  locked definer. Confirm separate execution grants for the two workers
  and absence of direct custody or permit writes from worker identities.
- For each routine, begin an explicit read-write transaction, verify
  positive Performance Schema identity and have the independent issuer
  commit the exact permit on its own session. Confirm one committed
  effect and one consumed permit with the matching scope and approval.
- Refuse a missing, expired, consumed or wrong-purpose permit, a
  mismatched fence, root or proof, and a different physical transaction.
  Verify that these outcomes create no effect and consume no permit.
- Roll back a successful call in the worker transaction and verify both
  writes roll back. Reopening on that connection must present a different
  transaction event and refuse the old permit.
- Disable the current transactions consumer, transaction instrument, or
  the worker's instrumentation after binding. Confirm the routine refuses
  before writing even if the bound event row still appears active. Check
  the caller's time zone after both success and refusal. Changes to the
  server's observation settings must respect the external fence.
- Keep the independent test report separate from Core integration and
  release acceptance.
