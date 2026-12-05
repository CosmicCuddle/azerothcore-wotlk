# PB59 native journal (#202) and MySQL restart marker (#203) on a disposable MySQL (test-only, owner-approved)

CS01 asked for disposable real-MySQL tests of Codex's native journal and restart transport (#80 7438973679, #68
7438858829). The list:
- interrupted journal and item writes;
- malformed or reordered payloads;
- denied journal mutation;
- fresh principal, role and lease checks;
- lost grant and marker acknowledgements;
- row and metadata lock bounds.

This branch is a child of [Core #203](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/203) `d1fd3c44`, with
the [#201](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/201) harness merged in. Nothing under `src/`
differs from #203.

#201's forged-journal characterization stays separate: it used a synthetic journal written by the harness. In this
suite the journal is always the one the exact native grant transaction wrote. The only exceptions are the cases
that say otherwise: post-commit tampering by a database administrator, and forgery attempts by the world and writer
principals.

## How it runs

`native_journal_case.cpp` runs each case as two processes, so the second one starts as a restart would:

- **setup** runs as `pb59_writer`:
  1. writes the root and seal with the exact custody `Writer`;
  2. materializes two grants with the exact `ProtectedGrantWriter` and `MySqlGrantTransaction`. That transaction now
     writes the selected-set journal itself, in the same transaction as the two item inserts, and rereads the item
     rows before commit;
  3. applies the case's faults.
- **record** runs as `pb59_restart_operator`. It hands one dedicated, configured connection to the exact
  `RecordMySqlRestartGrantMarker`, then reads everything back.

The custody and Characters schemas are separate, as #203 requires. `run_native_journal_acceptance.py` recreates the
databases, principals and role for every case. Privileges:

| Principal | Privileges |
|---|---|
| `pb59_writer` | The R1 custody grants; **INSERT only** on the two journal tables; INSERT and SELECT on `item_instance` and `character_inventory` (the reread) |
| `pb59_restart_operator` | Nothing directly. Its **default role** `pb59_restart_role` has: SELECT on the custody tables, the journal and the marker table; `LOCK TABLES` on custody; INSERT on the marker table only; SELECT on the collector's Characters tables |
| `acore_world` | The Characters schema only |

The operator's lease is configured for the case with:
- `lock_wait_timeout` and `innodb_lock_wait_timeout` of 2 s (a fixture value);
- strict mode;
- reconnect off;
- the role active.

The settings name `pb59_restart_operator@localhost`, `` `pb59_restart_role`@`%` `` and a 2 s bound.

HARNESS only:
- the DDL (`native_journal_tables.test.sql`). Its columns follow #203's documented format; the types are this
  harness's choice;
- the review source. It checks the lease's thread against `PROCESSLIST` and reports the operator identity. It also
  consumes a one-use approval on its own root connection. Its fixture review carries a selection digest computed
  here, from the expected rows, with the exact format-1 codec;
- the connection set-up for each case.

The report sets `release_acceptance: false`. Passwords are random, passed only through the environment, and never
written out. Approval: `owner-approved:#80-7422774902`.

## Results: 45 cases, 2252 checks, 0 failed

Run `nj2` at `95dfae25`, report sha256 `730aec5cfae2ac0da36a11da54fbf4a0fea04fe22b839f322208667c4b1f60ab`. The mutant pass `njm2` ran at the same head.

Every case also checks the following:

- Privileges. Each disallowed write fails with 1142:
  - the operator role can't write the journal (INSERT, UPDATE or DELETE on header or members), alter or delete
    markers, clear the root, release keys, write inventory, or consume approvals;
  - the writer can't UPDATE or DELETE the journal, or insert a marker;
  - the world principal can't read or write any custody table.
- The marker binds the epoch, the seal allocator, the stored selection digest and the operator.
- The root, owner and original keys stay held (`1|3|1`), and inventory is unchanged.
- Boot stays Unresolved.
- The exact #197 clearance still refuses after a marker.
- The lease is closed on every outcome, and no session is left behind.

### Native journal, end to end

| Case | Grant | Journal (sets\|members) | Record |
|---|---|---|---|
| native_commit_records | Committed | 1\|2 | **RecordedDurably**. The stored payloads are the codec encoding of the staged rows, and the stored digest equals an independent format-1 computation |
| native_subset_plan_records | Committed (plan: 777 only) | 1\|1 | RecordedDurably |
| grant_ack_lost_applied_records | Unconfirmed (commit applied) | 1\|2 | RecordedDurably |
| grant_ack_lost_not_applied | Unconfirmed (not applied) | 0\|0 | Unconfirmed; the verified-absent route still clears |

### Interrupted or failed writes: no item-only and no journal-only commit

| Case | Fault | Result |
|---|---|---|
| killed_after_items_before_journal | `KILL` after both item inserts | Unconfirmed; 0 items, `0\|0` |
| journal_header_insert_collides | A header already exists for the root | Unconfirmed; 0 items. Record refuses the stale header (count 1, no members) |
| journal_member_insert_fails | The second member INSERT fails (test trigger) | Unconfirmed; 0 items, `0\|0` |
| item_row_altered_before_reread | A trigger changes 778's durability on INSERT | Unconfirmed; 0 items, `0\|0`. **The reread catches it** |
| writer_without_journal_insert | Header INSERT privilege revoked | Unconfirmed; 0 items, `0\|0` |
| grant_lease_handed_over_in_transaction | The lease arrives inside a transaction holding an unrelated pending insert | Refused; the pending row isn't committed |
| journal_payload_altered_on_insert | A trigger alters a member payload on INSERT | **Committed** with a stored payload that differs from the staged one. Record then refuses (digest mismatch). See finding 3 |

### Malformed, reordered or replayed journals after commit

Each of these is tampering by a database administrator after a correct commit. All are refused (Unconfirmed, no
marker):
- **payload_byte_flipped**: one payload byte flipped;
- **members_reordered**: member positions swapped;
- **payload_truncated**: a payload shortened by one byte;
- **member_deleted**: one member deleted, so the count no longer matches;
- **header_epoch_changed**: the header's restore epoch changed;
- **header_allocator_changed**: the header's allocator changed;
- **digest_replayed_from_other_root** and **digest_replayed_from_other_epoch**: the stored digest replaced by one for
  another root or epoch. In these two the review agrees with the replayed digest, so only the transport's own
  recomputation is left to catch it, and it does.

### Forged journals after a not-applied grant

In both cases an unrelated writer (`acore_world`) first recreated 778 with the exact grant values.

| Case | Result |
|---|---|
| world_cannot_forge_journal | The world principal's journal INSERT fails with 1142. No journal, so Record is Unconfirmed |
| writer_principal_forges_journal | **The writer principal inserts a header and member with a valid digest outside any grant transaction, and Record is RecordedDurably.** See finding 4 |

### The dedicated lease

Every session fault below is refused before the review consumes approval A, and with no server error:
- lock-wait mismatch (3 s against 2 s);
- role not active (`SET ROLE NONE`);
- non-strict `sql_mode`;
- reconnect on;
- wrong principal (`acore_world`);
- wrong default schema;
- lease id different from the connection id;
- pool reset before handoff (`COM_RESET_CONNECTION` restores `31536000`);
- handed over inside a transaction;
- autocommit off;
- custody and Characters schemas configured the same.

For the session faults, the source deliberately attests the lease, so the transport's own checks are what refuse.

Two more cases lose the lease mid-record:
- **lease_revoked_mid_record**: the source stops attesting partway. Unconfirmed, no marker.
- **lease_killed_mid_record**: `KILL CONNECTION` partway, while the source still attests. Unconfirmed, no marker.

### Row and metadata lock waits

| Case | Holder | Result |
|---|---|---|
| metadata_lock_on_journal_bounded | `LOCK TABLES pb59_custody_grant_write_set WRITE` | Unconfirmed after 2.02 s |
| row_lock_on_journal_nowait | Journal header row `FOR UPDATE` | Unconfirmed at once: the journal read is `FOR SHARE NOWAIT` |
| row_lock_on_store_bounded | Store row `FOR UPDATE`; session `innodb_lock_wait_timeout = 2` | Unconfirmed after 2.00 s, approval unused |
| row_lock_on_store_not_attested | The same, with session `innodb_lock_wait_timeout = 4` | **Unconfirmed after 4.00 s, past the 2 s bound; the attestation passed.** See finding 1 |
| grant_metadata_lock_on_journal_bounded | `LOCK TABLES` on the journal table during the grant (harness-set 2 s session) | Refused after 2.00 s, nothing written. The lock also covers the journal's foreign-key parent, so the wait ends at the seal read |
| grant_row_lock_on_journal_insert_bounded | An uncommitted header for the same root (holder with `foreign_key_checks = 0`) | Unconfirmed after 2.00 s. The wait is on the journal INSERT, after both items; 0 items, `0\|0` |

### Lost marker acknowledgements and authority

| Case | First | Fresh session, approval B | Markers |
|---|---|---|---|
| marker_ack_lost_applied | Unconfirmed | Unconfirmed (already recorded) | 1 |
| marker_ack_lost_not_applied | Unconfirmed | RecordedDurably | 1 |
| reattempt_after_success | RecordedDurably | Unconfirmed | 1 |
| role_without_marker_insert | Unconfirmed | — | 0 |
| approval_already_consumed | Unconfirmed | — | 0 |

## Mutants: 9 of 14 caught, 5 backed up elsewhere

`native_journal_mutants.py` changes one guard in one exact header. It then runs only the cases aimed at that guard,
plus `native_commit_records`, which must still pass.

**Caught (9):**
- the transport's digest recomputation removed;
- `lock_wait_timeout` unattested;
- strict mode unattested;
- reconnect unchecked;
- autocommit unchecked;
- an open transaction accepted (caught by the grant case only; see below);
- the writer's reread skipped;
- the codec digest omitting the root;
- the codec digest omitting the epoch.

**Survived as expected (5):**
- **role and principal unattested.** Without the role, or as the world principal, the lease has no custody
  privileges at all.
- **member position unchecked.** The member query orders by position, and the decoder requires strictly increasing
  GUIDs.
- **connection id unchecked in `Begin`.** `Healthy()` compares the lease's id with the client's thread id on every
  call.
- **commit without a staged journal.** A failed journal INSERT has already invalidated the lease.

On the marker path, an open transaction is also refused by `SET TRANSACTION ISOLATION LEVEL` (1568). That's why the
in-transaction guard needed the grant case.

## Findings

1. **`innodb_lock_wait_timeout` isn't attested.**
   - `VerifySettings` checks `@@SESSION.lock_wait_timeout` only. That bounds metadata waits; row waits (the store
     `FOR UPDATE`, the seal and root locks) use `innodb_lock_wait_timeout`, which defaults to 50 s.
   - A 4 s session value waited 4.00 s and passed attestation.
   - CS01's D1-A covers both row and metadata waits. Attest `@@SESSION.innodb_lock_wait_timeout` alongside it.
2. **The grant transaction attests no session settings.** `MySqlGrantTransaction::Begin` checks:
   - the connection id;
   - reconnect;
   - autocommit;
   - that no transaction is open.

   It doesn't check the principal, role, schema, `sql_mode` or either timeout; its comment leaves those to the
   provider. The bounded grant cases pass here only because the harness set the session. The production provider
   needs the same attestation as the marker lease, including both timeouts.
3. **The writer rereads the item rows, not the stored journal.**
   - A `BEFORE INSERT` trigger that changed one member payload let the grant commit. The stored payload then
     differed from what was staged, while the stored digest matched the staged rows.
   - Restart refuses, so this fails closed. But the grant has committed evidence that can never support a marker.
   - Two ways to close it: a byte-exact reread of the header and members before commit, or CS01's preflight (no
     unreviewed triggers).
4. **The database can't bind the writer's journal INSERT to the grant transaction.**
   - The writer principal can insert a correctly digested journal on its own.
   - After a not-applied grant and an unrelated recreation of 778, such a journal is accepted by Record.
   - The world and operator principals are denied (1142). So the remaining exposure is a compromised writer
     principal, or a database administrator.
   - This is the threat-model limitation CS01 asked to have stated (#68 7438858829). Closing it needs authenticated
     provenance that the writer's database principal can't produce alone, such as a key held outside the database.
5. **The format-1 digest doesn't cover the plan serial.**
   - It binds the scope, restore epoch, root, allocator, count, ordered GUIDs and payloads.
   - CS01 listed the plan serial too (#68 7438858829).
   - A replay across plans for the same root can't be set up without a second plan, so this is a design observation,
     not a tested case.
6. **`LOCK TABLES` on a journal table, or an uncommitted header INSERT, also locks the seal row through the foreign
   key.**
   - Grants for that root then wait at the seal read. The wait is bounded only if the writer's session is bounded.
   - The journal read itself never waits on a row lock (`NOWAIT`).

## Not covered

- #195's `run_grant_txn_db_acceptance.py` and #201's `run_restart_marker_acceptance.py` aren't meant to be rerun on
  this branch. Their DDL predates the native journal columns.
- A production review source, provisioner or approval provider. Their wiring belongs to Codex.

## Running

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root <new dir> --approval owner-approved:<ref> --allow-root-daemon
```

```bash
python3 tests/pb59/grant_txn_db/native_journal_mutants.py --root <new dir> --approval owner-approved:<ref> --allow-root-daemon
```

Keep `--root` short: the proxy socket path must fit in 107 bytes.
