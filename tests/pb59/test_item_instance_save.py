"""Run native item statement capture and save bodies with local Item and pool doubles."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
parser.add_argument("--batch-mutants", action="store_true")
parser.add_argument("--receipt-mutants", action="store_true")
parser.add_argument("--hold-mutants", action="store_true")
parser.add_argument("--pending-recovery-mutants", action="store_true")
parser.add_argument("--shared-service-mutants", action="store_true")
parser.add_argument("--retained-completion-mutants", action="store_true")
parser.add_argument("--expected-write-mutants", action="store_true")
parser.add_argument("--retained-readback-mutants", action="store_true")
parser.add_argument("--custody-mutants", action="store_true")
parser.add_argument("--prewrite-holder-mutants", action="store_true")
parser.add_argument("--durable-boundary-mutants", action="store_true")
parser.add_argument("--store-request-mutants", action="store_true")
parser.add_argument("--store-adoption-mutants", action="store_true")
parser.add_argument("--forward-actor-mutants", action="store_true")
parser.add_argument("--continuous-recovery-mutants", action="store_true")
parser.add_argument("--serialized-continuation-mutants", action="store_true")
parser.add_argument("--recovery-write-set-mutants", action="store_true")
parser.add_argument("--forward-service-mutants", action="store_true")
parser.add_argument("--recovery-marker-service-mutants", action="store_true")
parser.add_argument("--scheduled-save-service-mutants", action="store_true")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
database = root / "src/server/database/Database"
item = root / "src/server/game/Entities/Item"
player = root / "src/server/game/Entities/Player"
source = Path(__file__).with_name("item_instance_save_checks.cpp")


def section(path, begin, end):
    text = path.read_text(encoding="utf-8")
    start = text.index(begin)
    return text[start:text.index(end, start + len(begin))]


definitions = "\n".join([
    section(database / "PreparedStatement.cpp", "PreparedStatementBase::PreparedStatementBase(", "//- Execution"),
    section(database / "Transaction.cpp", "void TransactionBase::AppendPreparedStatement(",
            "bool TransactionTask::Execute()"),
    section(database / "Transaction.cpp", "TransactionWithOutcomeTask::~TransactionWithOutcomeTask()",
            "bool TransactionCallback::"),
    section(database / "DatabaseWorkerPool.cpp",
            "template <class T>\nSQLTransaction<T> DatabaseWorkerPool<T>::BeginTransaction(",
            "template <class T>\nvoid DatabaseWorkerPool<T>::CommitTransaction("),
    section(database / "DatabaseWorkerPool.cpp",
            "template <class T>\nstd::future<DatabaseTransactionResult> DatabaseWorkerPool<T>::"
            "AsyncCommitPreparedTransactionWithOutcome(",
            "template <class T>\nvoid DatabaseWorkerPool<T>::DirectCommitTransaction("),
    section(item / "Item.cpp", "bool Item::AppendItemInstanceSave(", "bool Item::LoadFromDB("),
    section(item / "Item.cpp", "uint8 Item::GetBagSlot()", "bool Item::IsEquipped()"),
    section(item / "Container/Bag.cpp", "Item* Bag::GetItemByPos(", "std::string Bag::GetDebugInfo()"),
    section(player / "PlayerStorage.cpp", "Item* Player::GetItemByPos(uint16", "std::optional<PB59::Stamp>"),
    section(player / "PlayerStorage.cpp", "std::optional<PB59::Stamp> Player::CapturePB59InventoryStamp() const",
            "bool Player::CheckPB59InventoryBatchPlan("),
    section(player / "PlayerStorage.cpp", "Bag* Player::GetBagByPos(", "uint32 Player::GetFreeInventorySpace()"),
    section(player / "PlayerStorage.cpp", "std::optional<PB59::InventorySlotFacts> Player::CapturePB59InventorySlot(",
            "bool Player::SuspendPB59OriginalQueue("),
    section(player / "PlayerStorage.cpp", "namespace\n{\n    void ReportPB59SaveResult(",
            "namespace\n{\n    using SaveObserver"),
    section(player / "PlayerStorage.cpp", "namespace\n{\n    using SaveObserver",
            "void Player::DrainPB59CharacterSaveEvidence("),
    section(player / "PlayerStorage.cpp", "PB59::InventoryWriteSubmission Player::TryPB59TrackedStandaloneSave(",
            "    using Readback = PB59PendingRecoverySaves::Readback;"),
    # This fixture exercises custody and shutdown. The independent snapshot fixture owns wire coverage.
    section(player / "PlayerStorage.cpp", "    PB59RecoveryWriteFence _fence;",
            "void Player::SaveToDB(bool create, bool logout)"),
    section(player / "PlayerUpdates.cpp", "bool Player::AdditionalSaveDue(",
            "// save only the data flagged by AdditionalSavingAddMask"),
])
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-item-instance-save-") as temporary:
    work = Path(temporary)
    binary = work / "item-save.exe"
    aliases = "\n".join(f"using {sign}{width} = std::{sign}{width}_t;"
                        for sign in ("int", "uint") for width in (8, 16, 32, 64))
    (work / "Define.h").write_text(
        f"#pragma once\n#include <cstdint>\n#define AC_DATABASE_API\n{aliases}\n", encoding="utf-8")
    (work / "StringFormat.h").write_text(
        "#pragma once\n#include <string>\n#include <string_view>\n"
        "namespace Acore { template<class... Args> std::string StringFormat(std::string_view, Args&&...); }\n",
        encoding="utf-8")
    # The fixture declares its existing symbolic statement enum before including the readback header.
    (work / "CharacterDatabase.h").write_text("#pragma once\n", encoding="utf-8")
    extracted = work / "ItemInstanceSaveDefinitions.inc"
    extracted.write_text(definitions, encoding="utf-8")
    include_paths = (work, database, database / "Implementation", player,
                     root / "src/common/Utilities", root / "src/common/Threading")
    includes = [argument for path in include_paths for argument in ("-I", str(path))]
    compile_fixture = args.compiler + flags + includes + [str(source), "-o", str(binary)]
    subprocess.run(compile_fixture, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)
    if any((args.mutants, args.batch_mutants, args.receipt_mutants, args.hold_mutants,
            args.pending_recovery_mutants, args.shared_service_mutants, args.retained_completion_mutants,
            args.expected_write_mutants, args.retained_readback_mutants, args.custody_mutants,
            args.prewrite_holder_mutants, args.durable_boundary_mutants, args.store_request_mutants,
            args.store_adoption_mutants, args.forward_actor_mutants, args.continuous_recovery_mutants,
            args.serialized_continuation_mutants, args.recovery_write_set_mutants, args.forward_service_mutants,
            args.recovery_marker_service_mutants, args.scheduled_save_service_mutants)):
        variants = []
        if args.mutants:
            variants += [
                ("auto const owner = GetOwnerGUID().GetRawValue();",
                 "auto const owner = GetOwnerGUID().GetCounter();"),
                ("if (state == ITEM_CHANGED && IsWrapped())", "if (IsWrapped())"),
                ("i < MAX_ENCHANTMENT_SLOT; ++i)\n    {\n        ssEnchants",
                 "i < MAX_ENCHANTMENT_SLOT - 1; ++i)\n    {\n        ssEnchants"),
                ("instance->SetData(++index, GetItemRandomPropertyId());",
                 "instance->SetData(++index, static_cast<uint32>(GetItemRandomPropertyId()));"),
                ("            (void)AppendItemInstanceSave(*trans);\n", ""),
                ("if (!links || links->item != expected)", "if (!links || !links->item)"),
                ("item->GetContainer() != container || item->GetPos() != pos ||", "item->GetPos() != pos ||"),
                (" || GetGuidValue(PLAYER_FIELD_INV_SLOT_HEAD + bag * 2) != containerGuid", ""),
                ("std::ranges::any_of(m_enchantDuration, [&](auto const& timer) { return timer.item == &item; })",
                 "false"),
                ("link->SetData(1, links->containerGuid.GetCounter());", "link->SetData(1, uint32{0});"),
            ]
        if args.batch_mutants:
            variants += [
                ("!positions[index] || !CheckPB59InventoryItemSave(positions[index], queue[index])",
                 "!positions[index]"),
                ("return id && ids.insert(id).second;", "return id && (void(ids.insert(id)), true);"),
                ("if (!eligible() || m_itemUpdateQueue != queue)", "if (m_itemUpdateQueue != queue)"),
                ("if (!eligible() || m_itemUpdateQueue != queue)", "if (!eligible())"),
                ("if (!hasWork || captured.incomplete || !eligible() || m_itemUpdateQueue != queue)",
                 "if ((void(hasWork), captured.incomplete) || !eligible() || m_itemUpdateQueue != queue)"),
            ]
        if args.receipt_mutants:
            variants += [
                (" || scope.GetTicket() != operation.ticket", ""),
                ("stamp, *transaction, &prepared->membership,\n                &expectedWrites, originals)",
                 "stamp, *CharacterDatabase.BeginTransaction(), &prepared->membership, &expectedWrites, originals)"),
                ("&expectedWrites, originals) ||\n            !current())", "&expectedWrites, originals))"),
                (" || captured.incomplete", ""),
                ("        else if (observer.AbandonProtected(*receipt))\n"
                 "            (void)observer.ConsumeProtected(*receipt);", ""),
            ]
        if args.hold_mutants:
            variants += [
                ("auto capture = fence.TryReserveCapture(operation.owner);\n"
                 "        if (!capture)\n            return {};\n"
                 "        auto hold = fence.TryPromoteCapture(*capture, operation.owner);",
                 "auto capture = fence.TryReserveCapture(operation.owner + 1);\n"
                 "        if (!capture)\n            return {};\n"
                 "        auto hold = fence.TryPromoteCapture(*capture, operation.owner + 1);"),
                ("!task->GetTransaction() ||\n            !Current(owner, operation, scope, stamp))\n"
                 "            return false;\n        possiblySubmitted =",
                 "!task->GetTransaction() ||\n            (void(Current(owner, operation, scope, stamp)), false))\n"
                 "            return false;\n        possiblySubmitted ="),
                ("hold->Settle(record->result)", "PB59RecoveryWriteFence::RecoverySettlement::NoWrite"),
                ("if (!record)\n            return std::nullopt;",
                 "if (!record) { (void)hold->Settle(DatabaseTransactionResult::FromExecutionCode("
                 "DatabaseTransactionResult::NotEnqueuedCode)); return std::nullopt; }"),
            ]
        if args.pending_recovery_mutants:
            variants += [
                ("if (!prepared._task || prepared._result.valid())", "if (!prepared._task)"),
                ("!prepared || &prepared->fence != &_fence", "!prepared"),
                ("        if (_closed)\n            return Admission::Closed;\n        if (!prepared",
                 "        if (!prepared"),
                ("if (result->settlement == PB59RecoveryWriteFence::RecoverySettlement::NoWrite)", "if (true)"),
                ("return save && save->receipt;", "return bool(save);"),
            ]
        if args.shared_service_mutants:
            variants += [
                ("_producers == 0 && standaloneDrained", "standaloneDrained"),
                ("                _recovery.CloseAdmission();\n", ""),
                ("if (auto refusal = _recovery.AdmissionRefusal())\n            return *refusal;", ""),
                ("return {std::move(recovery), _producers", "return {(void(recovery), std::nullopt), _producers"),
                ("if (service._closed)\n                return;", "if (false)\n                return;"),
                ("standaloneDrained && _recovery.Idle()", "standaloneDrained"),
            ]
        if args.retained_completion_mutants:
            variants += [
                ("            retainedCompletion.emplace(completed);", "            retainedCompletion.reset();"),
                ("Completion completed{operation, stamp, *record", "Completion completed{operation, {}, *record"),
                ("completed.operation == operation &&", "(void(operation), true) &&"),
                ("completed.stamp == stamp &&", "(void(stamp), true) &&"),
                ("completed.record.ticket == ticket)", "(void(ticket), true))"),
            ]
        if args.expected_write_mutants:
            variants += [
                ("values->link = {link->GetIndex(), link->GetParameters()};",
                 "values->link = {link->GetIndex(), {}};"),
                ("expected->instance = {instance->GetIndex(), parameters};",
                 "expected->instance = {instance->GetIndex(), {}};"),
                ("        if (giftOwner)\n            expected->giftOwner.emplace",
                 "        if (false)\n            expected->giftOwner.emplace"),
                (" || text->size() > PB59::Recovery::MaximumTextBytes", ""),
                ("expectedWrites, storeMarker};", "{}, storeMarker};"),
                ("!expectedWrites || completionBound", "completionBound"),
            ]
        if args.retained_readback_mutants:
            variants += [
                ("        if (_closed)\n            return std::nullopt;\n        auto* save = FindRetainedReadback(key);",
                 "        auto* save = FindRetainedReadback(key);"),
                ("        if (auto const* key = request.Key())\n",
                 "        if (_closed)\n            return {Readback::Outcome::Refused, std::nullopt};\n"
                 "        if (auto const* key = request.Key())\n"),
            ]
        if args.custody_mutants:
            variants += [
                ("_fence.HasUnresolvedCustody()};", "false};"),
                (" || !eligible(second)", ""),
                ("        return service;\n",
                 "        static PB59InventorySaveService replacement;\n"
                 "        static bool acquired = false;\n"
                 "        return std::exchange(acquired, true) ? replacement : service;\n"),
            ]
        if args.prewrite_holder_mutants:
            variants += [
                ("!completionBound || possiblySubmitted || !receipt", "!completionBound || !receipt"),
                ("!Current(owner, operation, scope, stamp))\n            return std::nullopt;\n        auto const bound",
                 "(void(Current(owner, operation, scope, stamp)), false))\n"
                 "            return std::nullopt;\n        auto const bound"),
                ("operation, stamp, bound->ticket,", "operation, stamp, SaveObserver::Ticket{},"),
            ]
        if args.durable_boundary_mutants:
            variants += [
                (" || !RetainPrewriteCustody()", ""),
                ("        if (prewriteStarted)\n            return std::nullopt;\n", ""),
                ("        if (prewriteStarted)\n            return false;\n", ""),
            ]
        if args.store_request_mutants:
            variants += [
                ("return ObjectGuid::Create<Kind>(counter).GetRawValue() == raw ? counter : 0;", "return counter;"),
                ("        if (!RetainPrewriteCustody())\n"
                 "            return std::nullopt;\n        storeBinding.emplace",
                 "        storeBinding.emplace"),
                ("marker->receipt.serial, marker->receipt.identity.sequence};",
                 "marker->receipt.serial + 1, marker->receipt.identity.sequence};"),
                ("std::exchange(storeBinding, std::nullopt)", "storeBinding"),
                ("!Current(owner, operation, scope, stamp))\n            return false;\n        auto const bound",
                 "(void(Current(owner, operation, scope, stamp)), false))\n"
                 "            return false;\n        auto const bound"),
            ]
        if args.store_adoption_mutants:
            variants += [
                ("storeMarker && !record->result.IsCommitted()", "false"),
                ("if (!save.ConfirmStorePrewrite(owner, scope, std::move(offered)))",
                 "if ((void(save.ConfirmStorePrewrite(owner, scope, std::move(offered))), false))"),
                ("save.possiblySubmitted = true;", "save.possiblySubmitted = false;"),
                ("expectedWrites, storeMarker};", "expectedWrites, std::nullopt};"),
            ]
        if args.forward_actor_mutants:
            variants += [
                (" ||\n            !_hold.MarkPossiblySubmitted()", ""),
                ("std::exchange(_awaitingAdmission, false)", "_awaitingAdmission"),
                (" && CaptureActor(*actor) == _actor", ""),
                ("!std::move(received).ConsumeForward(_identity.scope, _identity.attempt, "
                 "_actor.Evidence(_identity.attempt))",
                 "(void(received), false)"),
                ("snapshot.positions[snapshot.count] = pos;", ""),
                ("snapshot.bags[slot - INVENTORY_SLOT_BAG_START] = {guid, bag->GetBagSize()};", ""),
            ]
        if args.continuous_recovery_mutants:
            variants += [
                ("!_recoveryAdmitted || &fence != &_fence", "&fence != &_fence"),
                (" || &fence != &_fence", ""),
                (" || stamp.session != _actor.stamp.session", ""),
                ("            operation.sessionIncarnation != _actor.sessionIncarnation ||\n", ""),
                ("        _recoveryAdmitted = false;\n        auto prepared", "        auto prepared"),
                ("forwardRoot && (forwardRoot->scope != reserved->scope || forwardRoot->attempt != reserved->root)",
                 "false"),
                ("        if (forwardRoot)\n            return std::nullopt;\n        auto marker",
                 "        auto marker"),
            ]
        if args.serialized_continuation_mutants:
            variants += [
                ("CaptureSender(sender) != _sender", "(void(CaptureSender(sender)), false)"),
                (" && CaptureSender(*sender) == _sender", ""),
                ("std::as_const(*actor), std::as_const(*sender), _request)",
                 "std::as_const(*actor), std::as_const(*sender), CommandRequest{})"),
                ("auto const [liveActor, liveSender] = resolvePlayers();",
                 "auto const [liveActor, liveSender] = std::pair{actor, sender};"),
                ("        if (!current(liveActor, liveSender))\n            return false;\n", ""),
            ]
        if args.recovery_write_set_mutants:
            variants += [
                ("originalItems && std::ranges::none_of(*originalItems, [guid]",
                 "originalItems && false && std::ranges::none_of(*originalItems, [guid]"),
                ("originalItems && std::ranges::none_of(*originalItems, [guid]",
                 "originalItems && !originalItems->empty() && std::ranges::none_of(*originalItems, [guid]"),
                ("auto const originals = root ? std::optional(originalItems) : std::nullopt;",
                 "auto const originals = (void(originalItems), std::optional<std::span<uint32 const>>{});"),
            ]
        if args.forward_service_mutants:
            variants += [
                ("        if (_closed)\n            return std::nullopt;\n"
                 "        auto slot = std::ranges::find_if(_forward",
                 "        auto slot = std::ranges::find_if(_forward"),
                ("_producers == 0 && forwardDrained && standaloneDrained",
                 "_producers == 0 && (void(forwardDrained), true) && standaloneDrained"),
                ("            if (_reply)\n                Publish(*_reply, {});", ""),
                ("auto reply = std::move(_reply);", "auto reply = _reply;"),
            ]
        if args.recovery_marker_service_mutants:
            variants += [
                ("recoveryMarkersDrained && _recovery.Idle()",
                 "(void(recoveryMarkersDrained), true) && _recovery.Idle()"),
                ("        if (!result)\n            return std::nullopt;\n        if (result->status",
                 "        if (!result)\n            return Admission::Declined;\n        if (result->status"),
            ]
        if args.scheduled_save_service_mutants:
            variants += [
                ("PB59::TransactionAdmission::Work::ScheduledSave);\n        if (!admission.Admitted())",
                 "PB59::TransactionAdmission::Work::ScheduledSave);\n        if (false)"),
                ("        auto const result = _standalone.TrySubmitNativeSave(owner.GetGUID().GetRawValue(),",
                 "        owner.m_additionalSaveTimer = 0;\n"
                 "        auto const result = _standalone.TrySubmitNativeSave(owner.GetGUID().GetRawValue(),"),
                ("auto const result = _standalone.TrySubmitNativeSave(owner.GetGUID().GetRawValue(),\n"
                 "            [&](auto const& transaction) { owner.AppendAdditionalSave(transaction); });",
                 "owner.AppendAdditionalSave(CharacterDatabase.BeginTransaction());\n"
                 "        PB59::InventoryWriteSubmission const result{Admission::Tracking};"),
            ]
        for before, after in variants:
            if definitions.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            extracted.write_text(definitions.replace(before, after), encoding="utf-8")
            subprocess.run(compile_fixture, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("item instance save line "):
                raise RuntimeError(f"Expected a fixture assertion after changing {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} save variants rejected by runtime assertions")
