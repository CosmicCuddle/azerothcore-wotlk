#!/usr/bin/env python3
"""TEST-ONLY: each mutant of the exact #200 PB59RestartGrantMarker.h must make run_restart_marker_acceptance.py fail.

Each mutant runs only the cases aimed at it, plus the supported positive case, on its own new disposable instance
under --root. Same isolation and approval rules as the runner.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
HEADER = HERE.parents[2] / "src/server/game/Entities/Player/PB59RestartGrantMarker.h"
POSITIVE = "applied_selected_both"
MUTANTS = {
    "one_shot_removed": ("std::exchange(_attempted, true) ||", "false ||", ["record_twice_on_one_adapter"]),
    "recovery_child_allowed": ("readRoot(ClearanceStatement::CountChildren) != 0 ||", "false ||",
                               ["existing_recovery_child"]),
    # The marker's primary key backs this check up; expected to survive.
    "existing_marker_unchecked": ("readRoot(RestartGrantMarkerStatement::IsRecorded) != 0)", "false)",
                                  ["reattempt_after_success_fresh_approval", "marker_ack_lost_applied",
                                   "racing_sessions"]),
    "seal_candidates_unchecked": ("!std::ranges::equal(seal->Items(), review->sealedCandidates)", "false",
                                  ["review_candidates_differ"]),
    "selection_digest_unchecked": ("selection.digest != review.selectionDigest ||", "",
                                   ["review_selection_digest_differs"]),
    "selected_bytes_unchecked": ("WholeInventoryDetail::Columns(*instance) != WholeInventoryDetail::Columns(selected) ||",
                                 "", ["selected_row_changed_review_agrees"]),
    "unselected_presence_allowed": ("        for (auto item : candidates)\n"
                                    "            if (!std::ranges::binary_search(selection.rows.links",
                                    "        for (auto item : std::span<std::uint32_t const>{})\n"
                                    "            if (!std::ranges::binary_search(selection.rows.links",
                                    ["selected_first_second_present"]),
    "resolution_unchecked": ("binding.resolution == Resolution::VerifiedRecovered && ", "",
                             ["review_resolution_unchanged"]),
    "root_binding_unchecked": ("binding.root == request.root && ", "", ["review_bound_to_other_root"]),
    "commit_result_ignored": ("!_transport.CommitDurably(*_transaction))", "(_transport.CommitDurably(*_transaction), "
                              "false))", ["marker_ack_lost_applied", "marker_ack_lost_not_applied"]),
    "operator_continuity_unchecked": ("_transport.CurrentRecoveryOperator(*_transaction) == "
                                      "std::string_view(_operator))", "true)",
                                      ["operator_changes_mid_transaction", "review_operator_is_not_lease_principal"]),
}
# Backed up elsewhere, so expected to survive: the marker's primary key refuses the duplicate INSERT, and #197's
# VerifyRows accepts an InInventory grant only under VerifiedRecovered (PB59WholeInventoryClearance.h).
EXPECTED_SURVIVORS = {"existing_marker_unchecked", "resolution_unchecked"}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root = args.root.resolve()
    root.mkdir(mode=0o700)
    text = HEADER.read_text()
    ok = True
    for name, (old, new, cases) in MUTANTS.items():
        if text.count(old) != 1:
            sys.exit(f"mutant {name}: pattern not unique")
        path = root / f"{name}.h"
        path.write_text(text.replace(old, new))
        cmd = [sys.executable, str(HERE / "run_restart_marker_acceptance.py"), "--root", str(root / name),
               "--approval", args.approval, "--override", f"PB59RestartGrantMarker.h={path}",
               "--only", ",".join([POSITIVE] + cases)]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=1200)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        caught = r.returncode != 0 and bool(fails)
        positive_broken = any(f.startswith(f"FAIL {POSITIVE}:") for f in fails)
        expected = name not in EXPECTED_SURVIVORS
        ok = ok and caught == expected and not positive_broken
        label = "caught  " if caught else "SURVIVED"
        print(f"{label} {name}{' (expected: backed up elsewhere)' if not expected else ''}: {len(fails)} failed checks; "
              f"first: {fails[0][:160] if fails else r.stdout.strip().splitlines()[-1][:160] if r.stdout else ''}"
              f"{'; POSITIVE CASE BROKEN' if positive_broken else ''}")
    print("all mutants as expected" if ok else "MUTANT RESULTS UNEXPECTED")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
