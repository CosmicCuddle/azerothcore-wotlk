"""Exercise bound snapshots and the locked collector with simulated client calls.
Requires installed MySQL/MariaDB client headers. The owner test opens a
disposable SQLite ledger. All MySQL calls are simulated.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

fixtures = ("real_gate_snapshot_checks.cpp", "locked_inventory_collector_checks.cpp")
compile_fixture = "restart_transport_compile_checks.cpp"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--client-include", action="append", help="Repeat to add multiple client header directories")
parser.add_argument("--crypto-library", default="-lcrypto", help="Link OpenSSL for the recovery status fixture")
parser.add_argument("--sqlite-library", default="-lsqlite3", help="Link SQLite for the recovery status fixture")
parser.add_argument("--test", choices=(*fixtures, compile_fixture), action="append", help="Run only the selected fixture")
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
                 "PB59InventoryBatchPlan.h", "PB59InventorySlotFacts.h",
                 "PB59CharacterSaveEvidence.h", "PB59BoundSnapshotReadback.h",
                 "PB59SnapshotReadback.h", "PB59ReadbackTransactionControl.h",
                 "PB59ExecuteDecodedReadback.h", "PB59ExecuteReadbackQueries.h",
                 "PB59BufferedReadbackFetch.h", "PB59CompleteReadbackResult.h", "PB59ReadbackQueryPlan.h",
                 "PB59ReadbackRowDecoder.h", "PB59ReadbackWireValues.h", "PB59DecodeCompleteReadback.h",
                 "PB59WholeInventoryClearance.h", "PB59WholeInventoryCollector.h",
                 "PB59MySqlWholeInventoryCollector.h", "PB59RestartGrantMarker.h", "PB59MySqlRestartGrantMarker.h",
                 "PB59RestartGrantClearance.h", "PB59MySqlRestartGrantClearance.h",
                 "PB59MySqlRecoveryFence.h", "PB59RecoveryProofPolicy.h", "PB59PhysicalRecoveryIdentity.h",
                 "PB59RestartReviewEncoding.h",
                 "PB59RestartRecoveryGateway.h", "PB59LegacyRecoveryGateway.h", "PB59GatewayReconciliation.h",
                 "PB59AuthenticatedRecoveryStatus.h", "PB59SignedRecoveryEvidence.h", "PB59SignedTerminalRecovery.h",
                 "PB59DurableApprovalLedger.h", "PB59DurableRecoveryStatus.h",
                 "PB59UnchangedRecoverySnapshot.h", "PB59MySqlUnchangedRecoverySnapshot.h",
                 "PB59RestartRecoverySnapshot.h", "PB59MySqlRestartRecoverySnapshot.h",
                 "PB59MySqlRecoveryStatusSession.h", "PB59MySqlRecoveryStatusOwner.h",
                 "PB59CallerBoundRecoveryStatus.h", "PB59RecoverySettlementAuthority.h",
                 "PB59TerminalSignerSeparation.h"):
        shutil.copyfile(player / name, work / name)
    shutil.copyfile(database / "DatabaseTransactionResult.h", work / "DatabaseTransactionResult.h")
    flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
    if args.ndebug:
        flags += ["-DNDEBUG", "-O2"]
    for directory in args.client_include or ["/usr/include/mysql"]:
        flags.extend(["-I", directory])
    for test in args.test or fixtures:
        compile_flags = flags.copy()
        if test in (compile_fixture, "locked_inventory_collector_checks.cpp"):
            for include in ("review_crypto", "approval_ledger"):
                compile_flags += ["-I", str(Path(__file__).with_name("fixtures") / include)]
        if test == compile_fixture:
            subprocess.run(args.compiler + compile_flags + ["-fsyntax-only", "-I", str(work), "-I", str(database),
                "-I", str(database / "Implementation"), str(Path(__file__).with_name(test))], check=True, timeout=90)
            print("grant writer, restart marker, clearance and recovery status MySQL entry points compiled")
            continue
        binary = work / (Path(test).stem + ".exe")
        libraries, run_args = [], []
        if test == "locked_inventory_collector_checks.cpp":
            from test_approval_ledger import initialize_approval_ledger
            libraries = [args.crypto_library, args.sqlite_library]
            ledger = work / "native-status-ledger.sqlite"
            initialize_approval_ledger(ledger)
            run_args = [str(ledger)]
        subprocess.run(args.compiler + compile_flags + ["-I", str(work), "-I", str(database),
            "-I", str(database / "Implementation"),
            str(Path(__file__).with_name(test)), "-o", str(binary)] + libraries,
            check=True, timeout=90)
        subprocess.run([str(binary), *run_args], check=True, timeout=30)
