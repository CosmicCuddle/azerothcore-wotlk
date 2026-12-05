#pragma once

#include "PB59CustodyWriter.h"

namespace PB59::Custody
{
using ClearanceDigest = std::array<std::uint8_t, 32>;
using ClearanceParameter = std::variant<std::uint64_t, RestoreEpoch, std::string_view, ClearanceDigest>;

enum class Resolution : std::uint8_t { VerifiedUnchanged = 1, VerifiedRecovered = 2, VerifiedRestartRecovered = 3 };
enum class ClearanceStatus { Refused, Unconfirmed, ClearedDurably };

struct ClearanceRecovery
{
    Attempt attempt;
    RecoveryEvidence evidence;
};

struct ClearanceRequest
{
    StoreScope scope;
    Attempt root;
    ItemWriteEvidence original;
    std::optional<ClearanceRecovery> recovery;
    std::string_view operatorId;
    Resolution resolution;
    ClearanceDigest evidenceDigest;
};

namespace ClearanceStatement
{
    inline constexpr std::string_view LockRoot =
        "SELECT 1 FROM pb59_custody_attempt WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND kind = 1 AND owner_guid = ? AND owner_incarnation = ? "
        "AND session_incarnation = ? AND operation_ticket = ? AND stamp_session = ? AND stamp_revision = ? "
        "AND item_count = ? AND cleared_at IS NULL AND resolved_by IS NULL AND resolution_code IS NULL "
        "AND evidence_digest IS NULL FOR UPDATE";
    inline constexpr std::string_view LockActiveOwner =
        "SELECT owner_guid FROM pb59_custody_active_owner WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? FOR UPDATE";
    inline constexpr std::string_view CountChildren =
        "SELECT COUNT(*) FROM (SELECT ordinal FROM pb59_custody_attempt WHERE installation_id = ? "
        "AND realm_id = ? AND root_generation = ? AND root_ordinal = ? LIMIT 2 FOR UPDATE) AS children";
    inline constexpr std::string_view LockChild =
        "SELECT 1 FROM pb59_custody_attempt WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND kind = 2 AND owner_guid = ? AND owner_incarnation = ? "
        "AND session_incarnation = ? AND operation_ticket = ? AND stamp_session = ? AND stamp_revision = ? "
        "AND item_count = ? AND root_generation = ? AND root_ordinal = ? AND receipt_slot = ? AND receipt_serial = ? "
        "AND save_sequence = ? AND cleared_at IS NULL FOR UPDATE";
    inline constexpr std::string_view CountMembers =
        "SELECT COUNT(*) FROM (SELECT `position` FROM pb59_custody_member WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 65 FOR UPDATE) AS members";
    inline constexpr std::string_view CountActiveItems =
        "SELECT COUNT(*) FROM (SELECT item_guid FROM pb59_custody_active_item WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 65 FOR UPDATE) AS active_items";
    inline constexpr std::string_view CountActiveOwners =
        "SELECT COUNT(*) FROM (SELECT owner_guid FROM pb59_custody_active_owner WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 2 FOR UPDATE) AS active_owners";
    inline constexpr std::string_view LockRootMember =
        "SELECT m.item_guid FROM pb59_custody_member AS m INNER JOIN pb59_custody_active_item AS a "
        "ON a.installation_id = m.installation_id AND a.realm_id = m.realm_id AND a.generation = m.generation "
        "AND a.ordinal = m.ordinal AND a.item_guid = m.item_guid WHERE m.installation_id = ? AND m.realm_id = ? "
        "AND m.generation = ? AND m.ordinal = ? AND m.`position` = ? FOR UPDATE";
    inline constexpr std::string_view LockChildMember =
        "SELECT item_guid FROM pb59_custody_member WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND `position` = ? FOR UPDATE";
    inline constexpr std::string_view RecordClearance =
        "UPDATE pb59_custody_attempt SET cleared_at = CURRENT_TIMESTAMP(6), resolved_by = ?, "
        "resolution_code = ?, evidence_digest = ? WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND kind = 1 AND owner_guid = ? AND owner_incarnation = ? "
        "AND session_incarnation = ? AND cleared_at IS NULL";
    inline constexpr std::string_view ReleaseItems =
        "DELETE FROM pb59_custody_active_item WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ?";
    inline constexpr std::string_view ReleaseOwner =
        "DELETE FROM pb59_custody_active_owner WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND owner_guid = ?";

    template<class ExecuteCount>
    [[nodiscard]] bool RecordAndRelease(ClearanceRequest const& request, ExecuteCount const& execute) noexcept
    {
        auto const& scope = request.scope;
        auto const root = request.root;
        auto const& original = request.original;
        return execute(1, RecordClearance, request.operatorId, static_cast<std::uint64_t>(request.resolution),
                request.evidenceDigest, scope.installation, scope.realm, root.generation, root.ordinal,
                original.ownerGuid, original.ownerIncarnation, original.sessionIncarnation) &&
            execute(original.items.size(), ReleaseItems, scope.installation, scope.realm, root.generation, root.ordinal) &&
            execute(1, ReleaseOwner, scope.installation, scope.realm, root.generation, root.ordinal, original.ownerGuid);
    }
}

// Separate operator connection on the authoritative primary with verified
// exclusive writer exclusion through commit. VerifyWholeInventory must check
// the reviewed audit, authenticated operator and all item dispositions in the
// same transaction. A dirty-set Match or caller-supplied assertion is insufficient.
// Calls consume parameters synchronously. ReadInteger supplies one complete
// unsigned scalar; Execute supplies the exact affected count. Abandon closes
// without retry or reconnect.
template<class Session>
concept ClearanceSession = requires(Session& session, StoreScope const& scope, ClearanceRequest const& request,
    std::string_view sql, std::span<ClearanceParameter const> parameters)
{
    { session.BeginOperatorReconciliation(scope) } noexcept -> std::same_as<bool>;
    { session.ReadInteger(sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.VerifyWholeInventory(request) } noexcept -> std::same_as<bool>;
    { session.Execute(sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.CommitDurably() } noexcept -> std::same_as<bool>;
    { session.Abandon() } noexcept -> std::same_as<void>;
};

// Dormant and one-shot. An unconfirmed result leaves native custody held.
// The adapter never grants permission to run an item write or release a live fence.
template<ClearanceSession Session>
class OperatorClearance final
{
public:
    OperatorClearance(Session& session, StoreScope scope) noexcept : _session(session), _scope(scope) {}
    OperatorClearance(OperatorClearance const&) = delete;
    OperatorClearance& operator=(OperatorClearance const&) = delete;

    [[nodiscard]] ClearanceStatus Clear(ClearanceRequest request) noexcept
    {
        if (std::exchange(_attempted, true) || request.scope != _scope || !Valid(request))
            return ClearanceStatus::Refused;

        // Own the reviewed values throughout the transaction. A session cannot
        // retarget the predicates by changing the caller's buffers during I/O.
        std::array<std::uint32_t, MaximumMembers> originals{}, recovered{};
        std::array<char, 128> operatorId{};
        std::ranges::copy(request.original.items, originals.begin());
        request.original.items = std::span(originals).first(request.original.items.size());
        if (request.recovery)
        {
            auto& items = request.recovery->evidence.writes.items;
            std::ranges::copy(items, recovered.begin());
            items = std::span(recovered).first(items.size());
        }
        std::ranges::copy(request.operatorId, operatorId.begin());
        request.operatorId = std::string_view(operatorId.data(), request.operatorId.size());

        if (_session.BeginOperatorReconciliation(_scope) && LockHistory(request) &&
            _session.VerifyWholeInventory(request) && RecordAndRelease(request) && _session.CommitDurably())
            return ClearanceStatus::ClearedDurably;

        _session.Abandon();
        return ClearanceStatus::Unconfirmed;
    }

private:
    [[nodiscard]] static bool Valid(ClearanceRequest const& request) noexcept
    {
        if (!request.scope.Valid() || !request.root.generation || !request.root.ordinal || !request.original.Valid() ||
            request.operatorId.empty() || request.operatorId.size() > 128 ||
            request.operatorId.find('\0') != std::string_view::npos ||
            std::ranges::none_of(request.evidenceDigest, [](auto byte) { return byte != 0; }))
            return false;
        if (request.resolution != Resolution::VerifiedUnchanged && request.resolution != Resolution::VerifiedRecovered)
            return false;
        if (!request.recovery)
            return request.resolution == Resolution::VerifiedUnchanged;

        auto const& child = *request.recovery;
        auto const& writes = child.evidence.writes;
        auto const& original = request.original;
        return child.evidence.Valid() && child.evidence.root == request.root &&
            child.attempt.generation == request.root.generation && child.attempt.ordinal > request.root.ordinal &&
            writes.ownerGuid == original.ownerGuid && writes.ownerIncarnation == original.ownerIncarnation &&
            writes.sessionIncarnation == original.sessionIncarnation &&
            std::ranges::all_of(writes.items, [&](auto guid)
            {
                return std::ranges::find(original.items, guid) != original.items.end();
            });
    }

    template<class... Args>
    [[nodiscard]] std::optional<std::uint64_t> Read(std::string_view sql, Args const&... args) noexcept
    {
        std::array const parameters{ClearanceParameter(args)...};
        return _session.ReadInteger(sql, parameters);
    }

    template<class... Args>
    [[nodiscard]] std::optional<std::uint64_t> ReadAttempt(std::string_view sql, Attempt attempt,
        Args const&... args) noexcept
    {
        return Read(sql, _scope.installation, _scope.realm, attempt.generation, attempt.ordinal, args...);
    }

    template<class... Args>
    [[nodiscard]] bool ExecuteCount(std::uint64_t expected, std::string_view sql, Args const&... args) noexcept
    {
        std::array const parameters{ClearanceParameter(args)...};
        return _session.Execute(sql, parameters) == expected;
    }

    [[nodiscard]] bool LockMembers(Attempt attempt, std::span<std::uint32_t const> items,
        std::string_view memberQuery) noexcept
    {
        if (ReadAttempt(ClearanceStatement::CountMembers, attempt) != items.size())
            return false;
        for (std::size_t position = 0; position < items.size(); ++position)
            if (ReadAttempt(memberQuery, attempt, position) != items[position])
                return false;
        return true;
    }

    [[nodiscard]] bool LockHistory(ClearanceRequest const& request) noexcept
    {
        auto const root = request.root;
        auto const& original = request.original;
        if (Read(Statement::LockStore, _scope.installation, _scope.realm, Format, _scope.epoch) != root.generation ||
            ReadAttempt(ClearanceStatement::LockRoot, root, original.ownerGuid, original.ownerIncarnation,
                original.sessionIncarnation, original.operationTicket, original.stampSession, original.stampRevision,
                original.items.size()) != 1 ||
            ReadAttempt(ClearanceStatement::CountChildren, root) != std::uint64_t(request.recovery.has_value()))
            return false;
        if (request.recovery && !LockRecovery(*request.recovery))
            return false;

        return ReadAttempt(ClearanceStatement::LockActiveOwner, root) == original.ownerGuid &&
            ReadAttempt(ClearanceStatement::CountActiveItems, root) == original.items.size() &&
            LockMembers(root, original.items, ClearanceStatement::LockRootMember);
    }

    [[nodiscard]] bool LockRecovery(ClearanceRecovery const& child) noexcept
    {
        auto const& evidence = child.evidence;
        auto const& writes = evidence.writes;
        return ReadAttempt(ClearanceStatement::LockChild, child.attempt, writes.ownerGuid, writes.ownerIncarnation,
                writes.sessionIncarnation, writes.operationTicket, writes.stampSession, writes.stampRevision,
                writes.items.size(), evidence.root.generation, evidence.root.ordinal, evidence.receiptSlot,
                evidence.receiptSerial, evidence.saveSequence) == 1 &&
            ReadAttempt(ClearanceStatement::CountActiveOwners, child.attempt) == 0 &&
            ReadAttempt(ClearanceStatement::CountActiveItems, child.attempt) == 0 &&
            LockMembers(child.attempt, writes.items, ClearanceStatement::LockChildMember);
    }

    [[nodiscard]] bool RecordAndRelease(ClearanceRequest const& request) noexcept
    {
        return ClearanceStatement::RecordAndRelease(request,
            [this](std::uint64_t count, std::string_view sql, auto const&... args)
            {
                return ExecuteCount(count, sql, args...);
            });
    }

    Session& _session;
    StoreScope const _scope;
    bool _attempted = false;
};
}
