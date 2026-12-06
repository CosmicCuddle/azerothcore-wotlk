# PB59 #210 stored-journal readback on a disposable MySQL (test-only, owner-approved)

CS01 asked for Codex's persisted-journal readback child of #208 to be tested on the existing disposable scope
(#80 7440169282, #68 7440166192 items 1 and 5). Decision 1 approves a scoped journal SELECT for the draft and the
disposable role only. The readback must fail closed, and it is not provenance.

**Pin.** This branch is a child of [Core #210](https://github.com/CosmicCuddle/azerothcore-wotlk/pull/210)
`deee7779b4ab8862b74b434cc170f4d2e1f6cbc4`, whose parent is #208 `3a7f2290`. The #211 harness (`14880c94`) is merged
in. Nothing under `src/` differs from #210.

**Fixture-only evidence.** As on #209 and #211, every journal, marker and approval here is fixture-only. No
production database, grant, SQL or activation was touched.

## What #210 adds, and what the harness grants

Before commit, on the same transaction as the journal and inventory inserts, the writer:
1. checks the stored header: the root key, `restore_epoch`, `allocator_incarnation`, `selection_digest`,
   `format_version`, `selected_count` and `plan_serial`;
2. counts the stored members, with a limit of count + 1;
3. checks every stored member's `position`, `item_guid` and binary `payload`.

Any mismatch, denied read or SQL error closes the lease, and the items and journal roll back together.

The harness grants `pb59_writer_role` SELECT on exactly the columns that #210's documentation lists, and nothing more:
- on `pb59_custody_grant_write_set`: the four root key columns, `restore_epoch`, `allocator_incarnation`,
  `selection_digest`, `format_version`, `selected_count` and `plan_serial`;
- on `pb59_custody_grant_write_member`: the four root key columns, `position`, `item_guid` and `payload`.

INSERT stays the role's only journal mutation. The existing privilege checks still deny the writer UPDATE and DELETE
on both journal tables, and INSERT on the marker.

## Results

Run `c210a` at `a7a42baf`: **144 cases, 9 new, 10,396 checks, 0 failed**, report sha256 `aff67e5c…`,
`release_acceptance: false`. Nothing under `src/` changed after `ff1a9448`; the later commits are documentation. The
136 #211 cases all still pass with the readback in place. That includes:
- every #208 session-drift and child case;
- `native_commit_records` and `clear_after_marker`;
- the forged-journal characterizations.

### The stored journal differs from the staged one (each refuses, nothing commits)

Each fault is a root-owned trigger that the harness creates before the grant and drops after it. Each case expects
**Unconfirmed**, 0 durable items, journal `0|0`, and the verified-absent route confirms that nothing committed.

| Case | What the server stores | Readback step that refuses |
|---|---|---|
| `journal_payload_altered_on_insert` | member 0's first payload byte flipped. **#207 finding 3: this committed before #210** | member check |
| `journal_member_moved_on_insert` | member 1 stored at position 7 | member check |
| `journal_member_guid_altered_on_insert` | member 1's `item_guid` + 1000 | member check |
| `journal_extra_member_on_insert` | an extra member at position 9, inserted by an AFTER INSERT trigger on the header | member count |
| `journal_header_plan_altered_on_insert` | `plan_serial` + 1 | header check |
| `journal_header_epoch_altered_on_insert` | `restore_epoch` replaced | header check |
| `journal_header_count_altered_on_insert` | `selected_count` + 1 | header check |

### The readback fails closed

| Case | Change | Result |
|---|---|---|
| `journal_readback_payload_denied` | `REVOKE SELECT (payload)` on the member table | **Unconfirmed**; 0 items, journal `0\|0`, verified absent |
| `journal_readback_plan_denied` | `REVOKE SELECT (plan_serial)` on the header table | **Unconfirmed**; the same |

## Mutants

The three new mutants each remove one readback step. Each one alone lets the grant **commit**, with 2 durable items
and the altered or unreadable journal:

| Mutant | Cases that then commit |
|---|---|
| `readback_header_unverified` | header plan, epoch and count altered; plan read denied |
| `readback_count_unchecked` | extra member (journal `1\|3`) |
| `readback_members_unverified` | payload, position and GUID altered; payload read denied |

So each step is the only guard for its cases, and no step is redundant.

The full set is 41 mutants (the 38 from #211 plus these 3): **31 caught, and the 10 survivors are all expected**,
the same 10 as on #211. No positive case broke.
- Run `c210m` covered all 41. In it, the two readback mutants above did not build: removing the check left a
  variable unused under `-Werror`.
- After fixing that (the variable is now cast to void), run `c210m2` ran both, and both were caught.

## What #210 does not change

1. **The readback is not provenance** (CS01 decision 1). It proves that the server stored what this writer staged. It
   says nothing about whether the writer's intent was authorised. These cases still pass unchanged as
   characterizations:
   - `writer_principal_forges_journal`: the writer principal inserts a valid journal outside a grant;
   - `writer_forged_journal_clears`: that journal then records a marker and clears.

   Independent, authenticated intent and commit provenance is Codex's next design item.
2. **The writer's new SELECT is column-scoped, not row-scoped.** It can read every root's journal header and member
   payloads, not only its own. This is within decision 1's approval for the draft and the disposable role. A
   production grant should be reviewed with the provenance design.
3. **The clearance grants are still not row-scoped** (#209 finding 2). This is a production blocker, design review
   only.
4. **Crash/restart, MySQL 8.4 and restore/failover** are planned in `SESSION_BOUNDS_DB.md` and have not been run.

## Run it

Owner approval is required, and only on a disposable host with no other mysqld:

```bash
python3 tests/pb59/grant_txn_db/run_native_journal_acceptance.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
python3 tests/pb59/grant_txn_db/native_journal_mutants.py --root /root/pb59-custody-db-evidence/<new> \
  --approval owner-approved:#80-7422774902 --allow-root-daemon
```
