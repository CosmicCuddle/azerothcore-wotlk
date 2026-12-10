#!/usr/bin/env python3
"""TEST-ONLY: mutants of the #277 native owner header for run_nex_check.py. Each mutant is a scratch copy of the
pinned owner header with one executor check removed; the pinned header is never edited. A mutant is killed only
when the suite exits 1 with FAIL lines.
"""
import argparse
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_nex_check as nex  # noqa: E402

OWNER = "PB59MySqlCustodyConnection.h"
MUTANTS = {
    "no_generation_check": ("_protectedExpectedGeneration != 0 && value == _protectedExpectedGeneration",
                            "value != 0"),
    "no_final_scalar_check": (": value == 1; });", ": true; });"),
    "no_lock_order_check": ("bool const ordered = lock ? _protectedCallPhase == ProtectedCallPhase::Captured :",
                            "bool const ordered = lock ? true :"),
    "no_mutation_order_check": ("kind == ProtectedCallKind::Mutation && _protectedCallPhase == "
                                "ProtectedCallPhase::Locked;", "true;"),
    "no_commit_phase_check": ("bool const ready = _protectedCallPhase == ProtectedCallPhase::MutationComplete &&",
                              "bool const ready ="),
    "no_commit_authority_check": ("_protectedCallIdentity.Verify() &&\n            verifyAuthority() && "
                                  "_protectedCallIdentity.Verify() && Current();",
                                  "_protectedCallIdentity.Verify() &&\n            "
                                  "(static_cast<void>(verifyAuthority), true) && Current();"),
    "no_permit_check": ("if (!std::ranges::any_of(permit, [](auto byte) { return byte != 0; }) ||\n"
                        "            !BeginProtectedCall(kind, verifyAuthority))",
                        "if (!BeginProtectedCall(kind, verifyAuthority))"),
    "no_ordinary_mutation_guard": ("// The protected adapter must use only its future fixed procedure path.\n"
                                   "        if (_protectedCallStarted)",
                                   "// The protected adapter must use only its future fixed procedure path.\n"
                                   "        if (false)"),
    "no_ordinary_commit_guard": ("// Protected work must not use the ordinary commit path.\n"
                                 "        if (_protectedCallStarted)",
                                 "// Protected work must not use the ordinary commit path.\n        if (false)"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--only")
    parser.add_argument("--check-patterns", action="store_true", help="only check that each pattern applies")
    args = parser.parse_args()
    path = dict((pathlib.Path(p).name, p) for p, _ in nex.PINNED)[OWNER]
    original = subprocess.run(["git", "-C", args.repo, "show", f"{nex.PIN}:{path}"], capture_output=True, text=True,
                              check=True).stdout
    if args.check_patterns:
        for name, (old, _) in MUTANTS.items():
            print(name, original.count(old))
        return
    root = pathlib.Path(args.root)
    root.mkdir(parents=True)
    results = {}
    for name, (old, new) in MUTANTS.items():
        if args.only and name not in args.only.split(","):
            continue
        if original.count(old) != 1:
            print(f"{name}: pattern found {original.count(old)} times")
            results[name] = "invalid"
            continue
        copy = root / f"{name}.h"
        copy.write_text(original.replace(old, new))
        r = subprocess.run([sys.executable, str(HERE / "run_nex_check.py"), "--root", str(root / name),
                            "--approval", args.approval, "--repo", args.repo, "--builds", "plain",
                            "--mutant", f"{OWNER}={copy}"] + (["--allow-root-daemon"] if args.allow_root_daemon
                                                              else []), capture_output=True, text=True)
        fails = [line.strip() for line in r.stdout.splitlines() if line.strip().startswith("FAIL")]
        if r.returncode == 1 and fails:
            results[name] = "killed"
        elif r.returncode == 0 and not fails:
            results[name] = "survived"
        else:
            results[name] = f"broken rc={r.returncode} {r.stderr[-300:]}"
        print(f"{name}: {results[name]}")
        for line in fails[:4]:
            print(f"    {line[:200]}")
        subprocess.run(["rm", "-rf", str(root / name / "data")], check=False)
    killed = sum(v == "killed" for v in results.values())
    print(f"killed {killed}/{len(results)}")
    sys.exit(0 if killed == len(results) else 1)


if __name__ == "__main__":
    main()
