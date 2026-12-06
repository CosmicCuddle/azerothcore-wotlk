#pragma once

#include "PB59MySqlCustodyObserver.h"
#include "PB59MySqlRestartRecoverySnapshot.h"

namespace PB59::Custody::RecoveryProof
{
template<class Authority>
concept MySqlRecoveryStatusAuthority = requires(Authority& authority, MySqlCustodyObserverSettings const& settings)
{
    { authority.CurrentStatusFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { authority.CheckReadOnlyGrantAndSchema(settings) } noexcept -> std::same_as<GrantIsolation>;
};

// The owner gives up one dedicated observer connection for one status
// snapshot. This adapter neither borrows the worker nor confirms its death.
template<MySqlRecoveryStatusAuthority Authority>
class MySqlRecoveryStatusSession final
{
public:
    MySqlRecoveryStatusSession(MySqlCustodyConnection::Connection connection, MySqlCustodyObserverSettings settings,
        ClearanceTransaction const& transaction, Authority& authority) noexcept
        : _observer(std::move(connection), std::move(settings), authority), _transaction(transaction) {}

    [[nodiscard]] std::optional<CustodyStatusSnapshot> ReadPrimaryStatusSnapshot(
        ReconciliationAttempt const& attempt, StartupFence const& fence) noexcept
    {
        auto const purpose = attempt.approved.purpose;
        auto const legacy = purpose == Purpose::ClearUnchanged || purpose == Purpose::ClearRecovered;
        auto const restart = purpose == Purpose::RecordRestartMarker || purpose == Purpose::ClearRestart;
        auto const& settings = _observer.Settings();
        if ((legacy || restart) && attempt.approved.target.Valid() && attempt.execution.Valid() &&
            fence == settings.fence && attempt.approved.target.scope == fence.scope &&
            attempt.execution.timeline == fence.timeline && _transaction.Valid() &&
            _transaction.connection == settings.connectionId &&
            _transaction.connection != attempt.execution.transaction.connection &&
            _observer.CheckGrantIsolation(fence.scope) == GrantIsolation::Accepted &&
            _observer.BeginReadOnly(EngineSql, 10))
        {
            try
            {
                Snapshot borrowed{_observer, _transaction};
                auto observed = legacy ? ReadNativeLegacyRecoverySnapshot(borrowed, _transaction, fence, attempt) :
                    ReadNativeRestartRecoverySnapshot(borrowed, _transaction, fence, attempt);
                if (observed && _observer.FinishReadOnly())
                    return observed;
            }
            catch (...)
            {
                // A partial snapshot is unknown. Close the observer below.
            }
        }
        _observer.Abandon();
        return std::nullopt;
    }

    void Abandon() noexcept { _observer.Abandon(); }

private:
    static constexpr auto ReadFence = [](Authority& authority) noexcept { return authority.CurrentStatusFence(); };
    using Observer = MySqlCustodyObserver<Authority, ReadFence>;

    struct Snapshot
    {
        Observer& observer;
        ClearanceTransaction const& transaction;

        [[nodiscard]] std::optional<StartupFence> CurrentStatusFence() noexcept
        {
            return observer.AttestedTimeline() ? std::optional(observer.Settings().fence) : std::nullopt;
        }

        [[nodiscard]] MYSQL* BorrowReadOnlyStatus(ClearanceTransaction const& requested) noexcept
        {
            return requested == transaction ? observer.BorrowReadOnly() : nullptr;
        }
    };

    static constexpr std::string_view EngineSql =
        "SELECT COUNT(*) FROM information_schema.tables "
        "WHERE CAST(TABLE_SCHEMA AS BINARY) = CAST(DATABASE() AS BINARY) "
        "AND TABLE_TYPE = 'BASE TABLE' AND ENGINE = 'InnoDB' "
        "AND CAST(TABLE_NAME AS BINARY) IN ('pb59_custody_store', 'pb59_custody_attempt', 'pb59_custody_member', "
        "'pb59_custody_active_owner', 'pb59_custody_active_item', 'pb59_custody_grant_set', "
        "'pb59_custody_grant_candidate', 'pb59_custody_grant_write_set', 'pb59_custody_grant_write_member', "
        "'pb59_custody_restart_marker')";

    Observer _observer;
    ClearanceTransaction const _transaction;
};
}
