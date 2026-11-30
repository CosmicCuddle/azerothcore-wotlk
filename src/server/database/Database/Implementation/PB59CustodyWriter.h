#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace PB59::Custody
{
using RestoreEpoch = std::array<std::uint8_t, 16>;
using Parameter = std::variant<std::uint64_t, RestoreEpoch>;

inline constexpr std::uint64_t Format = 1;
inline constexpr std::uint64_t MaximumActiveOwners = 256;
inline constexpr std::size_t MaximumMembers = 64;

struct StoreScope
{
    std::uint64_t installation = 0;
    std::uint32_t realm = 0;
    RestoreEpoch epoch{};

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

struct ForwardEvidence
{
    std::uint32_t ownerGuid = 0;
    std::uint64_t ownerIncarnation = 0;
    std::uint64_t sessionIncarnation = 0;
    std::uint64_t operationTicket = 0;
    std::uint64_t stampSession = 0;
    std::uint64_t stampRevision = 0;
    std::span<std::uint32_t const> originals;

    [[nodiscard]] bool Valid() const noexcept
    {
        if (!ownerGuid || !ownerIncarnation || !sessionIncarnation || !operationTicket ||
            !stampSession || !stampRevision || originals.size() > MaximumMembers)
            return false;
        for (std::size_t index = 0; index < originals.size(); ++index)
            if (!originals[index] || std::ranges::find(originals.first(index), originals[index]) !=
                originals.first(index).end())
                return false;
        return true;
    }
};

enum class WriteStatus { Refused, Unconfirmed, InsertedDurably };

struct WriteResult
{
    WriteStatus status = WriteStatus::Refused;
    Attempt attempt{};
};

namespace Statement
{
    inline constexpr std::string_view LockStore =
        "SELECT last_generation FROM pb59_custody_store WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ? FOR UPDATE";
    inline constexpr std::string_view AdvanceGeneration =
        "UPDATE pb59_custody_store SET last_generation = ? WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ? AND last_generation = ?";
    inline constexpr std::string_view CountActive =
        "SELECT COUNT(*) FROM (SELECT owner_guid FROM pb59_custody_active_owner "
        "WHERE installation_id = ? AND realm_id = ? ORDER BY owner_guid LIMIT 256) AS active_custody";
    inline constexpr std::string_view InsertForward =
        "INSERT INTO pb59_custody_attempt "
        "(installation_id, realm_id, generation, ordinal, kind, owner_guid, owner_incarnation, session_incarnation, "
        "operation_ticket, stamp_session, stamp_revision, item_count) VALUES (?, ?, ?, ?, 1, ?, ?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertOwner =
        "INSERT INTO pb59_custody_active_owner (installation_id, realm_id, owner_guid, generation, ordinal) "
        "VALUES (?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertMember =
        "INSERT INTO pb59_custody_member (installation_id, realm_id, generation, ordinal, position, item_guid) "
        "VALUES (?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertItem =
        "INSERT INTO pb59_custody_active_item (installation_id, realm_id, item_guid, generation, ordinal) "
        "VALUES (?, ?, ?, ?, ?)";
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

template<MarkerSession Session>
class Writer final
{
public:
    Writer(Session& session, StoreScope scope) noexcept : _session(session), _scope(scope) {}
    Writer(Writer const&) = delete;
    Writer& operator=(Writer const&) = delete;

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
        std::uint64_t const next = *previous + 1;
        if (!ExecuteOne(Statement::AdvanceGeneration, next, _scope.installation, _scope.realm, Format,
                _scope.epoch, *previous) || !transaction.Commit())
            return std::nullopt;
        _generation = next;
        return next;
    }

    [[nodiscard]] WriteResult InsertForward(ForwardEvidence const& evidence) noexcept
    {
        if (!_generation || _ordinal == std::numeric_limits<std::uint64_t>::max() || !evidence.Valid())
            return {};
        Attempt const attempt{_generation, ++_ordinal};
        WriteResult const unconfirmed{WriteStatus::Unconfirmed, attempt};
        Transaction transaction(*this);
        if (!_session.BeginAttested() || LockGeneration() != attempt.generation)
            return unconfirmed;
        std::array const scope{Parameter(_scope.installation), Parameter(_scope.realm)};
        auto const active = _session.ReadInteger(Statement::CountActive, scope);
        if (!active || *active >= MaximumActiveOwners)
            return unconfirmed;

        if (!ExecuteOne(Statement::InsertForward, _scope.installation, _scope.realm, attempt.generation,
                attempt.ordinal, evidence.ownerGuid, evidence.ownerIncarnation, evidence.sessionIncarnation,
                evidence.operationTicket, evidence.stampSession, evidence.stampRevision, evidence.originals.size()) ||
            !ExecuteOne(Statement::InsertOwner, _scope.installation, _scope.realm, evidence.ownerGuid,
                attempt.generation, attempt.ordinal))
            return unconfirmed;
        for (std::size_t index = 0; index < evidence.originals.size(); ++index)
        {
            std::uint32_t const item = evidence.originals[index];
            if (!ExecuteOne(Statement::InsertMember, _scope.installation, _scope.realm, attempt.generation,
                    attempt.ordinal, index, item) ||
                !ExecuteOne(Statement::InsertItem, _scope.installation, _scope.realm, item,
                    attempt.generation, attempt.ordinal))
                return unconfirmed;
        }
        return transaction.Commit() ? WriteResult{WriteStatus::InsertedDurably, attempt} : unconfirmed;
    }

private:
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
        std::array const params{Parameter(_scope.installation), Parameter(_scope.realm),
            Parameter(Format), Parameter(_scope.epoch)};
        return _session.ReadInteger(Statement::LockStore, params);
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
