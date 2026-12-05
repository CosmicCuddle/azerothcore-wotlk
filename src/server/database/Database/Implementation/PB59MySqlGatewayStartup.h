#pragma once

#include "PB59GatewayStartup.h"
#include "PB59MySqlCustodyConnection.h"

namespace PB59::Custody::RecoveryProof
{
struct MySqlGatewayStartupSettings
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

template<class Authority>
concept MySqlGatewayStartupAuthority = requires(Authority& authority, MySqlGatewayStartupSettings const& settings)
{
    { authority.CurrentStartupFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { authority.CheckReadOnlyGrantAndSchema(settings) } noexcept -> std::same_as<GrantIsolation>;
};

// The trusted authority authenticates the endpoint, audits the effective
// grants and complete custody schema, and owns the writer and DDL fence.
// This session takes one dedicated connection with bounded client timeouts.
// It never creates a connection, changes privileges or exposes a raw handle.
template<class Authority>
class MySqlGatewayStartupSession final
{
    static_assert(MySqlGatewayStartupAuthority<Authority>);

public:
    MySqlGatewayStartupSession(MySqlCustodyConnection::Connection connection, MySqlGatewayStartupSettings settings,
        Authority& authority) noexcept
        : _connection(std::move(connection)), _settings(std::move(settings)), _authority(authority) {}

    [[nodiscard]] std::optional<ClearanceDigest> AttestedTimeline() noexcept
    {
        return _stage != Stage::Closed && _settings.Valid() && FenceCurrent()
            ? std::optional(_settings.fence.timeline) : std::nullopt;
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
        auto input = IdentityInputs();
        auto const thread = _connection.ReadIdleFenceScalar(_settings.connectionId, IdentitySql, input);
        if (!thread || !*thread || !FenceCurrent())
        {
            Abandon();
            return GrantIsolation::Unverified;
        }
        _physicalThread = *thread;
        _stage = Stage::Attested;
        return GrantIsolation::Accepted;
    }

    [[nodiscard]] bool BeginReadOnlyAttested() noexcept
    {
        auto input = IdentityInputs();
        if (_stage != Stage::Attested || !FenceCurrent() ||
            _connection.ReadIdleFenceScalar(_settings.connectionId, IdentitySql, input) != _physicalThread ||
            !Command("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") ||
            !Command("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY") ||
            !SnapshotCurrent() || _connection.ReadOne(EngineSql, {}) != 4 || !SnapshotCurrent())
        {
            Abandon();
            return false;
        }
        _stage = Stage::Snapshot;
        return true;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(std::string_view sql,
        std::span<Parameter const> params) noexcept
    {
        auto const& scope = _settings.fence.scope;
        std::array const storeParams{Parameter(scope.installation), Parameter(scope.realm),
            Parameter(Format), Parameter(scope.epoch)};
        if (_stage != Stage::Snapshot || _readCount >= Queries.size() || sql != Queries[_readCount] ||
            (_readCount == 1 ? !std::ranges::equal(params, storeParams) : !params.empty()) ||
            !SnapshotCurrent())
        {
            Abandon();
            return std::nullopt;
        }
        std::array<MYSQL_BIND, 4> bindings{};
        auto const result = _connection.ReadOne(sql, MySqlCustodyConnection::BindParameters(params, bindings));
        if (!result || !SnapshotCurrent())
        {
            Abandon();
            return std::nullopt;
        }
        ++_readCount;
        return result;
    }

    [[nodiscard]] bool FinishReadOnly() noexcept
    {
        auto input = IdentityInputs();
        bool const finished = _stage == Stage::Snapshot && _readCount == Queries.size() &&
            SnapshotCurrent() && _connection.ReadOne(IdentitySql, input) == _physicalThread && SnapshotCurrent() &&
            Command("ROLLBACK") && !(_connection._connection->server_status & SERVER_STATUS_IN_TRANS);
        _connection.Close();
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
    static constexpr std::array Queries{Statement::CountStores, Statement::ReadStore, Statement::HasUnresolvedCustody};
    static constexpr std::string_view IdentitySql =
        "SELECT CASE WHEN CAST(DATABASE() AS BINARY) = ? AND CAST(@@global.server_uuid AS BINARY) = ? "
        "AND CAST(CURRENT_USER() AS BINARY) = ? AND CAST(CURRENT_ROLE() AS BINARY) = ? "
        "AND CONNECTION_ID() = ? AND @@global.performance_schema = 1 THEN PS_CURRENT_THREAD_ID() END";
    static constexpr std::string_view EngineSql =
        "SELECT COUNT(*) FROM information_schema.tables "
        "WHERE CAST(TABLE_SCHEMA AS BINARY) = CAST(DATABASE() AS BINARY) "
        "AND TABLE_TYPE = 'BASE TABLE' AND ENGINE = 'InnoDB' "
        "AND CAST(TABLE_NAME AS BINARY) IN ('pb59_custody_store', 'pb59_custody_attempt', "
        "'pb59_custody_active_owner', 'pb59_custody_active_item')";

    [[nodiscard]] std::array<MYSQL_BIND, 5> IdentityInputs() const noexcept
    {
        // The MYSQL_BIND buffers borrow the settings owned by this session.
        return std::array{MySqlCustodyConnection::Bytes(_settings.schema.data(), _settings.schema.size()),
            MySqlCustodyConnection::Bytes(_settings.serverUuid.data(), _settings.serverUuid.size()),
            MySqlCustodyConnection::Bytes(_settings.account.data(), _settings.account.size()),
            MySqlCustodyConnection::Bytes(_settings.role.data(), _settings.role.size()),
            MySqlCustodyConnection::Param(_settings.connectionId)};
    }

    [[nodiscard]] bool FenceCurrent() noexcept { return _authority.CurrentStartupFence() == _settings.fence; }

    [[nodiscard]] bool SnapshotCurrent() noexcept
    {
        constexpr auto flags = SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY;
        return FenceCurrent() && _connection.Healthy() && (_connection._connection->server_status & flags) == flags;
    }

    [[nodiscard]] bool Command(char const* sql) noexcept
    {
        auto* const handle = _connection._connection.get();
        return FenceCurrent() && _connection.Healthy() && !mysql_query(handle, sql) &&
            _connection.Healthy() && !mysql_field_count(handle) && mysql_affected_rows(handle) == 0 && FenceCurrent();
    }

    MySqlCustodyConnection _connection;
    MySqlGatewayStartupSettings const _settings;
    Authority& _authority;
    std::uint64_t _physicalThread = 0;
    std::size_t _readCount = 0;
    Stage _stage = Stage::Fresh;
};
}
