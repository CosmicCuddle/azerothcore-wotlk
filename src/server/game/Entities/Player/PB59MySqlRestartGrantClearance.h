#pragma once

#include "PB59MySqlRestartGrantMarker.h"
#include "PB59RestartGrantClearance.h"

namespace PB59::Custody
{
using MySqlRestartGrantClearanceSettings = MySqlRestartGrantMarkerSettings;

namespace RestartGrantDetail
{
template<MySqlRestartGrantClearanceSource Source>
class MySqlRestartGrantClearanceTransport final :
    public MySqlRestartGrantLease<Source, &Source::ClearanceLeaseAttested, &Source::CurrentClearanceOperator>
{
    using Lease = MySqlRestartGrantLease<Source, &Source::ClearanceLeaseAttested, &Source::CurrentClearanceOperator>;

public:
    [[nodiscard]] static ClearanceStatus Run(MySqlCustodyConnection::Connection connection,
        MySqlRestartGrantClearanceSettings settings, Source& source, RecoveryProof::GatewayRequest const& request,
        MySqlRestartFenceBinding const& binding, MySqlRestartExecutionAuthority const& authority) noexcept
    {
        try
        {
            MySqlRestartGrantClearanceTransport transport(std::move(connection), std::move(settings), source);
            if (!transport.template Admit<RecoveryProof::Purpose::ClearRestart>(request, binding, authority))
                return ClearanceStatus::Unconfirmed;
            RestartGrantClearance clearance(transport);
            auto const& approval = transport.Approval();
            return clearance.Clear({approval.target.scope, approval.target.root, approval.reviewDigest});
        }
        catch (...)
        {
            return ClearanceStatus::Unconfirmed;
        }
    }

    [[nodiscard]] std::optional<std::string_view> CurrentClearanceOperator(
        ClearanceTransaction const& transaction) noexcept
    {
        if (this->CurrentTransaction() != transaction)
            return std::nullopt;
        return this->_source.CurrentClearanceOperator(transaction);
    }

    [[nodiscard]] std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(
        ClearanceTransaction const& transaction, RestartGrantClearanceRequest const& request)
    {
        auto const* proof = this->TakeReview(transaction, request.scope, request.root, request.approval);
        if (!proof || !proof->spent.binding.marker)
            return std::nullopt;
        _operator = proof->spent.binding.operatorId;
        return ReviewedRestartGrantClearance{proof->review, *proof->spent.binding.marker};
    }

    [[nodiscard]] std::optional<RecordedRestartGrantMarker> ReadLockedRestartMarker(
        ClearanceTransaction const& transaction, StoreScope const& scope, Attempt root)
    {
        using namespace InventoryCollector;
        if (!this->BorrowLockedPrimary(transaction) || scope != this->_settings.scope || _operator.empty() ||
            CurrentClearanceOperator(transaction) != _operator)
            return std::nullopt;

        constexpr std::array columns{QueryColumn{"restore_epoch", 16}, QueryColumn{"seal_allocator", 16},
            QueryColumn{"selection_digest", 32}, QueryColumn{"review_digest", 32}, QueryColumn{"operator_id", 128}};
        constexpr std::string_view predicate =
            "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ?";
        MySqlReader reader(*this, transaction);
        std::array const parameters{scope.installation, std::uint64_t(scope.realm), root.generation,
            root.ordinal, std::uint64_t(2)};
        auto rows = reader.Query(Select(columns, "pb59_custody_restart_marker", predicate, {}), columns, parameters, 1);
        if (!rows || rows->size() != 1 || !reader.Current())
            return std::nullopt;

        auto const cells = Views<5>(rows->front());
        RecordedRestartGrantMarker marker{scope, root, {}, {}, {}, {}};
        RestoreEpoch storedEpoch{};
        if (!Lease::CopyBlob(cells[0], storedEpoch) || storedEpoch != scope.epoch ||
            !Lease::CopyBlob(cells[1], marker.sealAllocator) || !Lease::CopyBlob(cells[2], marker.selectionDigest) ||
            !Lease::CopyBlob(cells[3], marker.markerApproval) || !cells[4] || cells[4]->empty())
            return std::nullopt;
        marker.operatorId = *cells[4];
        return marker;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& transaction,
        std::string_view sql, std::span<ClearanceParameter const> parameters) noexcept
    {
        return this->ReadProofInteger(transaction, sql, parameters, ClearanceStatement::LockRoot);
    }

    [[nodiscard]] std::optional<std::uint64_t> Execute(ClearanceTransaction const& transaction,
        std::string_view sql, std::span<ClearanceParameter const> parameters) noexcept
    {
        constexpr std::array statements{ClearanceStatement::RecordClearance, ClearanceStatement::ReleaseItems,
            ClearanceStatement::ReleaseOwner};
        constexpr std::array<std::size_t, 3> counts{10, 4, 5};
        if (!this->BorrowLockedPrimary(transaction) || _operator.empty() ||
            CurrentClearanceOperator(transaction) != _operator || _mutations == statements.size() ||
            sql != statements[_mutations] || parameters.size() != counts[_mutations])
            return this->Refuse();

        std::array<MYSQL_BIND, 10> bindings{};
        auto inputs = MySqlCustodyConnection::BindParameters(parameters, bindings);
        if (_mutations == 0)
        {
            auto const* id = std::get_if<std::string_view>(&parameters.front());
            auto const* resolution = std::get_if<std::uint64_t>(&parameters[1]);
            if (!id || *id != _operator || !resolution ||
                *resolution != std::uint64_t(Resolution::VerifiedRestartRecovered))
                return this->Refuse();
            inputs.front() = MySqlCustodyConnection::Bytes(id->data(), id->size());
        }

        auto const affected = this->_connection.ExecuteMutation(sql, inputs);
        if (!affected || CurrentClearanceOperator(transaction) != _operator ||
            (_mutations == 1 ? !*affected || *affected > MaximumMembers : *affected != 1))
            return this->Refuse();
        ++_mutations;
        return affected;
    }

    [[nodiscard]] bool CommitDurably(ClearanceTransaction const& transaction) noexcept
    {
        if (_mutations == 3)
            return this->CommitLocked(transaction, [&] { return CurrentClearanceOperator(transaction) == _operator; });
        this->Abandon();
        return false;
    }

private:
    MySqlRestartGrantClearanceTransport(MySqlCustodyConnection::Connection connection,
        MySqlRestartGrantClearanceSettings settings, Source& source) noexcept
        : Lease(std::move(connection), std::move(settings), source) {}

    std::string _operator;
    std::size_t _mutations = 0;
};
}

// Use a new clearance-role connection after the marker's outcome has been
// reconciled. Close it on every outcome, including an unknown commit.
template<MySqlRestartGrantClearanceSource Source>
[[nodiscard]] ClearanceStatus ClearMySqlRestartGrant(MySqlCustodyConnection::Connection connection,
    MySqlRestartGrantClearanceSettings settings, Source& source, RecoveryProof::GatewayRequest const& request,
    MySqlRestartFenceBinding const& binding, MySqlRestartExecutionAuthority const& authority) noexcept
{
    return RestartGrantDetail::MySqlRestartGrantClearanceTransport<Source>::Run(
        std::move(connection), std::move(settings), source, request, binding, authority);
}
}
