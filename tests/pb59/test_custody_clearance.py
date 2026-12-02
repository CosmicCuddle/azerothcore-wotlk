"""Exercise the dormant operator clearance transaction with a scripted session."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
args = parser.parse_args()

fixture = Path(__file__).with_name("custody_clearance_checks.cpp")
headers = fixture.resolve().parents[2] / "src/server/database/Database/Implementation"
name = "PB59CustodyClearance.h"
source = (headers / name).read_text(encoding="utf-8")
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-custody-clearance-") as temp:
    work = Path(temp)
    header = work / name
    binary = work / "clearance.exe"
    command = args.compiler + flags + ["-I", str(work), "-I", str(headers), str(fixture), "-o", str(binary)]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    if args.mutants:
        variants = [
            ("_session.VerifyWholeInventory(request) && ", ""),
            ("ReadAttempt(ClearanceStatement::CountChildren, root) != std::uint64_t(request.recovery.has_value())",
             "!ReadAttempt(ClearanceStatement::CountChildren, root)"),
            ("        if (request.recovery && !LockRecovery(*request.recovery))\n            return false;\n", ""),
            ("ReadAttempt(ClearanceStatement::CountActiveItems, root) == original.items.size()",
             "ReadAttempt(ClearanceStatement::CountActiveItems, root).has_value()"),
            ("ReadAttempt(memberQuery, attempt, position) != items[position]",
             "!ReadAttempt(memberQuery, attempt, position)"),
            ("_session.Execute(sql, parameters) == expected",
             "(void(expected), _session.Execute(sql, parameters)).has_value()"),
            ("RecordAndRelease(request) && _session.CommitDurably()",
             "RecordAndRelease(request) && (void(_session.CommitDurably()), true)"),
            ("request.original.items = std::span(originals).first(request.original.items.size());", ""),
            ('"AND generation = ? AND ordinal = ?";', '"AND generation = ? OR ordinal = ?";'),
        ]
        for before, after in variants:
            if source.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(source.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("custody clearance line "):
                raise RuntimeError(f"Expected a clearance assertion after changing {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} clearance variants rejected by assertions")
