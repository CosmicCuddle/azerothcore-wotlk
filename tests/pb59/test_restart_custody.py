"""Run the dormant custody contract checks without storage, SQL or a server."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--ubsan-trap", action="store_true")
parser.add_argument("--mutants", action="store_true")
args = parser.parse_args()

root = Path(__file__).resolve().parents[2]
player = root / "src/server/game/Entities/Player"
database = root / "src/server/database/Database"
fixture = Path(__file__).with_name("restart_custody_checks.cpp")
name = "PB59RestartCustody.h"
original = (player / name).read_text(encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="pb59-restart-custody-") as temp:
    work = Path(temp)
    header = work / name
    binary = work / "restart-custody.exe"
    flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread"]
    if args.ndebug:
        flags += ["-DNDEBUG", "-O2"]
    if args.ubsan_trap:
        flags += ["-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"]
    includes = [arg for path in (work, player, database) for arg in ("-I", str(path))]
    command = args.compiler + flags + includes + [str(fixture), "-o", str(binary)]
    header.write_text(original, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)
    if args.mutants:
        mutations = [
            ("if (_consumed.exchange(true))", "if (false)"),
            (" || *observed != _expected", ""),
            ("? Assessment::HoldExisting : Assessment::NewMarkerForReview",
             "? Assessment::NewMarkerForReview : Assessment::NewMarkerForReview"),
            ("if (status != RestartScanStatus::Complete)", "if ((void(status), false))"),
            (" || observedScope != expectedScope", " || (void(observedScope), false)"),
            ("other.attempt == marker.attempt || ", ""),
            ("markers.empty() ? Assessment::EmptyForReview : Assessment::HoldUnresolved", "Assessment::EmptyForReview"),
        ]
        for before, after in mutations:
            if original.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(original.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("restart custody line "):
                raise RuntimeError(f"Expected a fixture assertion after changing {before}. Got {result!r}")
        print(f"{len(mutations)}/{len(mutations)} restart custody variants rejected by runtime assertions")
