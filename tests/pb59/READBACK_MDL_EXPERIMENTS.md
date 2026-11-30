# U7 metadata-lock and snapshot experiments; combined native approval scope

Coordination #80 7275221839, item 3. **Design and offline tooling only. No database was connected and nothing
here was executed.** Classifying a recorded run describes that run; it isn't proof for other versions or loads.

## Files

| File | Role |
|---|---|
| `tests/pb59/mdl/mdl_experiments.sql` | a three-session script design (A reader, B competitor, C observer) on a throwaway `mdl_probe` schema; steps H1–H4 tagged `[Hn.step session]` |
| `tests/pb59/mdl/mdl_classify.py` | an offline classifier: recorded transcript JSON → CONFIRMED / REFUTED / INCONCLUSIVE per hypothesis; anything missing, malformed, duplicated, out of order or in the wrong session gives INCONCLUSIVE |
| `tests/pb59/mdl/test_mdl_classify.py` | synthetic transcripts that fix the classification rules (7 tests; 12 classifier mutants caught) |

Run the tests offline: `cd tests/pb59/mdl && python3 -B -m unittest test_mdl_classify`.

## Hypotheses and expected classifications

| | Hypothesis | Expected if true | Refuted if |
|---|---|---|---|
| H1 | Touching `t` inside the read-only snapshot (`SELECT 1 … LIMIT 0`) holds a shared metadata lock until the transaction ends | B's `ALTER` waits; C sees `Waiting for table metadata lock`; B finishes only after A's `ROLLBACK` | the `ALTER` completes while A is open |
| H2 | DDL committed after the snapshot starts, but before A's first access to `t`, makes that access fail | A's first `SELECT` fails with 1412 (`ER_TABLE_DEF_CHANGED`) | A's `SELECT` succeeds |
| H3 | A waiting `ALTER` doesn't change what A reads (and isn't evidence of protection) | A's second read equals its baseline, with no error | A's read errors or changes |
| H4 | A snapshot doesn't exclude writers | B's `UPDATE` commits without waiting; A still sees the baseline; after `ROLLBACK`, A sees B's write | B is blocked or waits for A, or A sees the write inside the snapshot |

A timeout, any other errno, a missing observer row, or a wrong ordering is INCONCLUSIVE, never CONFIRMED.

**Consequence for Core138's readback order** (`Inspect` → `Begin` → `Capture` → `Inspect`): a reorder to
`Begin` → touch tables → `Inspect` → `Capture` → `Inspect` is proposed **only if** H1 and H2 are CONFIRMED on both
flavors. H4 CONFIRMED means the snapshot is not writer exclusion.

## Prerequisites for a disposable run (not approved)

- An isolated MySQL 8.x and a MariaDB 10.11 or 11.x instance, each with a throwaway schema; no owner data, configs or
  accounts.
- Three interactive sessions. Session C needs `PROCESS` on the disposable instance only.
  `lock_wait_timeout = innodb_lock_wait_timeout = 10`.
- An operator records each step's status, errno, rows and monotonic start and end into the transcript JSON, then
  runs `mdl_classify.py`.
- Record the exact server versions. A result is valid only for the recorded version and configuration.

## External writer exclusion: not in this lane

A consistent snapshot (H4) does not stop other writers. Excluding writers for the owner's rows (the in-process fence,
save-commit ordering, custody and retained owner) belongs to **Codex's native writer/custody lane**. Excluding writers
**outside** the process (other accounts and tools) depends on privileges: the U6 contract covers the readback account
only. Every other account's write grants on the three tables need an operator-attested inventory, which no code here
proves.

## Combined minimal native approval scope (for CS01 to batch)

One disposable, isolated environment. Fictional accounts and data. No owner system. Nothing persists afterwards.

1. **Authentication evidence A1–A6** (`READBACK_PRIVILEGE_EVIDENCE.md`):
   - socket-credential plugin login;
   - no secret on the wire;
   - downgrade refusal;
   - connector fd and `SO_PEERCRED`;
   - the pre-credential vs post-handshake split;
   - verified TLS if TCP.
2. **Endpoint records:** collect lstat and peer records once, on the disposable host, and feed them to
   `EvaluateSocketPath` and `EvaluatePeer` (PR140/#141). Compare the verdicts with the known layout.
3. **Privilege facts:** collect `information_schema` privilege rows for a disposable readback account created with
   exactly the three-table `SELECT`. Feed them to `EvaluatePrivileges` (#143) and expect Unknown until role and proxy
   facts are operator-attested.
4. **U7 H1–H4:** run `mdl_experiments.sql` by hand and classify the transcript with `mdl_classify.py`, on both
   flavors.

**Excluded:** owner databases or configs, a native worldserver start or build, release or hold authority, production
accounts, CI and merges.
