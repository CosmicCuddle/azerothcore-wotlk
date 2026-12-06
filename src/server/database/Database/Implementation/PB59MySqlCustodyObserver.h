#pragma once

#include "PB59GatewayStartup.h"
#include "PB59MySqlCustodyConnection.h"

namespace PB59::Custody::RecoveryProof
{
struct MySqlCustodyObserverSettings
{
    StartupFence fence;
    std::uint64_t connectionId;
    std::string schema, serverUuid, account, role;

    [[nodiscard]] bool Valid() const noexcept
    {
        return fence.scope.Valid() && fence.token && connectionId &&
            std::ranges::any_of(fence.timeline, [](auto byte) { return byte != 0; }) &&
            MySqlCustodyConnection::ValidSchema(schema) && serverUuid.size() == 36 &&
            serverUuid.find('\0') == std::string::npos && !account.empty() && account.size() <= 288 &&
            account.find('\0') == std::string::npos && !role.empty() && role.size() <= 512 &&
            role.find('\0') == std::string::npos;
    }
};

// A trusted owner supplies the bounded connection, independently audits
// the schema and effective grants, and holds the topology and DDL fence.
// This observer owns the physical connection until rollback or abandonment.
template<class Authority, auto CurrentFence>
class MySqlCustodyObserver final
{
public:
    MySqlCustodyObserver(MySqlCustodyConnection::Connection connection, MySqlCustodyObserverSettings settings,
        Authority& authority) noexcept
        : _connection(std::move(connection)), _settings(std::move(settings)), _authority(authority) {}

    [[nodiscard]] MySqlCustodyObserverSettings const& Settings() const noexcept { return _settings; }

    [[nodiscard]] std::optional<ClearanceDigest> AttestedTimeline() noexcept
    {
        return _stage != Stage::Closed && _settings.Valid() && FenceCurrent() ?
            std::optional(_settings.fence.timeline) : std::nullopt;
    }

    [[nodiscard]] GrantIsolation CheckGrantIsolation(StoreScope const& scope) noexcept
    {
        if (_stage != Stage::Fresh || scope != _settings.fence.scope || !AttestedTimeline())
        {
            Abandon();
            return GrantIsolation::Unverified;
        }
        auto const result = _authority.CheckReadOnlyGrantAndSchema(_settings);
        if (result != GrantIsolation::Accepted)
        {
            Abandon();
            return result;
        }
        if (!FenceCurrent())
        {
            Abandon();
            return GrantIsolation::Unverified;
        }
        auto input = IdentityInputs();
        auto const thread = _connection.ReadIdleFenceScalar(_settings.connectionId, IdentitySql, input);
        if (!thread || !*thread || !FenceCurrent() || !Healthy())
        {
            Abandon();
            return GrantIsolation::Unverified;
        }
        _physicalThread = *thread;
        _stage = Stage::Attested;
        return GrantIsolation::Accepted;
    }

    [[nodiscard]] bool BeginReadOnly(std::string_view engineSql, std::uint64_t tableCount) noexcept
    {
        auto input = IdentityInputs();
        if (_stage != Stage::Attested || !FenceCurrent() ||
            _connection.ReadIdleFenceScalar(_settings.connectionId, IdentitySql, input) != _physicalThread ||
            !Command("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") ||
            !Command("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY") ||
            !SnapshotCurrent() || _connection.ReadOne(engineSql, {}) != tableCount || !SnapshotCurrent())
        {
            Abandon();
            return false;
        }
        _stage = Stage::Snapshot;
        return true;
    }

    [[nodiscard]] MYSQL* BorrowReadOnly() noexcept
    {
        return _stage == Stage::Snapshot && SnapshotCurrent() ? _connection._connection.get() : nullptr;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadScalar(std::string_view sql, std::span<MYSQL_BIND> inputs) noexcept
    {
        if (!BorrowReadOnly())
            return std::nullopt;
        auto const result = _connection.ReadOne(sql, inputs);
        return BorrowReadOnly() ? result : std::nullopt;
    }

    [[nodiscard]] bool FinishReadOnly() noexcept
    {
        auto input = IdentityInputs();
        bool const rolledBack = BorrowReadOnly() && _connection.ReadOne(IdentitySql, input) == _physicalThread &&
            BorrowReadOnly() && Command("ROLLBACK") &&
            !(_connection._connection->server_status & SERVER_STATUS_IN_TRANS);
        _connection.Close();
        bool const finished = rolledBack && FenceCurrent();
        _stage = finished ? Stage::Finished : Stage::Closed;
        return finished;
    }

    void Abandon() noexcept
    {
        _connection.Close();
        _stage = Stage::Closed;
    }

private:
    enum class Stage { Fresh, Attested, Snapshot, Finished, Closed };
    static constexpr std::string_view IdentitySql =
        "SELECT CASE WHEN CAST(DATABASE() AS BINARY) = ? AND CAST(@@global.server_uuid AS BINARY) = ? "
        "AND CAST(CURRENT_USER() AS BINARY) = ? AND CAST(CURRENT_ROLE() AS BINARY) = ? "
        "AND CONNECTION_ID() = ? AND @@global.performance_schema = 1 THEN PS_CURRENT_THREAD_ID() END";

    [[nodiscard]] std::array<MYSQL_BIND, 5> IdentityInputs() const noexcept
    {
        return std::array{MySqlCustodyConnection::Bytes(_settings.schema.data(), _settings.schema.size()),
            MySqlCustodyConnection::Bytes(_settings.serverUuid.data(), _settings.serverUuid.size()),
            MySqlCustodyConnection::Bytes(_settings.account.data(), _settings.account.size()),
            MySqlCustodyConnection::Bytes(_settings.role.data(), _settings.role.size()),
            MySqlCustodyConnection::Param(_settings.connectionId)};
    }

    [[nodiscard]] bool FenceCurrent() noexcept { return (_authority.*CurrentFence)() == _settings.fence; }

    [[nodiscard]] bool Healthy() const noexcept
    {
        auto* const handle = _connection._connection.get();
        using ClientBool = decltype(mysql_more_results(handle));
        ClientBool reconnect = true;
        return _connection.Healthy() && !mysql_get_option(handle, MYSQL_OPT_RECONNECT, &reconnect) && !reconnect;
    }

    [[nodiscard]] bool SnapshotCurrent() noexcept
    {
        constexpr auto flags = SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY;
        return FenceCurrent() && Healthy() && (_connection._connection->server_status & flags) == flags;
    }

    [[nodiscard]] bool Command(char const* sql) noexcept
    {
        auto* const handle = _connection._connection.get();
        return FenceCurrent() && Healthy() && !mysql_query(handle, sql) && Healthy() &&
            !mysql_field_count(handle) && mysql_affected_rows(handle) == 0 && FenceCurrent();
    }

    MySqlCustodyConnection _connection;
    MySqlCustodyObserverSettings const _settings;
    Authority& _authority;
    std::uint64_t _physicalThread = 0;
    Stage _stage = Stage::Fresh;
};
}
