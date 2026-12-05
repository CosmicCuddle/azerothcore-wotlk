"""Exercise the protected grant transaction through simulated native operations."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
parser.add_argument("--mysql", action="store_true", help="Exercise the native adapter with C API fault injection")
parser.add_argument("--mysql-version", choices=("80046", "80400"), default="80046")
args = parser.parse_args()

fixture = Path(__file__).with_name("protected_grant_writer_checks.cpp")
headers = fixture.resolve().parents[2] / "src/server/database/Database/Implementation"
name = "PB59MySqlGrantTransaction.h" if args.mysql else "PB59ProtectedGrantWriter.h"
source = (headers / name).read_text(encoding="utf-8")
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-protected-grant-") as temporary:
    work = Path(temporary)
    header = work / name
    binary = work / "protected-grants.exe"
    command = args.compiler + flags + ["-I", str(work), "-I", str(headers), str(fixture), "-o", str(binary)]
    if args.mysql:
        command = args.compiler + [
            "-DPB59_TEST_MYSQL_GRANT", f"-DMYSQL_VERSION_ID={args.mysql_version}",
            "-I", str(fixture.parent / "fixtures/mysql_grant"),
            "-I", str(headers.parent),
        ] + command[len(args.compiler):]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    if args.mutants:
        variants = ([
            ("|| reconnect ||", "|| false ||"),
            ("            (connection->server_status & SERVER_STATUS_IN_TRANS) ||\n", ""),
            ("|| null || error ||", "|| false || error ||"),
            ("|| null || error ||", "|| null || false ||"),
            ("mysql_stmt_num_rows(statement.get()) != 1 || ", ""),
            ("!mysql_warning_count(connection) && ", ""),
            ("mysql_stmt_affected_rows(statement.get()) == 1 &&", "true &&"),
            ("ReadOne(\"SELECT CONNECTION_ID()\", {}) == transaction.connection &&",
             "ReadOne(\"SELECT CONNECTION_ID()\", {}).has_value() &&"),
        ] if args.mysql else [
            ("|| !receipt.MatchesSealedItems(sealed->Items()) ", ""),
            ("!receipt.Claim(request.scope, request.root, request.allocator, request.original, item)", "false"),
            ("GrantActorKind::RandomBot, _authority->planSerial", "GrantActorKind::Altbot, _authority->planSerial"),
            ("!creation._consumed || !Current()", "!creation._consumed"),
            ("!creation._consumed || !Current()", "!Current()"),
            ("!save._staged || !Current()", "!save._staged"),
            ("!_session.CheckStagedGrant(*_transaction, serial, position, staged[position]) || !Current()",
             "(void(_session.CheckStagedGrant(*_transaction, serial, position, staged[position])), !Current())"),
            ("            if (!CurrentForPublication())\n"
             "                return GrantMaterializationStatus::Unconfirmed;\n", ""),
            (" || !permit._consumed ||", " ||"),
            ("!permit._consumed ||\n                !CurrentForPublication()", "!permit._consumed"),
            ("_consumed || row != _row ||", "_consumed || (void(row), false) ||"),
            ("            if (startedPlan)\n                session.RetainGrantCustody(startedPlan);\n", ""),
            ("if (!_session.CommitDurably(*_transaction))", "if (void(_session.CommitDurably(*_transaction)), false)"),
        ])
        for before, after in variants:
            if source.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(source.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("protected grant line "):
                raise RuntimeError(f"Expected the grant fixture to reject {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} protected grant variants rejected")
