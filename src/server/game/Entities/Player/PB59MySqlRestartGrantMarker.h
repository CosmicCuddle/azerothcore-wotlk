#pragma once

#include "PB59GrantJournalCodec.h"
#include "PB59MySqlCustodyConnection.h"
#include "PB59MySqlRecoveryFence.h"
#include "PB59MySqlWholeInventoryCollector.h"
#include "PB59RestartGrantMarker.h"

namespace PB59::Custody
{
struct MySqlRestartGrantMarkerSettings
{
    StoreScope scope;
    ClearanceTransaction lease;
    MySqlCustodySessionSettings mysql;
    bool requirePhysicalFence = false;
};

struct MySqlRestartFenceBinding
{
    RecoveryProof::MySqlRecoveryFence& fence;
    RecoveryProof::ExecutionLease const& execution;
    RecoveryProof::MySqlRecoveryPrimary const& primary;
};

// The review source consumes the exact one-use operator approval. It receives
// values only. The transport owns MySQL and decodes the durable journal.
// LeaseAttested represents the separately verified endpoint, grant, schema
// and writer-exclusion evidence and must remain true through commit.
template<class Source>
concept MySqlRestartGrantSource = requires(Source& source, ClearanceTransaction const& transaction,
    RestartGrantMarkerRequest const& request, StoreScope const& scope)
{
    { source.LeaseAttested(transaction, scope) } noexcept -> std::same_as<bool>;
    { source.CurrentRecoveryOperator(transaction) } noexcept -> std::same_as<std::optional<std::string_view>>;
    { source.ReadAuthenticatedRestartReview(transaction, request) }
        -> std::same_as<std::optional<ReviewedRestartGrant>>;
};

namespace RestartGrantDetail
{
template<class Source, auto Attest>
class MySqlRestartGrantLease
{
public:
    [[nodiscard]] bool BindPhysicalFence(RecoveryProof::MySqlRecoveryFence& fence,
        RecoveryProof::ExecutionLease const& execution, RecoveryProof::MySqlRecoveryPrimary const& primary) noexcept
    {
        if (std::exchange(_fenceBindingAttempted, true))
            return false;
        _physicalFenceBound = execution.transaction == _settings.lease && ValidSettings(_settings.scope) &&
            (_source.*Attest)(_settings.lease, _settings.scope) && fence.Bind(_connection, execution, primary);
        return _physicalFenceBound;
    }

    [[nodiscard]] std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        if ((_settings.requirePhysicalFence || _fenceBindingAttempted) && !_physicalFenceBound)
        {
            Abandon();
            return std::nullopt;
        }
        auto const id = ValidSettings(scope) && (_source.*Attest)(_settings.lease, scope)
            ? _settings.lease.connection : 0;
        if (_connection.BeginRestartRecovery(id) && _settings.mysql.Verify(_connection) && CurrentTransaction())
            return _settings.lease;
        Abandon();
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        if (!_connection.Current() || !(_source.*Attest)(_settings.lease, _settings.scope))
            return std::nullopt;
        return _settings.lease;
    }

    [[nodiscard]] MYSQL* BorrowLockedPrimary(ClearanceTransaction const& transaction) noexcept
    {
        return _storeLocked && CurrentTransaction() == transaction ? _connection.Borrow() : nullptr;
    }

    [[nodiscard]] std::optional<CommittedGrantSelection> ReadLockedGrantSelection(
        ClearanceTransaction const& transaction, StoreScope const& scope, Attempt root)
    {
        if (!BorrowLockedPrimary(transaction) || scope != _settings.scope || !root.generation || !root.ordinal)
            return std::nullopt;
        auto const journal = ReadJournal(transaction, scope, root);
        if (!journal)
            return std::nullopt;
        if (GrantJournalCodec::Digest(scope, root, journal->sealAllocator, journal->members,
                journal->format, journal->planSerial) != journal->digest)
            return std::nullopt;
        Recovery::InventoryReadbackRows rows;
        rows.links.reserve(journal->members.size());
        rows.instances.reserve(journal->members.size());
        for (auto const& member : journal->members)
        {
            auto row = GrantJournalCodec::Decode(member.payload);
            if (!row || row->item != member.item)
                return std::nullopt;
            rows.links.push_back({row->owner, row->bag, row->slot, row->item});
            rows.instances.push_back({row->item, row->entry, row->owner, row->creator, row->giftCreator,
                1, row->duration, std::move(row->charges), row->flags, std::move(row->enchantments),
                row->randomProperty, row->durability, row->playedTime, std::move(row->text)});
        }
        if (!BorrowLockedPrimary(transaction))
            return std::nullopt;
        return CommittedGrantSelection{scope, root, journal->sealAllocator, journal->digest,
            std::move(rows), journal->planSerial};
    }

    [[nodiscard]] std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys) noexcept
    {
        return ReadLockedMySqlInventory(*this, transaction, owner, keys, _settings.mysql.charactersSchema);
    }

    void Abandon() noexcept { _connection.Close(); }

protected:
    MySqlRestartGrantLease(MySqlCustodyConnection::Connection connection, MySqlRestartGrantMarkerSettings settings,
        Source& source) noexcept
        : _connection(std::move(connection)), _settings(std::move(settings)), _source(source) {}

    [[nodiscard]] std::optional<std::uint64_t> ReadProofInteger(ClearanceTransaction const& transaction,
        std::string_view sql, std::span<ClearanceParameter const> parameters, std::string_view extraRead) noexcept
    {
        constexpr std::array allowed{GrantStatement::LockRoot, GrantStatement::LockOriginalAt,
            GrantStatement::CountOriginals, GrantStatement::CountActiveOriginals, GrantStatement::IsActiveOriginal,
            GrantStatement::LockSet, GrantStatement::CountCandidates, GrantStatement::LockCandidateAt,
            ClearanceStatement::CountChildren};
        bool const lockStore = sql == Statement::LockStore;
        if (CurrentTransaction() != transaction || lockStore == _storeLocked ||
            (!lockStore && sql != extraRead && std::ranges::find(allowed, sql) == allowed.end()))
            return Refuse();

        auto const value = _connection.Read(sql, parameters);
        if (!value || CurrentTransaction() != transaction)
            return Refuse();
        if (lockStore)
            _storeLocked = *value != 0;
        return value;
    }

    template<class Authorized>
    [[nodiscard]] bool CommitLocked(ClearanceTransaction const& transaction, Authorized const& authorized) noexcept
    {
        if (BorrowLockedPrimary(transaction) && _settings.mysql.Verify(_connection) &&
            CurrentTransaction() == transaction && authorized())
            return _connection.Commit();
        Abandon();
        return false;
    }

    template<std::size_t N>
    [[nodiscard]] static bool CopyBlob(Recovery::ReadbackWire::Cell const& cell,
        std::array<std::uint8_t, N>& output) noexcept
    {
        if (!cell || cell->size() != N)
            return false;
        std::ranges::copy(*cell, output.begin());
        return std::ranges::any_of(output, [](auto byte) { return byte != 0; });
    }

    [[nodiscard]] std::nullopt_t Refuse() noexcept
    {
        _connection.Invalidate();
        return std::nullopt;
    }

    MySqlCustodyConnection _connection;
    MySqlRestartGrantMarkerSettings const _settings;
    Source& _source;

private:
    [[nodiscard]] bool ValidSettings(StoreScope const& scope) const noexcept
    {
        return scope == _settings.scope && scope.Valid() && _settings.lease.Valid() && _settings.mysql.Valid();
    }

    [[nodiscard]] std::optional<LockedGrantJournal> ReadJournal(ClearanceTransaction const& transaction,
        StoreScope const& scope, Attempt root)
    {
        using namespace InventoryCollector;
        constexpr std::string_view predicate =
            "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ?";
        constexpr std::array headerColumns{QueryColumn{"restore_epoch", 16}, QueryColumn{"allocator_incarnation", 16},
            QueryColumn{"selection_digest", 32}, QueryColumn{"format_version", 5}, QueryColumn{"selected_count", 4}};
        constexpr std::array memberColumns{QueryColumn{"position", 4}, QueryColumn{"item_guid", 10},
            QueryColumn{"payload", GrantJournalMaximumPayload}};
        MySqlReader<MySqlRestartGrantLease> reader(*this, transaction);
        std::array<std::uint64_t, 5> parameters{scope.installation, scope.realm, root.generation, root.ordinal, 2};
        auto header = reader.Query(Select(headerColumns, "pb59_custody_grant_write_set", predicate, {}),
            headerColumns, parameters, 1);
        if (!header || header->size() != 1)
            return std::nullopt;
        auto const cells = Views<5>(header->front());
        LockedGrantJournal journal{scope, root, {}, {}, {}};
        RestoreEpoch storedEpoch{};
        std::uint32_t count = 0;
        if (!CopyBlob(cells[0], storedEpoch) || storedEpoch != scope.epoch ||
            !CopyBlob(cells[1], journal.sealAllocator) || !CopyBlob(cells[2], journal.digest) ||
            !Integer(cells[3], journal.format) ||
            (journal.format != LegacyGrantJournalFormat && journal.format != GrantJournalFormat) ||
            !Integer(cells[4], count) || !count || count > MaximumGrantCandidates)
            return std::nullopt;

        if (journal.format == GrantJournalFormat)
        {
            constexpr std::string_view lockPlan =
                "SELECT plan_serial FROM pb59_custody_grant_write_set WHERE installation_id = ? AND realm_id = ? "
                "AND generation = ? AND ordinal = ? AND restore_epoch = ? AND format_version = ? FOR UPDATE";
            auto input = MySqlCustodyConnection::Bind(scope.installation, scope.realm, root.generation,
                root.ordinal, scope.epoch, journal.format);
            auto const plan = _connection.ReadBound(lockPlan, input);
            if (!plan || !*plan || !reader.Current())
                return std::nullopt;
            journal.planSerial = *plan;
        }

        parameters.back() = count + 1;
        auto const memberPredicate = std::string(predicate) + " ORDER BY pb59_custody_grant_write_member.`position`";
        auto members = reader.Query(Select(memberColumns, "pb59_custody_grant_write_member", memberPredicate, {}),
            memberColumns, parameters, count);
        if (!members || members->size() != count || !reader.Current())
            return std::nullopt;
        journal.members.reserve(count);
        std::uint32_t previous = 0;
        for (auto& row : *members)
        {
            auto const fields = Views<3>(row);
            std::uint32_t position = 0, item = 0;
            if (!Integer(fields[0], position) || position != journal.members.size() ||
                !Integer(fields[1], item) || item <= previous || !row[2] || row[2]->empty())
                return std::nullopt;
            previous = item;
            journal.members.push_back({item, std::move(*row[2])});
        }
        return journal;
    }

    bool _storeLocked = false;
    bool _fenceBindingAttempted = false;
    bool _physicalFenceBound = false;
};
}

template<MySqlRestartGrantSource Source>
class MySqlRestartGrantMarkerTransport final :
    public RestartGrantDetail::MySqlRestartGrantLease<Source, &Source::LeaseAttested>
{
    using Lease = RestartGrantDetail::MySqlRestartGrantLease<Source, &Source::LeaseAttested>;

public:
    MySqlRestartGrantMarkerTransport(MySqlCustodyConnection::Connection connection,
        MySqlRestartGrantMarkerSettings settings, Source& source) noexcept
        : Lease(std::move(connection), std::move(settings), source) {}

    [[nodiscard]] std::optional<std::string_view> CurrentRecoveryOperator(
        ClearanceTransaction const& transaction) noexcept
    {
        if (this->CurrentTransaction() != transaction)
            return std::nullopt;
        return this->_source.CurrentRecoveryOperator(transaction);
    }

    [[nodiscard]] std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(
        ClearanceTransaction const& transaction, RestartGrantMarkerRequest const& request)
    {
        if (!this->BorrowLockedPrimary(transaction) || request.scope != this->_settings.scope)
            return std::nullopt;
        auto review = this->_source.ReadAuthenticatedRestartReview(transaction, request);
        if (!review || CurrentRecoveryOperator(transaction) != review->binding.operatorId)
            return std::nullopt;
        _operator = review->binding.operatorId;
        return review;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& transaction,
        std::string_view sql, std::span<ClearanceParameter const> parameters) noexcept
    {
        return this->ReadProofInteger(transaction, sql, parameters, RestartGrantMarkerStatement::IsRecorded);
    }

    [[nodiscard]] std::optional<std::uint64_t> Execute(ClearanceTransaction const& transaction,
        std::string_view sql, std::span<ClearanceParameter const> parameters) noexcept
    {
        std::array<MYSQL_BIND, 9> bindings{};
        if (!this->BorrowLockedPrimary(transaction) || _inserted || sql != RestartGrantMarkerStatement::Insert ||
            parameters.size() != bindings.size())
            return this->Refuse();
        auto const* id = std::get_if<std::string_view>(&parameters.back());
        if (!id || _operator.empty() || *id != _operator || CurrentRecoveryOperator(transaction) != _operator)
            return this->Refuse();
        auto inputs = MySqlCustodyConnection::BindParameters(parameters, bindings);
        inputs.back() = MySqlCustodyConnection::Bytes(id->data(), id->size());
        if (!this->_connection.Insert(sql, inputs) || this->CurrentTransaction() != transaction)
            return this->Refuse();
        _inserted = true;
        return 1;
    }

    [[nodiscard]] bool CommitDurably(ClearanceTransaction const& transaction) noexcept
    {
        if (_inserted)
            return this->CommitLocked(transaction, [&] { return CurrentRecoveryOperator(transaction) == _operator; });
        this->Abandon();
        return false;
    }

private:
    std::string _operator;
    bool _inserted = false;
};

// Consume a dedicated, preconfigured connection. This entry point closes it on
// every outcome and has no inventory or custody-release statement.
template<MySqlRestartGrantSource Source>
[[nodiscard]] RestartGrantMarkerStatus RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection connection,
    MySqlRestartGrantMarkerSettings settings, Source& source, RestartGrantMarkerRequest request,
    std::optional<MySqlRestartFenceBinding> binding = std::nullopt) noexcept
{
    MySqlRestartGrantMarkerTransport<Source> transport(std::move(connection), std::move(settings), source);
    if (binding && !transport.BindPhysicalFence(binding->fence, binding->execution, binding->primary))
        return RestartGrantMarkerStatus::Unconfirmed;
    RestartGrantMarker marker(transport);
    return marker.Record(request);
}
}
