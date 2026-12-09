#include "PB59MySqlRestartGrantClearance.h"
#include "PB59MySqlGrantTransaction.h"
#include "PB59MySqlGatewayStartup.h"
#include "PB59MySqlRecoveryStatusSession.h"

namespace
{
using namespace PB59::Custody;

struct TestSource
{
    bool LeaseAttested(ClearanceTransaction const&, StoreScope const&) noexcept;
    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const&) noexcept;
    std::uint64_t ExecutionTime() noexcept;
    std::optional<RecoveryProof::SignedRestartRecoveryEvidence> ReadDurablyRetainedRestartEvidence(
        RecoveryProof::GatewayRequest const&, RecoveryProof::ExecutionLease const&);
};

struct TestClearanceSource : TestSource
{
    bool ClearanceLeaseAttested(ClearanceTransaction const&, StoreScope const&) noexcept;
    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const&) noexcept;
    std::optional<RecoveryProof::SignedRestartRecoveryEvidence> ReadDurablyRetainedMarkerEvidence(
        RecoveryProof::GatewayRequest const&);
};

struct TestStartupAuthority
{
    std::optional<RecoveryProof::StartupFence> CurrentStartupFence() noexcept;
    GrantIsolation CheckReadOnlyGrantAndSchema(RecoveryProof::MySqlGatewayStartupSettings const&) noexcept;
    std::optional<RecoveryProof::ExecutionDisposition> ReadExecutionDisposition(
        RecoveryProof::StartupFence const&) noexcept;
};

struct TestStatusAuthority
{
    std::optional<RecoveryProof::StartupFence> CurrentStatusFence() noexcept;
    GrantIsolation CheckReadOnlyGrantAndSchema(RecoveryProof::MySqlCustodyObserverSettings const&) noexcept;
};

static_assert(RestartGrantMarkerTransport<MySqlRestartGrantMarkerTransport<TestSource>>);
static_assert(RestartGrantClearanceTransport<RestartGrantDetail::MySqlRestartGrantClearanceTransport<TestClearanceSource>>);
static_assert(!std::is_constructible_v<MySqlRestartGrantMarkerTransport<TestSource>,
    MySqlCustodyConnection::Connection, MySqlRestartGrantMarkerSettings, TestSource&>);
static_assert(!std::is_constructible_v<RestartGrantDetail::MySqlRestartGrantClearanceTransport<TestClearanceSource>,
    MySqlCustodyConnection::Connection, MySqlRestartGrantClearanceSettings, TestClearanceSource&>);
static_assert(RecoveryProof::GatewayBootReader<RecoveryProof::MySqlGatewayStartupSession<TestStartupAuthority>>);

[[maybe_unused]] BootStatus ReadStartup(MYSQL* handle, RecoveryProof::MySqlGatewayStartupSettings settings,
    TestStartupAuthority& authority)
{
    auto const scope = settings.fence.scope;
    RecoveryProof::MySqlGatewayStartupSession reader(MySqlCustodyConnection::Connection(handle),
        std::move(settings), authority);
    return RecoveryProof::InspectGatewayStartup(reader, authority, scope);
}

[[maybe_unused]] std::optional<RecoveryProof::CustodyStatusSnapshot> ReadStatus(MYSQL* handle,
    RecoveryProof::MySqlCustodyObserverSettings settings, ClearanceTransaction const& observer,
    TestStatusAuthority& authority, RecoveryProof::ReconciliationAttempt const& attempt)
{
    auto const fence = settings.fence;
    RecoveryProof::MySqlRecoveryStatusSession reader(MySqlCustodyConnection::Connection(handle),
        std::move(settings), observer, authority);
    return reader.ReadPrimaryStatusSnapshot(attempt, fence);
}

[[maybe_unused]] bool OpenWriter(MYSQL* handle, InventoryWriterTransaction const& transaction,
    MySqlCustodySessionSettings settings)
{
    MySqlGrantTransaction writer{MySqlCustodyConnection::Connection(handle)};
    return writer.Begin(transaction, std::move(settings));
}

[[maybe_unused]] RestartGrantMarkerStatus Record(MYSQL* handle, MySqlRestartGrantMarkerSettings settings,
    TestSource& source, RecoveryProof::GatewayRequest const& request, MySqlRestartFenceBinding const& binding,
    MySqlRestartExecutionAuthority const& authority)
{
    return RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection(handle),
        std::move(settings), source, request, binding, authority);
}

[[maybe_unused]] ClearanceStatus Clear(MYSQL* handle, MySqlRestartGrantClearanceSettings settings,
    TestClearanceSource& source, RecoveryProof::GatewayRequest const& request, MySqlRestartFenceBinding const& binding,
    MySqlRestartExecutionAuthority const& authority)
{
    return ClearMySqlRestartGrant(MySqlCustodyConnection::Connection(handle), std::move(settings), source, request,
        binding, authority);
}
}
