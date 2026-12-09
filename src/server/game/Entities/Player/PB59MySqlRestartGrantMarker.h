#pragma once

#include "PB59AuthenticatedRecoveryStatus.h"
#include "PB59DurableApprovalLedger.h"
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
};

struct MySqlRestartFenceBinding
{
    RecoveryProof::MySqlRecoveryFence& fence;
    RecoveryProof::ExecutionLease const& execution;
    RecoveryProof::MySqlRecoveryPrimary const& primary;
};

struct MySqlRestartExecutionAuthority
{
    RecoveryProof::DurableApprovalLedger const& ledger;
    RecoveryProof::PinnedEvidenceKey const& reviewKey;
    RecoveryProof::AuthorityEvidenceKeys const& evidenceKeys;
};

// The trusted record source reads the already retained, independently
// signed bundle. It cannot submit a review after opening the MySQL lease.
// The clock, operator and lease attestation remain local through commit.
template<class Source>
concept MySqlRestartEvidenceSource = requires(Source& source, RecoveryProof::GatewayRequest const& request,
    RecoveryProof::ExecutionLease const& execution)
{
    { source.ReadDurablyRetainedRestartEvidence(request, execution) }
        -> std::same_as<std::optional<RecoveryProof::SignedRestartRecoveryEvidence>>;
    { source.ExecutionTime() } noexcept -> std::same_as<std::uint64_t>;
};

template<class Source>
concept MySqlRestartGrantSource = MySqlRestartEvidenceSource<Source> &&
    requires(Source& source, ClearanceTransaction const& transaction, StoreScope const& scope)
{
    { source.LeaseAttested(transaction, scope) } noexcept -> std::same_as<bool>;
    { source.CurrentRecoveryOperator(transaction) } noexcept -> std::same_as<std::optional<std::string_view>>;
};

template<class Source>
concept MySqlRestartGrantClearanceSource = MySqlRestartEvidenceSource<Source> &&
    requires(Source& source, ClearanceTransaction const& transaction, StoreScope const& scope,
        RecoveryProof::GatewayRequest const& prior)
{
    { source.ClearanceLeaseAttested(transaction, scope) } noexcept -> std::same_as<bool>;
    { source.CurrentClearanceOperator(transaction) } noexcept -> std::same_as<std::optional<std::string_view>>;
    { source.ReadDurablyRetainedMarkerEvidence(prior) }
        -> std::same_as<std::optional<RecoveryProof::SignedRestartRecoveryEvidence>>;
};

template<MySqlRestartGrantSource Source>
class MySqlRestartGrantMarkerTransport;

namespace RestartGrantDetail
{
template<MySqlRestartGrantClearanceSource Source>
class MySqlRestartGrantClearanceTransport;

template<MySqlRestartEvidenceSource Source, auto Attest, auto Operator>
class MySqlRestartGrantLease
{
public:
    [[nodiscard]] std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        auto const id = !std::exchange(_opened, true) && scope == _settings.scope && ApprovalCurrent()
            ? _settings.lease.connection : 0;
        if (id && _connection.BeginRestartRecovery(id) && _settings.mysql.Verify(_connection) && CurrentTransaction())
            return _settings.lease;
        Abandon();
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        if (!_connection.Current() || !ApprovalCurrent())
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
        if (!BorrowLockedPrimary(transaction) || scope != _proof->spent.binding.target.scope ||
            root != _proof->spent.binding.target.root)
            return std::nullopt;
        auto const journal = ReadJournal(transaction, scope, root);
        if (!journal)
            return std::nullopt;
        if (GrantJournalCodec::Digest(scope, root, journal->sealAllocator, journal->members,
                journal->format, journal->planSerial) != journal->digest)
            return std::nullopt;
        auto const& signedGrant = _proof->intent->grant;
        if (journal->sealAllocator != signedGrant.sealAllocator || journal->digest != signedGrant.journalDigest ||
            journal->planSerial != signedGrant.planSerial ||
            !std::ranges::equal(journal->members, signedGrant.selected, {}, &LockedGrantJournal::Member::item))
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
    template<RecoveryProof::Purpose Purpose>
    [[nodiscard]] bool Admit(RecoveryProof::GatewayRequest const& request,
        MySqlRestartFenceBinding const& binding, MySqlRestartExecutionAuthority const& authority)
    {
        using namespace RecoveryProof;
        if (std::exchange(_admissionAttempted, true) || request.purpose != Purpose || !request.target.Valid() ||
            request.target.scope != _settings.scope || !_settings.lease.Valid() || !_settings.mysql.Valid() ||
            binding.execution.transaction != _settings.lease ||
            !(_source.*Attest)(_settings.lease, _settings.scope))
            return false;
        auto evidence = _source.ReadDurablyRetainedRestartEvidence(request, binding.execution);
        if (!evidence)
            return false;
        auto const attempt = AuthenticateRecoveryStatusAttempt(request, authority.reviewKey, authority.evidenceKeys,
            evidence->proof, evidence->signatures);
        if (!attempt)
            return false;
        auto const& spent = evidence->proof.spent;
        if (!MatchesSpentApproval(spent.binding, binding.execution, _source.ExecutionTime(),
                spent.binding.marker, spent) || (_source.*Operator)(_settings.lease) != spent.binding.operatorId ||
            !binding.fence.Bind(_connection, binding.execution, binding.primary))
            return false;
        auto const& issuer = authority.evidenceKeys.spentApproval.identity;
        if constexpr (Purpose == RecoveryProof::Purpose::ClearRestart)
        {
            auto const& prior = *evidence->proof.prior; // Authentication requires the signed prior marker.
            GatewayRequest const markerRequest{request.target, RecoveryProof::Purpose::RecordRestartMarker,
                prior.approval};
            auto const marker = _source.ReadDurablyRetainedMarkerEvidence(markerRequest);
            if (!marker)
                return false;
            auto const markerAttempt = AuthenticateRecoveryStatusAttempt(markerRequest, authority.reviewKey,
                authority.evidenceKeys, marker->proof, marker->signatures);
            if (!markerAttempt || markerAttempt->journal != attempt->journal || !ApprovalCurrent(spent) ||
                authority.ledger.TrySpendRestartClearance(spent, issuer, prior, marker->proof.spent) !=
                    ApprovalSpend::Committed)
                return false;
        }
        else if (authority.ledger.TrySpend(spent, issuer) != ApprovalSpend::Committed)
            return false;
        _proof = std::move(evidence->proof);
        return ApprovalCurrent();
    }

    [[nodiscard]] RecoveryProof::PreSpentRestartReview const* TakeReview(ClearanceTransaction const& transaction,
        StoreScope const& scope, Attempt root, ClearanceDigest const& digest) noexcept
    {
        if (std::exchange(_reviewRead, true) || !BorrowLockedPrimary(transaction))
            return nullptr;
        auto const& binding = _proof->spent.binding;
        return binding.target.scope == scope && binding.target.root == root && binding.reviewDigest == digest
            ? &*_proof : nullptr;
    }

    [[nodiscard]] RecoveryProof::ApprovalBinding const& Approval() const noexcept { return _proof->spent.binding; }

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
    template<MySqlRestartGrantSource> friend class PB59::Custody::MySqlRestartGrantMarkerTransport;
    template<MySqlRestartGrantClearanceSource> friend class MySqlRestartGrantClearanceTransport;

    MySqlRestartGrantLease(MySqlCustodyConnection::Connection connection, MySqlRestartGrantMarkerSettings settings,
        Source& source) noexcept
        : _connection(std::move(connection)), _settings(std::move(settings)), _source(source) {}

    [[nodiscard]] bool ApprovalCurrent() noexcept
    {
        return _proof && ApprovalCurrent(_proof->spent);
    }

    [[nodiscard]] bool ApprovalCurrent(RecoveryProof::SpentApproval const& spent) noexcept
    {
        if (!(_source.*Attest)(_settings.lease, _settings.scope) ||
            (_source.*Operator)(_settings.lease) != spent.binding.operatorId)
            return false;
        auto const now = _source.ExecutionTime();
        return spent.spentAt <= now && now < spent.expiresAt;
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

    std::optional<RecoveryProof::PreSpentRestartReview> _proof;
    bool _storeLocked = false, _admissionAttempted = false, _opened = false, _reviewRead = false;
};
}

template<MySqlRestartGrantSource Source>
class MySqlRestartGrantMarkerTransport final :
    public RestartGrantDetail::MySqlRestartGrantLease<Source, &Source::LeaseAttested, &Source::CurrentRecoveryOperator>
{
    using Lease =
        RestartGrantDetail::MySqlRestartGrantLease<Source, &Source::LeaseAttested, &Source::CurrentRecoveryOperator>;

public:
    [[nodiscard]] static RestartGrantMarkerStatus Run(MySqlCustodyConnection::Connection connection,
        MySqlRestartGrantMarkerSettings settings, Source& source, RecoveryProof::GatewayRequest const& request,
        MySqlRestartFenceBinding const& binding, MySqlRestartExecutionAuthority const& authority) noexcept
    {
        try
        {
            MySqlRestartGrantMarkerTransport transport(std::move(connection), std::move(settings), source);
            if (!transport.template Admit<RecoveryProof::Purpose::RecordRestartMarker>(request, binding, authority))
                return RestartGrantMarkerStatus::Unconfirmed;
            RestartGrantMarker marker(transport);
            auto const& approval = transport.Approval();
            return marker.Record({approval.target.scope, approval.target.root, approval.reviewDigest});
        }
        catch (...)
        {
            return RestartGrantMarkerStatus::Unconfirmed;
        }
    }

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
        auto const* proof = this->TakeReview(transaction, request.scope, request.root, request.approval);
        if (!proof)
            return std::nullopt;
        _operator = proof->spent.binding.operatorId;
        return proof->review;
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
    MySqlRestartGrantMarkerTransport(MySqlCustodyConnection::Connection connection,
        MySqlRestartGrantMarkerSettings settings, Source& source) noexcept
        : Lease(std::move(connection), std::move(settings), source) {}

    std::string _operator;
    bool _inserted = false;
};

// Consume a dedicated, preconfigured connection. This entry point closes it on
// every outcome and has no inventory or custody-release statement.
template<MySqlRestartGrantSource Source>
[[nodiscard]] RestartGrantMarkerStatus RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection connection,
    MySqlRestartGrantMarkerSettings settings, Source& source, RecoveryProof::GatewayRequest const& request,
    MySqlRestartFenceBinding const& binding, MySqlRestartExecutionAuthority const& authority) noexcept
{
    return MySqlRestartGrantMarkerTransport<Source>::Run(
        std::move(connection), std::move(settings), source, request, binding, authority);
}
}
