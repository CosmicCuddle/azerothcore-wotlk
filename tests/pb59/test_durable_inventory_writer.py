"""Exercise scoped durable inventory admission with simulated database transactions."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
args = parser.parse_args()

fixture = Path(__file__).with_name("durable_inventory_writer_checks.cpp")
headers = fixture.resolve().parents[2] / "src/server/database/Database/Implementation"
name = "PB59DurableInventoryWriter.h"
source = (headers / name).read_text(encoding="utf-8")

flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-durable-inventory-writer-") as temporary:
    work = Path(temporary)
    header = work / name
    binary = work / "durable-writer.exe"
    command = args.compiler + flags + ["-I", str(work), "-I", str(headers), str(fixture), "-o", str(binary)]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    if args.mutants:
        variants = [
            ('AND format_version = ? AND restore_epoch = ? FOR SHARE NOWAIT',
             'AND format_version = ? AND restore_epoch = ? FOR UPDATE'),
            ('AND g.ordinal = r.ordinal WHERE', 'WHERE'),
            ('AND r.kind = 1 AND r.cleared_at IS NULL LIMIT 1 FOR SHARE NOWAIT)";\n}',
             'AND r.kind = 1 LIMIT 1 FOR SHARE NOWAIT)";\n}'),
            ('            if (auto held = Blocked(Read(CandidateHeld, _scope.installation, _scope.realm, item),\n'
             '                    InventoryWriteStatus::CandidateHeld))\n                return held;\n', ''),
            ('if (!result || *result > 1)', 'if (!result)'),
            ('if (!_session.StageInventoryWrite(*_transaction, mutation, *footprint) || !Current() ||',
             'if (!_session.StageInventoryWrite(*_transaction, mutation, *footprint) ||'),
            ('!_session.CommitDurably(*_transaction))', '(void(_session.CommitDurably(*_transaction)), false))'),
        ]
        for before, after in variants:
            if source.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(source.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("durable writer line "):
                raise RuntimeError(f"Expected the writer fixture to reject {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} durable writer variants rejected")
