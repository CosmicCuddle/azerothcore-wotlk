"""Exercise the protected grant transaction through simulated native operations."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
parser.add_argument("--mysql", action="store_true", help="Exercise the native adapter with C API fault injection")
parser.add_argument("--mysql-version", choices=("80046", "80400"), default="80046")
parser.add_argument("--crypto-library", default="-lcrypto", help="Link a real SHA-256 implementation")
args = parser.parse_args()

fixture = Path(__file__).with_name("protected_grant_writer_checks.cpp")
headers = fixture.resolve().parents[2] / "src/server/database/Database/Implementation"
name = "PB59MySqlCustodyConnection.h" if args.mysql else "PB59ProtectedGrantWriter.h"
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
        shutil.copyfile(headers / "PB59MySqlGrantTransaction.h", work / "PB59MySqlGrantTransaction.h")
        command = args.compiler + [
            "-DPB59_TEST_MYSQL_GRANT", f"-DMYSQL_VERSION_ID={args.mysql_version}",
            "-I", str(fixture.parent / "fixtures/mysql_grant"),
            "-I", str(headers.parent),
        ] + command[len(args.compiler):] + [args.crypto_library]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    if args.mutants:
        variants = ([
            ("|| reconnect ||", "|| false ||"),
            (" || (connection->server_status & SERVER_STATUS_IN_TRANS)", ""),
            ("|| null || error ||", "|| false || error ||"),
            ("|| null || error ||", "|| null || false ||"),
            ("mysql_stmt_num_rows(statement.get()) != 1 || ", ""),
            ("!mysql_warning_count(connection) && ", ""),
            ("ExecuteMutation(sql, inputs) == 1", "ExecuteMutation(sql, inputs).has_value()"),
            ("metadataLockWaitSeconds && rowLockWaitSeconds;", "metadataLockWaitSeconds;"),
            ("connection.ReadBound(sql, input) == 1", "connection.ReadBound(sql, input).has_value()"),
            ("ReadOne(\"SELECT CONNECTION_ID()\", {}) == _connectionId &&",
             "ReadOne(\"SELECT CONNECTION_ID()\", {}).has_value() &&"),
        ] if args.mysql else [
            ("|| !receipt.MatchesSealedItems(sealed->Items()) ", ""),
            ("!receipt.Claim(request.scope, request.root, request.allocator, request.original, item)", "false"),
            ("GrantActorKind::RandomBot, _authority->planSerial", "GrantActorKind::Altbot, _authority->planSerial"),
            ("!creation._consumed || !Current() ||", "!creation._consumed ||"),
            ("!creation._consumed || !Current() ||", "!Current() ||"),
            ("AttachGrant(*_transaction, serial, position, item) || !Current())",
             "AttachGrant(*_transaction, serial, position, item))"),
            (" || !save._consumed", ""),
            ("!save._consumed || !Current()", "!save._consumed"),
            ("            if (startedPlan)\n                session.RetainGrantCustody(startedPlan);\n", ""),
            ("!_session.StageSelectedGrantJournal(*_transaction, *_authority, plan->items)",
             "(void(_session.StageSelectedGrantJournal(*_transaction, *_authority, plan->items)), false)"),
            ("!_session.CommitDurably(*_transaction)", "(void(_session.CommitDurably(*_transaction)), false)"),
        ])
        cases = [(header, source, before, after) for before, after in variants]
        if args.mysql:
            writer = work / "PB59MySqlGrantTransaction.h"
            writer_source = writer.read_text(encoding="utf-8")
            cases.extend((writer, writer_source, before, after) for before, after in [
                ("_connection.ReadBound(GrantJournalStatement::VerifyStoredSet, set) != 1 ||", "false ||"),
                ("_connection.ReadBound(GrantJournalStatement::CountStoredMembers, memberCount) != count",
                 "(void(memberCount), false)"),
                ("_connection.ReadBound(GrantJournalStatement::VerifyStoredMember, bindings) != 1",
                 "(void(bindings), false)"),
            ])
        for index, (target, original, before, after) in enumerate(cases):
            if original.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            target.write_text(original.replace(before, after), encoding="utf-8")
            mutant = work / f"protected-grants-{index}.exe"
            mutant_command = command.copy()
            mutant_command[mutant_command.index("-o") + 1] = str(mutant)
            subprocess.run(mutant_command, check=True, timeout=90)
            result = subprocess.run([str(mutant)], capture_output=True, text=True, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("protected grant line "):
                raise RuntimeError(f"Expected the grant fixture to reject {before}. Got {result!r}")
            target.write_text(original, encoding="utf-8")
        print(f"{len(cases)}/{len(cases)} protected grant variants rejected")
