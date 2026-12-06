#pragma once

#include "PB59MySqlCustodyObserver.h"

namespace PB59::Custody::RecoveryProof
{
using MySqlGatewayStartupSettings = MySqlCustodyObserverSettings;

template<class Authority>
concept MySqlGatewayStartupAuthority = requires(Authority& authority, MySqlGatewayStartupSettings const& settings)
{
    { authority.CurrentStartupFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { authority.CheckReadOnlyGrantAndSchema(settings) } noexcept -> std::same_as<GrantIsolation>;
};

// Restrict startup admission to the three custody boot predicates.
template<class Authority>
class MySqlGatewayStartupSession final
{
    static_assert(MySqlGatewayStartupAuthority<Authority>);

public:
    MySqlGatewayStartupSession(MySqlCustodyConnection::Connection connection, MySqlGatewayStartupSettings settings,
        Authority& authority) noexcept
        : _observer(std::move(connection), std::move(settings), authority) {}

    [[nodiscard]] std::optional<ClearanceDigest> AttestedTimeline() noexcept
    {
        return _observer.AttestedTimeline();
    }

    [[nodiscard]] GrantIsolation CheckGrantIsolation(StoreScope const& scope) noexcept
    {
        return _observer.CheckGrantIsolation(scope);
    }

    [[nodiscard]] bool BeginReadOnlyAttested() noexcept { return _observer.BeginReadOnly(EngineSql, 4); }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(std::string_view sql,
        std::span<Parameter const> params) noexcept
    {
        auto const& scope = _observer.Settings().fence.scope;
        std::array const storeParams{Parameter(scope.installation), Parameter(scope.realm),
            Parameter(Format), Parameter(scope.epoch)};
        if (_readCount >= Queries.size() || sql != Queries[_readCount] ||
            (_readCount == 1 ? !std::ranges::equal(params, storeParams) : !params.empty()))
        {
            Abandon();
            return std::nullopt;
        }
        std::array<MYSQL_BIND, 4> bindings{};
        auto const result = _observer.ReadScalar(sql, MySqlCustodyConnection::BindParameters(params, bindings));
        if (!result)
        {
            Abandon();
            return std::nullopt;
        }
        ++_readCount;
        return result;
    }

    [[nodiscard]] bool FinishReadOnly() noexcept
    {
        if (_readCount == Queries.size())
            return _observer.FinishReadOnly();
        Abandon();
        return false;
    }

    void Abandon() noexcept { _observer.Abandon(); }

private:
    static constexpr std::array Queries{Statement::CountStores, Statement::ReadStore, Statement::HasUnresolvedCustody};
    static constexpr std::string_view EngineSql =
        "SELECT COUNT(*) FROM information_schema.tables "
        "WHERE CAST(TABLE_SCHEMA AS BINARY) = CAST(DATABASE() AS BINARY) "
        "AND TABLE_TYPE = 'BASE TABLE' AND ENGINE = 'InnoDB' "
        "AND CAST(TABLE_NAME AS BINARY) IN ('pb59_custody_store', 'pb59_custody_attempt', "
        "'pb59_custody_active_owner', 'pb59_custody_active_item')";

    static constexpr auto ReadFence = [](Authority& authority) noexcept { return authority.CurrentStartupFence(); };
    MySqlCustodyObserver<Authority, ReadFence> _observer;
    std::size_t _readCount = 0;
};
}
