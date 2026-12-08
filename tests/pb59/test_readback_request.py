"""Compile the dormant request gate with real recovery and receipt headers.
Only database statement and prepared-binding declarations are extracted.
No DB, engine or native query is executed.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

fixtures = ("readback_request_checks.cpp", "receipt_store_checks.cpp", "retained_readback_checks.cpp",
            "whole_inventory_clearance_checks.cpp", "restart_grant_marker_checks.cpp",
            "recovery_proof_policy_checks.cpp", "gateway_reconciliation_checks.cpp")
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
crypto_fixture = "gateway_signature_checks.cpp"
ledger_fixture = "approval_ledger_fixture.cpp"
fence_fixture = "mysql_recovery_fence_checks.cpp"
startup_fixture = "mysql_gateway_startup_checks.cpp"
parser.add_argument("--test", choices=(*fixtures, crypto_fixture, ledger_fixture, fence_fixture, startup_fixture),
                    action="append",
                    help="Run only the selected fixture")
parser.add_argument("--mysql-version", choices=("80046", "80400"), default="80046",
                    help="Select the client API variant for the MySQL fixtures")
parser.add_argument("--crypto-library", default="-lcrypto", help="Link real OpenSSL for the signature fixture")
parser.add_argument("--sqlite-library", default="-lsqlite3", help="Link real SQLite for the approval ledger fixture")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
player = root / "src/server/game/Entities/Player"
database = root / "src/server/database/Database"


def section(path, start, finish):
    text = path.read_text(encoding="utf-8")
    a = text.index(start)
    b = text.index(finish, a + len(start))
    return text[a:b + len(finish)]


with tempfile.TemporaryDirectory(prefix="pb59-readback-request-") as temp:
    work = Path(temp)
    aliases = "\n".join(f"using {sign}{width} = std::{sign}{width}_t;"
                        for sign in ("int", "uint") for width in (8, 16, 32, 64))
    preamble = "#pragma once\n#include <cstdint>\n#include <cstddef>\n" + aliases + "\n"
    enum = section(database / "Implementation/CharacterDatabase.h", "enum CharacterDatabaseStatements", "\n};")
    (work / "CharacterDatabase.h").write_text(preamble + enum + "\n", encoding="utf-8")
    binding = section(database / "PreparedStatement.h", "struct PreparedStatementData", "\n};")
    (work / "PreparedStatement.h").write_text(preamble + "#include <string>\n#include <variant>\n#include <vector>\n"
                                              + binding + "\n", encoding="utf-8")
    for name in ("PB59ExpectedInventoryWrites.h", "PB59InventoryReadbackComparison.h",
                 "PB59InventoryReadbackRequest.h", "PB59RetainedInventoryReadback.h", "PB59RecoveryEvidence.h",
                 "PB59InventoryBatchPlan.h", "PB59InventorySlotFacts.h", "PB59WholeInventoryClearance.h",
                 "PB59CharacterSaveEvidence.h", "PB59RestartGrantMarker.h", "PB59RestartGrantClearance.h",
                 "PB59RecoveryProofPolicy.h", "PB59PhysicalRecoveryIdentity.h",
                 "PB59RestartReviewEncoding.h", "PB59RestartRecoveryGateway.h",
                 "PB59LegacyRecoveryGateway.h",
                 "PB59GatewayReconciliation.h", "PB59AuthenticatedRecoveryStatus.h",
                 "PB59WholeInventoryCollector.h", "PB59CompleteReadbackResult.h", "PB59ReadbackQueryPlan.h",
                 "PB59ReadbackRowDecoder.h", "PB59ReadbackWireValues.h"):
        shutil.copyfile(player / name, work / name)
    shutil.copyfile(database / "DatabaseTransactionResult.h", work / "DatabaseTransactionResult.h")
    flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread"]
    if args.ndebug:
        flags += ["-DNDEBUG", "-O2"]
    for test in args.test or fixtures:
        binary = work / (Path(test).stem + ".exe")
        command = args.compiler + flags + ["-I", str(work), "-I", str(database / "Implementation")]
        libraries = []
        if test in (crypto_fixture, ledger_fixture):
            name = "PB59SignedRecoveryEvidence.h"
            shutil.copyfile(player / name, work / name)
            for include in ("review_crypto", "mysql_grant"):
                command += ["-I", str(Path(__file__).with_name("fixtures") / include)]
            libraries.append(args.crypto_library)
        if test == crypto_fixture:
            name = "PB59SignedTerminalRecovery.h"
            shutil.copyfile(player / name, work / name)
        if test == ledger_fixture:
            for name in ("PB59DurableApprovalLedger.h", "PB59DurableRecoveryStatus.h",
                         "PB59RecoverySettlementAuthority.h"):
                shutil.copyfile(player / name, work / name)
            command += ["-I", str(Path(__file__).with_name("fixtures") / "approval_ledger")]
            libraries.append(args.sqlite_library)
        if test == fence_fixture:
            name = "PB59MySqlRecoveryFence.h"
            shutil.copyfile(player / name, work / name)
        if test in (fence_fixture, startup_fixture):
            command += ["-I", str(database), "-I", str(Path(__file__).with_name("fixtures") / "mysql_grant"),
                        f"-DMYSQL_VERSION_ID={args.mysql_version}"]
        command += [str(Path(__file__).with_name(test)), "-o", str(binary)] + libraries
        subprocess.run(command, check=True, timeout=90)
        if test == ledger_fixture:
            from test_approval_ledger import exercise_approval_ledger
            exercise_approval_ledger(binary, work)
        else:
            subprocess.run([str(binary)], check=True, timeout=30)
