"""Exercise the protected grant transaction through simulated native operations."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
args = parser.parse_args()

fixture = Path(__file__).with_name("protected_grant_writer_checks.cpp")
headers = fixture.resolve().parents[2] / "src/server/database/Database/Implementation"
name = "PB59ProtectedGrantWriter.h"
source = (headers / name).read_text(encoding="utf-8")
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-protected-grant-") as temporary:
    work = Path(temporary)
    header = work / name
    binary = work / "protected-grants.exe"
    command = args.compiler + flags + ["-I", str(work), "-I", str(headers), str(fixture), "-o", str(binary)]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    if args.mutants:
        variants = [
            ("|| !receipt.MatchesSealedItems(sealed->Items()) ", ""),
            ("!receipt.Claim(request.scope, request.root, request.allocator, request.original, item)", "false"),
            ("GrantActorKind::RandomBot, _authority->planSerial", "GrantActorKind::Altbot, _authority->planSerial"),
            ("NotifyGrantCreation(*_transaction, serial, position, item) || !Current() ||",
             "NotifyGrantCreation(*_transaction, serial, position, item) ||"),
            ("AttachGrant(*_transaction, serial, position, item) || !Current() ||",
             "AttachGrant(*_transaction, serial, position, item) ||"),
            ("StageGrantSave(*_transaction, serial, position, item) || !Current()",
             "StageGrantSave(*_transaction, serial, position, item)"),
            ("            if (startedPlan)\n                session.RetainGrantCustody(startedPlan);\n", ""),
            ("if (!_session.CommitDurably(*_transaction))", "if (void(_session.CommitDurably(*_transaction)), false)"),
        ]
        for before, after in variants:
            if source.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(source.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("protected grant line "):
                raise RuntimeError(f"Expected the grant fixture to reject {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} protected grant variants rejected")
