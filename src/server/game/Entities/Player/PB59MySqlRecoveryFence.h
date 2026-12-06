#pragma once

#include "PB59MySqlCustodyConnection.h"
#include "PB59PhysicalRecoveryIdentity.h"

namespace PB59::Custody::RecoveryProof
{
// Owns a dedicated read-only observer. The trusted authority supplies a
// fresh primary attestation while holding its topology fence. Never replace
// a lost observer with a new session, even on the same MySQL server UUID.
class MySqlRecoveryFence final
{
public:
    MySqlRecoveryFence(MySqlCustodyConnection::Connection observer, MySqlRecoveryPrimary primary) noexcept
        : _observer(std::move(observer)), _primary(std::move(primary)) {}

    [[nodiscard]] bool Bind(MySqlCustodyConnection& worker, ExecutionLease const& execution,
        MySqlRecoveryPrimary const& primary) noexcept
    {
        bool const previousWorkerRequest = std::exchange(worker._physicalFenceRequested, true);
        if (std::exchange(_bindAttempted, true) || previousWorkerRequest || !_primary.Valid() || primary != _primary ||
            !execution.Valid() || execution.timeline != _primary.timeline || !_observer._connection)
            return false;

        _observerConnection = mysql_thread_id(_observer._connection.get());
        if (!_observerConnection || _observerConnection == execution.transaction.connection)
            return false;
        auto const observerThread = ReadThread(_observer, _observerConnection);
        auto const workerThread = ReadThread(worker, execution.transaction.connection);
        if (!observerThread || !*observerThread || !workerThread || !*workerThread || observerThread == workerThread)
            return false;

        _observerThread = *observerThread;
        _workerThread = *workerThread;
        if (Observe(execution.transaction.connection) != ThreadState::Present)
            return false;
        worker._physicalThread = _workerThread;
        _execution = execution;
        return true;
    }

    [[nodiscard]] bool ConfirmTerminated(ExecutionLease const& execution, MySqlRecoveryPrimary const& primary,
        std::uint64_t snapshotConnection = 0) noexcept
    {
        return _execution == execution && primary == _primary && snapshotConnection != _observerConnection &&
            Observe(execution.transaction.connection) == ThreadState::Absent;
    }

    // For the independent attester. Read the original observer again and
    // return the pre-BEGIN identities only after a positive absence check.
    [[nodiscard]] std::optional<PhysicalRecoveryIdentity> ObserveTermination(ExecutionLease const& execution,
        MySqlRecoveryPrimary const& primary, std::uint64_t snapshotConnection = 0)
    {
        if (!ConfirmTerminated(execution, primary, snapshotConnection))
            return std::nullopt;
        return PhysicalRecoveryIdentity{execution, _primary, _workerThread, _observerConnection, _observerThread};
    }

private:
    enum class ThreadState : std::uint64_t { Unknown, Absent, Present };

    [[nodiscard]] std::optional<std::uint64_t> ReadThread(MySqlCustodyConnection& session,
        std::uint64_t connection) const noexcept
    {
        constexpr std::string_view sql =
            "SELECT CASE WHEN CAST(@@global.server_uuid AS BINARY) = ? AND CONNECTION_ID() = ? "
            "AND @@global.performance_schema = 1 THEN PS_CURRENT_THREAD_ID() END";
        auto input = MySqlCustodyConnection::Bind(std::string_view(_primary.serverUuid), connection);
        return session.ReadIdleFenceScalar(connection, sql, input);
    }

    [[nodiscard]] ThreadState Observe(std::uint64_t workerConnection) noexcept
    {
        // Require a positive anchor on every observation. Either worker ID
        // still being visible bars termination, including a reused ID.
        constexpr std::string_view sql =
            "SELECT CASE WHEN CAST(@@global.server_uuid AS BINARY) = ? AND CONNECTION_ID() = ? "
            "AND @@global.performance_schema = 1 AND PS_CURRENT_THREAD_ID() = ? "
            "AND EXISTS (SELECT 1 FROM performance_schema.threads "
            "WHERE THREAD_ID = ? AND PROCESSLIST_ID = ? AND TYPE = 'FOREGROUND') THEN "
            "CASE (SELECT COUNT(*) FROM performance_schema.threads WHERE THREAD_ID = ? OR PROCESSLIST_ID = ?) "
            "WHEN 0 THEN 1 WHEN 1 THEN CASE WHEN EXISTS (SELECT 1 FROM performance_schema.threads "
            "WHERE THREAD_ID = ? AND PROCESSLIST_ID = ? AND TYPE = 'FOREGROUND') THEN 2 ELSE 0 END "
            "ELSE 0 END ELSE 0 END";
        auto input = MySqlCustodyConnection::Bind(std::string_view(_primary.serverUuid), _observerConnection,
            _observerThread, _observerThread, _observerConnection, _workerThread, workerConnection,
            _workerThread, workerConnection);
        auto const status = _observer.ReadIdleFenceScalar(_observerConnection, sql, input);
        if (status == static_cast<std::uint64_t>(ThreadState::Absent))
            return ThreadState::Absent;
        if (status == static_cast<std::uint64_t>(ThreadState::Present))
            return ThreadState::Present;
        _observer.Close();
        return ThreadState::Unknown;
    }

    MySqlCustodyConnection _observer;
    MySqlRecoveryPrimary const _primary;
    std::optional<ExecutionLease> _execution;
    std::uint64_t _observerConnection = 0, _observerThread = 0, _workerThread = 0;
    bool _bindAttempted = false;
};
}
