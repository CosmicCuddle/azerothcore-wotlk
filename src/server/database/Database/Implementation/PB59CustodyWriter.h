#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

namespace PB59::Custody
{
using RestoreEpoch = std::array<std::uint8_t, 16>;
using AllocatorIncarnation = std::array<std::uint8_t, 16>;
using Parameter = std::variant<std::uint64_t, RestoreEpoch>;

inline constexpr std::uint64_t Format = 1;
inline constexpr std::uint64_t MaximumActiveOwners = 256;
inline constexpr std::size_t MaximumMembers = 64;
inline constexpr std::size_t MaximumGrantCandidates = 1024;

struct StoreScope
{
    std::uint64_t installation = 0;
    std::uint32_t realm = 0;
    RestoreEpoch epoch{};

    bool operator==(StoreScope const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return installation && realm && realm <= 255 && std::ranges::any_of(epoch, [](auto byte) { return byte != 0; });
    }
};

struct Attempt
{
    std::uint64_t generation = 0;
    std::uint64_t ordinal = 0;

    bool operator==(Attempt const&) const = default;
};

struct ItemWriteEvidence
{
    std::uint32_t ownerGuid = 0;
    std::uint64_t ownerIncarnation = 0;
    std::uint64_t sessionIncarnation = 0;
    std::uint64_t operationTicket = 0;
    std::uint64_t stampSession = 0;
    std::uint64_t stampRevision = 0;
    std::span<std::uint32_t const> items;

    [[nodiscard]] bool Valid() const noexcept
    {
        if (!ownerGuid || !ownerIncarnation || !sessionIncarnation || !operationTicket ||
            !stampSession || !stampRevision || items.size() > MaximumMembers)
            return false;
        for (std::size_t index = 0; index < items.size(); ++index)
            if (!items[index] || std::ranges::find(items.first(index), items[index]) != items.first(index).end())
                return false;
        return true;
    }
};

struct RecoveryEvidence
{
    Attempt root;
    ItemWriteEvidence writes;
    std::uint16_t receiptSlot = 0;
    std::uint64_t receiptSerial = 0;
    std::uint64_t saveSequence = 0;

    [[nodiscard]] bool Valid() const noexcept
    {
        return root.generation && root.ordinal && receiptSlot < 256 && receiptSerial && saveSequence &&
            !writes.items.empty() && writes.Valid();
    }
};

struct GrantCaptureRequest
{
    StoreScope scope;
    Attempt root;
    ItemWriteEvidence original;
    AllocatorIncarnation allocator;
    std::span<std::uint32_t const> candidates;
};

namespace GrantStatement
{
    static_assert(MaximumGrantCandidates == 1024 && MaximumMembers == 64);
    inline constexpr std::string_view LockRoot =
        "SELECT r.ordinal FROM pb59_custody_attempt AS r INNER JOIN pb59_custody_active_owner AS a "
        "ON a.installation_id = r.installation_id AND a.realm_id = r.realm_id AND a.generation = r.generation "
        "AND a.ordinal = r.ordinal AND a.owner_guid = r.owner_guid "
        "WHERE r.installation_id = ? AND r.realm_id = ? AND r.generation = ? AND r.ordinal = ? "
        "AND r.kind = 1 AND r.cleared_at IS NULL AND r.owner_guid = ? AND r.owner_incarnation = ? "
        "AND r.session_incarnation = ? AND r.operation_ticket = ? AND r.stamp_session = ? AND r.stamp_revision = ? "
        "AND r.item_count = ? FOR UPDATE";
    inline constexpr std::string_view LockOriginalAt =
        "SELECT m.item_guid FROM pb59_custody_member AS m INNER JOIN pb59_custody_active_item AS a "
        "ON a.installation_id = m.installation_id AND a.realm_id = m.realm_id AND a.generation = m.generation "
        "AND a.ordinal = m.ordinal AND a.item_guid = m.item_guid WHERE m.installation_id = ? AND m.realm_id = ? "
        "AND m.generation = ? AND m.ordinal = ? AND m.`position` = ? FOR UPDATE";
    inline constexpr std::string_view CountOriginals =
        "SELECT COUNT(*) FROM (SELECT `position` FROM pb59_custody_member WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 65 FOR UPDATE) AS originals";
    inline constexpr std::string_view CountActiveOriginals =
        "SELECT COUNT(*) FROM (SELECT item_guid FROM pb59_custody_active_item WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 65 FOR UPDATE) AS active_originals";
    inline constexpr std::string_view IsActiveOriginal =
        "SELECT EXISTS (SELECT item_guid FROM pb59_custody_active_item WHERE installation_id = ? "
        "AND realm_id = ? AND item_guid = ? LIMIT 1 FOR UPDATE)";
    inline constexpr std::string_view InsertSet =
        "INSERT INTO pb59_custody_grant_set "
        "(installation_id, realm_id, generation, ordinal, allocator_incarnation, item_count) VALUES (?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertCandidate =
        "INSERT INTO pb59_custody_grant_candidate "
        "(installation_id, realm_id, generation, ordinal, `position`, item_guid) VALUES (?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view LockSet =
        "SELECT item_count FROM pb59_custody_grant_set WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND allocator_incarnation = ? FOR UPDATE";
    inline constexpr std::string_view CountCandidates =
        "SELECT COUNT(*) FROM (SELECT `position` FROM pb59_custody_grant_candidate WHERE installation_id = ? "
        "AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 1025 FOR UPDATE) AS candidates";
    inline constexpr std::string_view LockCandidateAt =
        "SELECT item_guid FROM pb59_custody_grant_candidate WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND `position` = ? FOR UPDATE";
}

// Read is bound to the exact installation, realm, generation and ordinal.
template<class Read>
[[nodiscard]] bool LockGrantOriginals(Read&& read, Attempt root, ItemWriteEvidence const& original) noexcept
{
    if (read(GrantStatement::LockRoot, original.ownerGuid, original.ownerIncarnation, original.sessionIncarnation,
            original.operationTicket, original.stampSession, original.stampRevision, original.items.size())
            != root.ordinal ||
        read(GrantStatement::CountOriginals) != original.items.size() ||
        read(GrantStatement::CountActiveOriginals) != original.items.size())
        return false;

    for (std::size_t index = 0; index < original.items.size(); ++index)
        if (read(GrantStatement::LockOriginalAt, index) != original.items[index])
            return false;
    return true;
}

namespace Statement
{
    inline constexpr std::string_view LockStore =
        "SELECT last_generation FROM pb59_custody_store WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ? FOR UPDATE";
    inline constexpr std::string_view AdvanceGeneration =
        "UPDATE pb59_custody_store SET last_generation = ? WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ? AND last_generation = ?";
    inline constexpr std::string_view LockPriorCustody =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_active_owner "
        "WHERE installation_id = ? AND realm_id = ? LIMIT 1 FOR SHARE) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_active_item "
        "WHERE installation_id = ? AND realm_id = ? LIMIT 1 FOR SHARE) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt "
        "WHERE installation_id = ? AND realm_id = ? AND kind = 1 AND cleared_at IS NULL LIMIT 1 FOR SHARE) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt AS c WHERE c.installation_id = ? AND c.realm_id = ? "
        "AND c.kind = 2 AND NOT EXISTS (SELECT 1 FROM pb59_custody_attempt AS r "
        "WHERE r.installation_id = c.installation_id AND r.realm_id = c.realm_id AND r.generation = c.root_generation "
        "AND r.ordinal = c.root_ordinal AND r.kind = 1 AND r.cleared_at IS NOT NULL "
        "AND r.owner_guid = c.owner_guid AND r.owner_incarnation = c.owner_incarnation "
        "AND r.session_incarnation = c.session_incarnation FOR SHARE) LIMIT 1 FOR SHARE)";
    inline constexpr std::string_view CountActive =
        "SELECT COUNT(*) FROM (SELECT owner_guid FROM pb59_custody_active_owner "
        "WHERE installation_id = ? AND realm_id = ? ORDER BY owner_guid LIMIT 256 FOR SHARE) AS active_custody";
    inline constexpr std::string_view InsertForward =
        "INSERT INTO pb59_custody_attempt "
        "(installation_id, realm_id, generation, ordinal, kind, owner_guid, owner_incarnation, session_incarnation, "
        "operation_ticket, stamp_session, stamp_revision, item_count) VALUES (?, ?, ?, ?, 1, ?, ?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view LockRoot =
        "SELECT r.ordinal FROM pb59_custody_attempt AS r INNER JOIN pb59_custody_active_owner AS a "
        "ON a.installation_id = r.installation_id AND a.realm_id = r.realm_id AND a.generation = r.generation "
        "AND a.ordinal = r.ordinal AND a.owner_guid = r.owner_guid "
        "WHERE r.installation_id = ? AND r.realm_id = ? AND r.generation = ? AND r.ordinal = ? "
        "AND r.kind = 1 AND r.cleared_at IS NULL AND r.owner_guid = ? AND r.owner_incarnation = ? "
        "AND r.session_incarnation = ? FOR SHARE";
    inline constexpr std::string_view InsertRecovery =
        "INSERT INTO pb59_custody_attempt "
        "(installation_id, realm_id, generation, ordinal, kind, root_generation, root_ordinal, owner_guid, "
        "owner_incarnation, session_incarnation, operation_ticket, stamp_session, stamp_revision, receipt_slot, "
        "receipt_serial, save_sequence, item_count) VALUES (?, ?, ?, ?, 2, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertOwner =
        "INSERT INTO pb59_custody_active_owner (installation_id, realm_id, owner_guid, generation, ordinal) "
        "VALUES (?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertMember =
        "INSERT INTO pb59_custody_member (installation_id, realm_id, generation, ordinal, position, item_guid) "
        "VALUES (?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertItem =
        "INSERT INTO pb59_custody_active_item (installation_id, realm_id, item_guid, generation, ordinal) "
        "VALUES (?, ?, ?, ?, ?)";
    inline constexpr std::string_view LockRootMember =
        "SELECT 1 FROM pb59_custody_member AS m INNER JOIN pb59_custody_active_item AS a "
        "ON a.installation_id = m.installation_id AND a.realm_id = m.realm_id AND a.generation = m.generation "
        "AND a.ordinal = m.ordinal AND a.item_guid = m.item_guid "
        "WHERE m.installation_id = ? AND m.realm_id = ? AND m.generation = ? AND m.ordinal = ? "
        "AND m.item_guid = ? FOR SHARE";
}

// The caller must establish exclusive read-only boot admission before allocating
// a writer and retain it for the session lifetime. Use one serialized connection
// on the verified primary. Reads must require a complete, single unsigned value.
// CommitDurably must verify continuity and durability on that same connection.
// Abandon closes it without retry, reconnect or an extra transaction command.
template<class Session>
concept MarkerSession = requires(Session& session, std::string_view sql, std::span<Parameter const> params)
{
    { session.BeginAttested() } noexcept -> std::same_as<bool>;
    { session.ReadInteger(sql, params) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.Execute(sql, params) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.CommitDurably() } noexcept -> std::same_as<bool>;
    { session.Abandon() } noexcept -> std::same_as<void>;
};

// The grant writer and GUID allocator share the same serialized owner
// authority. BeginGrantCapture attests the base store and both InnoDB
// grant tables, their keys and durable commit on the authoritative primary.
// CurrentAllocator returns the native allocator incarnation while this
// authority is held, including across the commit acknowledgement.
template<class Session>
concept GrantMarkerSession = MarkerSession<Session> && requires(Session& session)
{
    { session.BeginGrantCapture() } noexcept -> std::same_as<bool>;
    { session.CurrentAllocator() } noexcept -> std::same_as<std::optional<AllocatorIncarnation>>;
};

enum class WriteStatus { Refused, Unconfirmed, InsertedDurably };

// Valid only for allocations made without write-capable callbacks. A native
// producer must claim its item under the same serialized owner admission
// before exposing the allocation to callbacks, inventory or persistence.
class GrantSealReceipt final
{
    [[nodiscard]] static auto Identity(ItemWriteEvidence const& evidence) noexcept
    {
        return std::tie(evidence.ownerGuid, evidence.ownerIncarnation, evidence.sessionIncarnation,
            evidence.operationTicket, evidence.stampSession, evidence.stampRevision);
    }

public:
    GrantSealReceipt(GrantSealReceipt const&) = delete;
    GrantSealReceipt& operator=(GrantSealReceipt const&) = delete;
    GrantSealReceipt& operator=(GrantSealReceipt&&) = delete;
    GrantSealReceipt(GrantSealReceipt&& other) noexcept
        : _scope(other._scope), _root(other._root), _allocator(other._allocator), _owner(other._owner),
          _originals(other._originals), _candidates(other._candidates), _claimed(other._claimed),
          _originalCount(other._originalCount), _candidateCount(other._candidateCount),
          _live(std::exchange(other._live, false)) {}

    [[nodiscard]] bool MatchesSealedItems(std::span<std::uint32_t const> items) const noexcept
    {
        return _live && std::ranges::equal(Candidates(), items);
    }

    [[nodiscard]] bool Claim(StoreScope const& scope, Attempt root, AllocatorIncarnation const& allocator,
        ItemWriteEvidence const& original, std::uint32_t item) noexcept
    {
        if (!_live || _scope != scope || _root != root || _allocator != allocator ||
            Identity(_owner) != Identity(original) || !std::ranges::equal(Original().items, original.items))
            return false;

        auto const candidates = Candidates();
        auto const found = std::ranges::find(candidates, item);
        if (found == candidates.end())
            return false;
        auto const index = static_cast<std::size_t>(found - candidates.begin());
        if (_claimed[index])
            return false;
        _claimed[index] = true;
        return true;
    }

private:
    template<MarkerSession>
    friend class Writer;

    explicit GrantSealReceipt(GrantCaptureRequest request) noexcept
        : _scope(request.scope), _root(request.root), _allocator(request.allocator), _owner(request.original),
          _originalCount(request.original.items.size()), _candidateCount(request.candidates.size())
    {
        std::ranges::copy(request.original.items, _originals.begin());
        _owner.items = {};
        std::ranges::copy(request.candidates, _candidates.begin());
        std::ranges::sort(std::span(_candidates).first(_candidateCount));
    }

    [[nodiscard]] ItemWriteEvidence Original() const noexcept
    {
        auto original = _owner;
        original.items = std::span(_originals).first(_originalCount);
        return original;
    }

    [[nodiscard]] std::span<std::uint32_t const> Candidates() const noexcept
    {
        return std::span(_candidates).first(_candidateCount);
    }

    StoreScope _scope;
    Attempt _root;
    AllocatorIncarnation _allocator;
    ItemWriteEvidence _owner;
    std::array<std::uint32_t, MaximumMembers> _originals{};
    std::array<std::uint32_t, MaximumGrantCandidates> _candidates{};
    std::bitset<MaximumGrantCandidates> _claimed;
    std::size_t _originalCount, _candidateCount;
    bool _live = true;
};

struct GrantSealResult
{
    WriteStatus status = WriteStatus::Refused;
    std::optional<GrantSealReceipt> receipt;
};

// A receipt grants only the exact acknowledged attempt. The caller must
// still hold serialized owner authority and revalidate the current action.
class AdmissionReceipt final
{
public:
    AdmissionReceipt(AdmissionReceipt const&) = delete;
    AdmissionReceipt& operator=(AdmissionReceipt const&) = delete;
    AdmissionReceipt& operator=(AdmissionReceipt&&) = delete;

    AdmissionReceipt(AdmissionReceipt&& other) noexcept
        : _kind(other._kind), _scope(other._scope), _attempt(other._attempt), _evidence(other._evidence),
        _items(other._items),
        _count(other._count), _fresh(std::exchange(other._fresh, false)) {}

    [[nodiscard]] bool ConsumeForward(StoreScope const& scope, Attempt attempt, ItemWriteEvidence const& writes) &&
        noexcept
    {
        return Consume(Kind::Forward, scope, attempt, RecoveryEvidence{{}, writes});
    }

    [[nodiscard]] bool ConsumeRecovery(StoreScope const& scope, Attempt attempt, RecoveryEvidence const& evidence) &&
        noexcept
    {
        return Consume(Kind::Recovery, scope, attempt, evidence);
    }

private:
    enum class Kind { Forward, Recovery };

    template<MarkerSession Session>
    friend class Writer;

    AdmissionReceipt(Kind kind, StoreScope scope, Attempt attempt, RecoveryEvidence evidence) noexcept
        : _kind(kind), _scope(scope), _attempt(attempt), _evidence(evidence), _count(evidence.writes.items.size())
    {
        std::ranges::copy(evidence.writes.items, _items.begin());
        _evidence.writes.items = {};
    }

    [[nodiscard]] RecoveryEvidence Evidence() const noexcept
    {
        auto view = _evidence;
        view.writes.items = std::span(_items).first(_count);
        return view;
    }

    [[nodiscard]] bool Consume(Kind kind, StoreScope const& scope, Attempt attempt,
        RecoveryEvidence const& evidence) noexcept
    {
        if (!std::exchange(_fresh, false) || _kind != kind || (kind == Kind::Recovery && !evidence.Valid()))
            return false;
        auto const bound = Evidence();
        auto const& stored = bound.writes;
        auto const& current = evidence.writes;
        return _scope == scope && _attempt == attempt &&
            bound.root == evidence.root && bound.receiptSlot == evidence.receiptSlot &&
            bound.receiptSerial == evidence.receiptSerial && bound.saveSequence == evidence.saveSequence &&
            stored.ownerGuid == current.ownerGuid && stored.ownerIncarnation == current.ownerIncarnation &&
            stored.sessionIncarnation == current.sessionIncarnation &&
            stored.operationTicket == current.operationTicket && stored.stampSession == current.stampSession &&
            stored.stampRevision == current.stampRevision && std::ranges::equal(stored.items, current.items);
    }

    Kind const _kind;
    StoreScope const _scope;
    Attempt const _attempt;
    RecoveryEvidence _evidence;
    std::array<std::uint32_t, MaximumMembers> _items{};
    std::size_t const _count;
    bool _fresh = true;
};

struct WriteResult
{
    WriteStatus status = WriteStatus::Refused;
    Attempt attempt{};
    std::optional<AdmissionReceipt> admission = std::nullopt;
};

enum class ReservationKind { Forward, Recovery };

// Reserve identity before the native holder describes and retains custody.
// This capability starts no I/O and grants no authority to dispatch an item write.
template<ReservationKind Kind>
class MarkerReservation final
{
public:
    struct Description
    {
        StoreScope scope;
        Attempt root;
        Attempt attempt;
    };

    MarkerReservation(MarkerReservation const&) = delete;
    MarkerReservation& operator=(MarkerReservation const&) = delete;
    MarkerReservation& operator=(MarkerReservation&&) = delete;

    MarkerReservation(MarkerReservation&& other) noexcept
        : _scope(other._scope), _root(other._root), _attempt(other._attempt),
        _fresh(std::exchange(other._fresh, false)) {}

    [[nodiscard]] std::optional<Attempt> ReservedAttempt() const noexcept
    {
        return _fresh ? std::optional(_attempt) : std::nullopt;
    }

    [[nodiscard]] std::optional<Description> Describe() const noexcept
    {
        if (!_fresh)
            return std::nullopt;
        return Description{_scope, _root, _attempt};
    }

private:
    template<MarkerSession Session>
    friend class Writer;

    MarkerReservation(StoreScope scope, Attempt root, Attempt attempt) noexcept
        : _scope(scope), _root(root), _attempt(attempt) {}

    StoreScope const _scope;
    Attempt const _root;
    Attempt const _attempt;
    bool _fresh = true;
};

using ForwardReservation = MarkerReservation<ReservationKind::Forward>;
using RecoveryReservation = MarkerReservation<ReservationKind::Recovery>;

template<MarkerSession Session>
class Writer final
{
public:
    Writer(Session& session, StoreScope scope) noexcept : _session(session), _scope(scope) {}
    Writer(Writer const&) = delete;
    Writer& operator=(Writer const&) = delete;

    [[nodiscard]] GrantSealResult SealGrants(GrantCaptureRequest const& request) noexcept
        requires GrantMarkerSession<Session>
    {
        auto const root = request.root;
        if (!_generation || request.scope != _scope || root.generation != _generation ||
            !root.ordinal || root.ordinal > _ordinal || !request.original.Valid() ||
            request.candidates.size() > MaximumGrantCandidates ||
            std::ranges::none_of(request.allocator, [](auto byte) { return byte != 0; }) ||
            _session.CurrentAllocator() != request.allocator)
            return {};

        GrantSealReceipt receipt(request);
        auto const original = receipt.Original();
        auto const candidates = receipt.Candidates();
        if ((!candidates.empty() && candidates.front() == 0) ||
            std::ranges::adjacent_find(candidates) != candidates.end() ||
            std::ranges::any_of(candidates, [&](auto item)
            {
                return std::ranges::find(original.items, item) != original.items.end();
            }))
            return {};

        GrantSealResult unconfirmed{WriteStatus::Unconfirmed, {}};
        Transaction transaction(*this);
        if (!_session.BeginGrantCapture() || LockGeneration() != root.generation)
            return unconfirmed;

        if (!LockGrantOriginal(root, original))
            return unconfirmed;

        for (auto item : candidates)
            if (ReadInteger(GrantStatement::IsActiveOriginal, _scope.installation, _scope.realm, item) != 0)
                return unconfirmed;

        if (!ExecuteOne(GrantStatement::InsertSet, _scope.installation, _scope.realm, root.generation, root.ordinal,
                receipt._allocator, candidates.size()))
            return unconfirmed;

        for (std::size_t position = 0; position < candidates.size(); ++position)
            if (!ExecuteOne(GrantStatement::InsertCandidate, _scope.installation, _scope.realm, root.generation,
                    root.ordinal, position, candidates[position]))
                return unconfirmed;

        if (_session.CurrentAllocator() != receipt._allocator)
            return unconfirmed;
        if (!transaction.Commit())
            return unconfirmed;

        if (_session.CurrentAllocator() != receipt._allocator)
        {
            _generation = 0;
            _session.Abandon();
            return unconfirmed;
        }
        return {WriteStatus::InsertedDurably, std::move(receipt)};
    }

    [[nodiscard]] std::optional<std::uint64_t> AllocateGeneration() noexcept
    {
        if (_allocationAttempted || !_scope.Valid())
            return std::nullopt;
        _allocationAttempted = true;
        Transaction transaction(*this);
        if (!_session.BeginAttested())
            return std::nullopt;
        auto const previous = LockGeneration();
        if (!previous || *previous == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        if (ReadInteger(Statement::LockPriorCustody, _scope.installation, _scope.realm, _scope.installation,
                _scope.realm, _scope.installation, _scope.realm, _scope.installation, _scope.realm) != 0)
            return std::nullopt;
        std::uint64_t const next = *previous + 1;
        if (!ExecuteOne(Statement::AdvanceGeneration, next, _scope.installation, _scope.realm, Format,
                _scope.epoch, *previous) || !transaction.Commit())
            return std::nullopt;
        _generation = next;
        return next;
    }

    [[nodiscard]] std::optional<ForwardReservation> ReserveForwardAttempt() noexcept
    {
        if (!_generation || _ordinal == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        return ForwardReservation(_scope, {}, {_generation, ++_ordinal});
    }

    [[nodiscard]] WriteResult InsertForward(ForwardReservation&& reservation, ItemWriteEvidence const& evidence)
        noexcept
    {
        if (!Spend(reservation) || !evidence.Valid())
            return {};
        Attempt const attempt = reservation._attempt;
        AdmissionReceipt receipt(AdmissionReceipt::Kind::Forward, _scope, attempt, {{}, evidence});
        auto const writes = receipt.Evidence().writes;
        WriteResult unconfirmed{WriteStatus::Unconfirmed, attempt};
        Transaction transaction(*this);
        if (!_session.BeginAttested() || LockGeneration() != attempt.generation)
            return unconfirmed;
        std::array const scope{Parameter(_scope.installation), Parameter(_scope.realm)};
        auto const active = _session.ReadInteger(Statement::CountActive, scope);
        if (!active || *active >= MaximumActiveOwners)
            return unconfirmed;

        if (!ExecuteOne(Statement::InsertForward, _scope.installation, _scope.realm, attempt.generation,
                attempt.ordinal, writes.ownerGuid, writes.ownerIncarnation, writes.sessionIncarnation,
                writes.operationTicket, writes.stampSession, writes.stampRevision, writes.items.size()) ||
            !ExecuteOne(Statement::InsertOwner, _scope.installation, _scope.realm, writes.ownerGuid,
                attempt.generation, attempt.ordinal) ||
            !InsertMembers(attempt, attempt, writes.items))
            return unconfirmed;
        if (!transaction.Commit())
            return unconfirmed;
        return {WriteStatus::InsertedDurably, attempt, std::move(receipt)};
    }

    [[nodiscard]] std::optional<RecoveryReservation> ReserveRecoveryAttempt(Attempt root) noexcept
    {
        if (!_generation || root.generation != _generation || !root.ordinal || root.ordinal > _ordinal ||
            _ordinal == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        return RecoveryReservation(_scope, root, {_generation, ++_ordinal});
    }

    [[nodiscard]] WriteResult InsertRecovery(RecoveryReservation&& reservation, RecoveryEvidence const& evidence)
        noexcept
    {
        if (!Spend(reservation) || reservation._root != evidence.root ||
            !evidence.Valid())
            return {};
        Attempt const attempt = reservation._attempt;
        AdmissionReceipt receipt(AdmissionReceipt::Kind::Recovery, _scope, attempt, evidence);
        auto const bound = receipt.Evidence();
        auto const& root = bound.root;
        auto const& writes = bound.writes;
        WriteResult unconfirmed{WriteStatus::Unconfirmed, attempt};
        Transaction transaction(*this);
        if (!_session.BeginAttested() || LockGeneration() != attempt.generation)
            return unconfirmed;
        if (ReadInteger(Statement::LockRoot, _scope.installation, _scope.realm, root.generation, root.ordinal,
                writes.ownerGuid, writes.ownerIncarnation, writes.sessionIncarnation) != root.ordinal)
            return unconfirmed;
        if (!ExecuteOne(Statement::InsertRecovery, _scope.installation, _scope.realm, attempt.generation,
                attempt.ordinal, root.generation, root.ordinal, writes.ownerGuid, writes.ownerIncarnation,
                writes.sessionIncarnation,
                writes.operationTicket, writes.stampSession, writes.stampRevision, bound.receiptSlot,
                bound.receiptSerial, bound.saveSequence, writes.items.size()) ||
            !InsertMembers(attempt, root, writes.items))
            return unconfirmed;
        if (!transaction.Commit())
            return unconfirmed;
        return {WriteStatus::InsertedDurably, attempt, std::move(receipt)};
    }

private:
    [[nodiscard]] bool LockGrantOriginal(Attempt root, ItemWriteEvidence const& original) noexcept
    {
        auto read = [&](std::string_view sql, auto const&... tail)
        {
            return ReadInteger(sql, _scope.installation, _scope.realm, root.generation, root.ordinal, tail...);
        };
        return LockGrantOriginals(read, root, original);
    }

    template<ReservationKind Kind>
    [[nodiscard]] bool Spend(MarkerReservation<Kind>& reservation) noexcept
    {
        return std::exchange(reservation._fresh, false) && reservation._scope == _scope &&
            _generation && reservation._attempt.generation == _generation;
    }

    class Transaction final
    {
    public:
        explicit Transaction(Writer& writer) noexcept : _writer(writer) {}
        Transaction(Transaction const&) = delete;
        Transaction& operator=(Transaction const&) = delete;
        ~Transaction()
        {
            if (!_committed)
            {
                _writer._generation = 0;
                _writer._session.Abandon();
            }
        }

        [[nodiscard]] bool Commit() noexcept
        {
            _committed = _writer._session.CommitDurably();
            return _committed;
        }

    private:
        Writer& _writer;
        bool _committed = false;
    };

    [[nodiscard]] std::optional<std::uint64_t> LockGeneration() noexcept
    {
        return ReadInteger(Statement::LockStore, _scope.installation, _scope.realm, Format, _scope.epoch);
    }

    template<class... Args>
    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(std::string_view sql, Args const&... args) noexcept
    {
        std::array const params{Parameter(args)...};
        return _session.ReadInteger(sql, params);
    }

    [[nodiscard]] bool InsertMembers(Attempt attempt, Attempt root, std::span<std::uint32_t const> items) noexcept
    {
        for (std::size_t index = 0; index < items.size(); ++index)
        {
            std::uint32_t const item = items[index];
            if (attempt != root && ReadInteger(Statement::LockRootMember, _scope.installation, _scope.realm,
                    root.generation, root.ordinal, item) != 1)
                return false;
            if (!ExecuteOne(Statement::InsertMember, _scope.installation, _scope.realm, attempt.generation,
                    attempt.ordinal, index, item))
                return false;
            if (attempt == root && !ExecuteOne(Statement::InsertItem, _scope.installation, _scope.realm, item,
                    root.generation, root.ordinal))
                return false;
        }
        return true;
    }

    template<class... Args>
    [[nodiscard]] bool ExecuteOne(std::string_view sql, Args const&... args) noexcept
    {
        std::array const params{Parameter(args)...};
        return _session.Execute(sql, params) == 1;
    }

    Session& _session;
    StoreScope const _scope;
    std::uint64_t _generation = 0;
    std::uint64_t _ordinal = 0;
    bool _allocationAttempted = false;
};
}
