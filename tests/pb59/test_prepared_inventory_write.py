"""Exercise the native prepared-task and queue handoff with a DB execution double."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
parser.add_argument("--completion-mutant", action="store_true")
parser.add_argument("--native-save-mutants", action="store_true")
parser.add_argument("--standalone-save-mutants", action="store_true")
parser.add_argument("--shutdown-mutants", action="store_true")
parser.add_argument("--paired-writer-mutants", action="store_true")
parser.add_argument("--ubsan-trap", action="store_true")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
database = root / "src/server/database/Database"
player = root / "src/server/game/Entities/Player"
queue = root / "src/common/Threading"
source = Path(__file__).with_name("prepared_inventory_write_checks.cpp")


def section(filename, begin, end):
    text = filename.read_text(encoding="utf-8")
    start = text.index(begin)
    return text[start:text.index(end, start + len(begin))]


pool = database / "DatabaseWorkerPool.cpp"
transaction = database / "Transaction.cpp"
storage = player / "PlayerStorage.cpp"
worker = (database / "DatabaseWorker.cpp").read_text(encoding="utf-8")
declarations = section(player / "Player.h", "    // Dormant adapter.",
                       "    [[nodiscard]] static std::unique_ptr<PB59PreparedRecoverySave>")
definitions = [
    section(pool, "template <class T>\nSQLTransaction<T> DatabaseWorkerPool<T>::BeginTransaction(",
            "template <class T>\nvoid DatabaseWorkerPool<T>::CommitTransaction("),
    section(pool, "template <class T>\nstd::future<DatabaseTransactionResult> DatabaseWorkerPool<T>::"
            "AsyncCommitTransactionWithOutcome(", "template <class T>\nvoid DatabaseWorkerPool<T>::"
            "DirectCommitTransaction("),
    section(transaction, "void TransactionBase::Append(std::string_view sql)", "//- Append a prepared statement"),
    section(transaction, "TransactionWithOutcomeTask::~TransactionWithOutcomeTask()", "bool TransactionCallback::"),
    worker[worker.index("DatabaseWorker::DatabaseWorker("):],
]
standalone = "\n".join([
    section(storage, "namespace\n{\n    void ReportPB59SaveResult(", "namespace\n{\n    using SaveObserver"),
    section(storage, "namespace\n{\n    using SaveObserver", "class Player::PB59PreparedRecoverySave"),
    section(storage, "void Player::DrainPB59CharacterSaveEvidence(", "// Dormant owner. Keep it alive"),
])
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread"]
if args.ubsan_trap:
    flags += ["-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-prepared-inventory-write-") as temporary:
    work = Path(temporary)
    binary = work / "prepared-write.exe"
    (work / "Define.h").write_text(
        "#pragma once\n#include <cstdint>\n#define AC_DATABASE_API\n"
        "using uint8 = std::uint8_t;\nusing uint32 = std::uint32_t;\n", encoding="utf-8")
    (work / "StringFormat.h").write_text(
        "#pragma once\n#include <string>\n#include <string_view>\n"
        "namespace Acore { template<class... Args> std::string StringFormat(std::string_view, Args&&...); }\n",
        encoding="utf-8")
    native = "\n".join(definitions)
    definition_file = work / "PreparedTaskDefinitions.inc"
    definition_file.write_text(native, encoding="utf-8")
    producer_file = work / "TrackedStandaloneSaveDefinitions.inc"
    producer_file.write_text(standalone, encoding="utf-8")
    (work / "TrackedStandaloneSaveDeclarations.inc").write_text(declarations, encoding="utf-8")
    header_name = "PB59PreparedInventoryWrite.h"
    store_name = "PB59PendingInventoryWrites.h"
    fence_name = "PB59InventoryWriteFence.h"
    bridge = (player / header_name).read_text(encoding="utf-8")
    store = (player / store_name).read_text(encoding="utf-8")
    fence = (player / fence_name).read_text(encoding="utf-8")
    # Keep quoted includes and variant headers in the same include tree.
    (work / header_name).write_text(bridge, encoding="utf-8")
    (work / store_name).write_text(store, encoding="utf-8")
    (work / fence_name).write_text(fence, encoding="utf-8")
    includes = [argument for path in (work, player, database, queue) for argument in ("-I", str(path))]
    compile_fixture = args.compiler + flags + includes + [str(source), "-o", str(binary)]
    subprocess.run(compile_fixture, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)
    if args.completion_mutant:
        guard = "if (!task || !result.valid())"
        if native.count(guard) != 1:
            raise RuntimeError("Expected one protected completion guard")
        definition_file.write_text(native.replace(guard, "if (!task)"), encoding="utf-8")
        subprocess.run(compile_fixture, check=True, timeout=90)
        result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
        if result.returncode != 1 or not result.stderr.startswith("prepared inventory write line "):
            raise RuntimeError(f"Expected ordinary dispatch to be caught. Got {result!r}")
        print("1/1 protected completion fault variant rejected by runtime assertion")
        definition_file.write_text(native, encoding="utf-8")
    if any((args.mutants, args.native_save_mutants, args.standalone_save_mutants, args.shutdown_mutants,
            args.paired_writer_mutants)):
        mutants = []
        if args.mutants:
            mutants += [
                (definition_file, native, "auto task = std::move(prepared._task);",
                 "auto task = std::make_unique<TransactionWithOutcomeTask>(BeginTransaction());"),
                (work / header_name, bridge, "(void)_writer.Complete(settled);", "(void)settled;"),
                (work / header_name, bridge, " || (!_nativeBuildStarted && !MarkWriters())", ""),
                (work / store_name, store, "return !entry.ticket.sequence;", "return !entry.write;"),
                (work / store_name, store, "                reservation.Keep();\n", ""),
                (work / store_name, store,
                 "        if constexpr (!NativeSave)\n"
                 "            if (_closed)\n"
                 "                return {Admission::Closed};\n", ""),
                (work / store_name, store, "auto& slot = _slots[_nextPoll];", "auto& slot = _slots[count];"),
            ]
        if args.native_save_mutants:
            mutants += [
                (work / store_name, store,
                 "        if constexpr (!NativeSave)\n"
                 "            if (_closed)\n"
                 "                return {Admission::Closed};",
                 "        if (_closed)\n            return {Admission::Closed};"),
                (work / header_name, bridge, "_nativeBuildStarted && !result.IsCommitted()", "false"),
                (work / store_name, store, "if (!write->MarkNativeBuildStarted())", "if (false)"),
            ]
        if args.standalone_save_mutants:
            mutants += [
                (work / store_name, store, "slot->diagnostics = std::move(diagnostics);",
                 "slot->diagnostics = std::nullopt;"),
                (producer_file, standalone, "create || logout || ", "((void)create, (void)logout, false) || "),
                (producer_file, standalone, "if (submission.status == PB59::InventoryWriteAdmission::Uncertain)",
                 "if (false)"),
            ]
        if args.shutdown_mutants:
            mutants += [
                (producer_file, standalone, "if (completed->result.IsCommitted())",
                 "if (completed->result.IsCommitted() || completed->result.status == DatabaseTransactionStatus::Empty)"),
                (producer_file, standalone, 'else\n        LOG_ERROR("entities.player", "PB59 tracked save GUID',
                 'else if (false)\n        LOG_ERROR("entities.player", "PB59 tracked save GUID'),
                (producer_file, standalone, "    writes.CloseAdmission();\n", ""),
                (producer_file, standalone, "    while (PollPB59TrackedStandaloneSave(writes))\n        continue;",
                 "    PollPB59TrackedStandaloneSave(writes);"),
            ]
        if args.paired_writer_mutants:
            mutants += [
                (work / fence_name, fence, " || a->uncertain || b->uncertain", ""),
                (work / fence_name, fence, "                _entry->paired = false;\n", ""),
                (work / fence_name, fence, " && !entry->paired", ""),
                (work / fence_name, fence, " || a->writers || b->writers", ""),
                (work / header_name, bridge, " && (!_secondWriter || _secondWriter->MarkPossiblySubmitted())", ""),
                (work / header_name, bridge, "(void)_secondWriter->Complete(settled);", "(void)settled;"),
                (work / store_name, store, "{guid, ++_sequence, secondGuid}", "{guid, ++_sequence}"),
            ]
        for target, original, before, after in mutants:
            if original.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            target.write_text(original.replace(before, after), encoding="utf-8")
            subprocess.run(compile_fixture, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("prepared inventory write line "):
                raise RuntimeError(f"Expected a fixture assertion after changing {before}. Got {result!r}")
            target.write_text(original, encoding="utf-8")
        print(f"{len(mutants)}/{len(mutants)} prepared-task and store mutants rejected by runtime assertions")

    if args.mutants:
        handoff = "(void)task.release(); // queue/worker owns it after successful admission"
        if native.count(handoff) != 1:
            raise RuntimeError("Expected one successful queue handoff")
        lost = native.replace(handoff, '{ (void)task.release(); throw std::runtime_error("lost dispatch result"); }')
        definition_file.write_text(lost, encoding="utf-8")
        subprocess.run(compile_fixture + ["-DPB59_TEST_LOST_DISPATCH_RESULT"], check=True, timeout=90)
        subprocess.run([str(binary)], check=True, timeout=30)
