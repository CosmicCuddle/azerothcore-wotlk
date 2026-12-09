# F1 one live clearance per prior marker receipt: independent controls and disposable DB acceptance on Core #259

Assignment: CS01 #80 7548432783. Contract under test: CS01's assignment to Codex, #81 7548424632. Finding F1 comes
from #256 (run e255a on Core #255 `18f0e59c`).

## Result on the exact F1 pin (Core #259 `351297f5`)

- **Run `f259a`: 4 cases, 656 checks, 0 failed.**
  - By label: 52 REFUSE, 348 POSITIVE, 99 LAYER, 5 FORGED, 5 HARNESS, and 147 structural checks.
  - Harness `63d146cb`.
  - `report.json` sha256 `9210a90c16b2ebec7f059ee2ec65ec0b104e365c87e5aaa9dca0531c8a5bb562`.
  - Disposable MySQL 8.0.46 and a fresh format 3 ledger per case (Codex's `initialize_approval_ledger`).
  - Standing approval `owner-approved:#80-7422774902`.
  - This is scoped acceptance, not a release.
- **Binding to #259:** the entry points were unchanged. The one adaptation is that the forged StillHeld sibling row now
  carries the marker link a real clearance spend has in format 3. Both forged states first check that the ledger
  still attests: the marker reads exact success and the forged sibling reads StillHeld.
- **Results:**
  - Cross-process: C1's spend landed unacknowledged, with `begins` 0, and its process exited. In the new process,
    startup was `Unresolved`; sibling C2 and C1's replay were refused unspent and unopened. C1 then settled exact
    StillHeld from its retained observation, and C2 cleared and reached `Ready`.
  - Two processes: contender `0x53` cleared (`begins` 1, spent). Contender `0x52` was refused, unspent with `begins`
    0. Custody was cleared once, and the winner settled to success and reached `Ready`.
  - Siblings were refused while C1 was pending or unknown, while only an unrelated sibling was StillHeld, while a
    successful clearance was unsettled, and after it settled. Approvals stayed one-use after StillHeld. A fresh
    approval was admitted only after the exact StillHeld. A clearance spend links its marker approval and exact
    marker evidence.
- **Observations:**
  - The entry point reports a ledger refusal as `Unconfirmed`, not `Refused`: any spend that is not `Committed`
    returns false after the fence binds. The refusals fail safe, because each one is unspent and unopened, but the
    caller cannot tell a sibling refusal from an uncertain spend.
  - The lost-acknowledgement-after-commit window was **not located**. Every withdrawal from 200 to 268 rolled back
    inside the worker's transaction, and limit 269 is the full, acknowledged clearance. So that state is not
    exercised. Case 4 still proves the successful-sibling refusals and 69 StillHeld retries in sequence.
- **#256 is preserved.** This branch starts at #256's head `909a468a` and does not change the nine `e3_` cases.
  They were not rerun.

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

- The lost-acknowledgement-after-commit window is not reachable by withdrawing the attestation (see the result).
- Process concurrency is real, but the interleaving is not forced, as in #256. Both contenders must refuse or admit by
  the ledger's rule, whichever one gets there first.

## Re-running

```
run_native_journal_acceptance.py --approval owner-approved:#80-7422774902 --allow-root-daemon \
  --root /root/pb59-custody-db-evidence/<short> --only <the four f1_ case names>
```

Leave the expectations unchanged.

## Not covered

- E4 role and privilege design (Codex owns this; fixture work waits for the exact schema and role pin).
- A real mysqld or host crash.
- Schema migration or restore of the clearance relationship. That needs Codex's schema first.
