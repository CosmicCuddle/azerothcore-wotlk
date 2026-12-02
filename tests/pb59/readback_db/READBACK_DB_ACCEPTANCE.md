# PB59 snapshot readback on a real MySQL server (test-only)

`run_readback_db_acceptance.py` builds Core's exact readback path, from `PB59SnapshotReadback.h` down, with the
real libmysqlclient. It runs that path against a disposable, socket-only MySQL `8.0.46-0ubuntu0.24.04.5`, with the
exact base `character_inventory`, `item_instance` and `character_gifts` schemas and synthetic rows.

**What is exact.** The executor path is Core's own:
- `PrepareLocalReadbackConnection`;
- `ExecuteSnapshotReadback`: REPEATABLE READ, then a consistent read-only snapshot;
- the query plan;
- the buffered fetch;
- the decoder.

As in `tests/pb59/test_real_gate_snapshot.py`, only `CharacterDatabase.h` and `PreparedStatement.h` are replaced,
by their exact extracted sections. The rows, the connection credentials and the case driver are harness-only.

| Case | Real-server result |
|---|---|
| 19, 20 and 64 items | Every link, instance and gift row is read and decoded. |
| 65 items | Refused before any query. |
| All nullable columns NULL | Decoded as absent values. |
| `text` of 513 bytes | Refused by the extra-byte sentinel. |
| `text` of 512 bytes, ASCII or 256 two-byte characters | Accepted, with 512 bytes. |
| A 4-byte character | Preserved as 4 bytes. |
| A link without an instance row | Returned as 1 link and 0 instances, so the missing row reaches the comparator. |
| An instance owned by another character | Decoded with its real owner, for the comparator to reject. |
| Another connection's thread id | Refused. |
| Duplicate item link | Refused by the primary key. On this schema, the 65-row overflow sentinel can't be reached through duplicate keys; it stays as defence in depth. |

**Red/green check.** The same runner on parent Core #176 (`533c3059`, 19-item limit) fails exactly the 20- and
64-item cases. On Core #177 (`8f52fd98`), all 25 checks pass.

**Not shown:**
- snapshot isolation against a concurrent writer;
- the comparator and the native caller;
- custody clearance.

Every report sets `release_acceptance: false`.
