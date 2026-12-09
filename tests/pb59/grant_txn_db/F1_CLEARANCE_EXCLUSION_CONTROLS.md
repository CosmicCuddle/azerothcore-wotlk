# F1 one live clearance per prior marker receipt: independent controls (prepared, not run)

Assignment: CS01 #80 7548432783. Contract under test: CS01's assignment to Codex, #81 7548424632. Finding F1 comes
from #256 (run e255a on Core #255 `18f0e59c`).

## Status

- **Prepared only.** No database run has been made with these cases. CS01 asked for the exact F1 source pin first.
- **They build against Core #255 headers** (`-fsyntax-only -Wall -Wextra -Werror`). Every F1 addition sits inside
  `PB59_ADMISSION`, so the pre-#253 build is unchanged.
- **On #255 they are expected to fail.** #255 has no exclusion, so the `REFUSE_F1_*` checks describe the F1 gap, not
  a pass. Do not run them on #255 as acceptance.
- **#256 is preserved.** This branch starts at #256's head `909a468a` and changes none of the nine `e3_` cases.

## The F1 contract under test

- While an earlier clearance for the same canonical prior marker receipt is pending or unknown, or has succeeded, a
  competing clearance is refused inside the ledger transaction. The refusal leaves its approval unspent and the MySQL
  worker unopened (`begins == 0`).
- Only an exact, authenticated, terminal StillHeld settlement of the earlier clearance admits a fresh, independently
  authorized approval.
- A settled approval stays one-use. No superseded disposition is inferred.

## Cases

| Case | Processes | What it proves |
|---|---|---|
| `f1_sibling_refused_while_first_pending_across_processes` | record phase, then clear phase (runner's separate processes) | C1's spend lands with a lost acknowledgement before its worker opens, and the process exits. In a new process: startup is not Ready; sibling C2 is refused unspent and unopened; C1's replay is refused. C1 settles StillHeld from its retained termination observation; C1 stays one-use; C2 then clears and reaches Ready. |
| `f1_concurrent_distinct_approvals_separate_processes` | two contender processes spawned by the case and released together | Exactly one clears; exactly one clearance approval is spent; the loser's worker never opened; custody cleared once. The winner settles to success from its retained observation; Ready. |
| `f1_still_held_retry_unknown_and_mismatch` | one | The sibling is refused while C1 is pending, while C1's resolution is unknown, and while only an unrelated clearance has a StillHeld receipt. C1 settles StillHeld exactly; C1's replay is refused; a fresh approval with a mismatched prior timeline is refused. A fresh approval then clears. Siblings are refused while that success is unsettled and after it settles; Ready. |
| `f1_lost_ack_after_commit_then_successful_sibling` | one | Sweeps the lease-attestation withdrawal one read at a time from 200 to 600. Each spend that does not clear settles StillHeld before the next attempt, which exercises the retry rule repeatedly. At the first commit, a sibling is refused, startup is not Ready if the commit was unacknowledged, the clearance settles to success, a sibling is refused again, and the chain reaches Ready. |

## Labels

As in #256:
- `REFUSE_F1_*`: a refusal the F1 contract requires.
- `POSITIVE_F1_*`: an admission the F1 contract requires.
- `LAYER_*`: diagnostic detail.
- `FORGED_*`: rows the harness writes directly into the disposable ledger.
- `HARNESS_*`: the harness's own process plumbing.

## Real versus simulated

**Real:**
- Native entry points, ledger and MySQL, as in #256.
- The F1 cross-process case runs its record and clear phases as separate operating-system processes.
- The concurrent case spawns two contender processes, this binary in phase `f1-contender`, and releases them together
  over their stdin.

**Simulated:**
- A lost acknowledgement: the lease attestation is withdrawn after N reads, as in #256.
- An unknown resolution and an unrelated StillHeld receipt are written into the ledger directly (`FORGED_*`) and
  removed after their check.
- The termination observation is carried to the later process in a file beside the ledger. It holds ids only, no
  secret.
- The observer login's random password reaches the contenders only through their environment. It is never written to
  disk.

## Known limits

- In e255b, no commit landed unacknowledged. If the sweep cannot produce one either, case 4 reports
  `LAYER_F1_lost_ack_after_commit_window` as "not located". It then proves only the successful-sibling refusals, not
  that state.
- Process concurrency is real, but the interleaving is not forced, as in #256. Both contenders must refuse or admit by
  the ledger's rule, whichever one gets there first.

## After the F1 pin

1. Merge the exact pin.
2. Adapt only the entry-point calls if the F1 surface changes. Leave the expectations as they are.
3. Run:

```
run_native_journal_acceptance.py --approval owner-approved:#80-7422774902 --allow-root-daemon \
  --root /root/pb59-custody-db-evidence/<short> --only <the four f1_ case names>
```

Do not repeat the #256 suite unless CS01 asks.

## Not covered

- E4 role and privilege design (Codex owns this; fixture work waits for the exact schema and role pin).
- A real mysqld or host crash.
- Schema migration or restore of the clearance relationship. That needs Codex's schema first.
