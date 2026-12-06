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
    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const&,
        RestartGrantMarkerRequest const&);
};

struct TestClearanceSource
{
    bool ClearanceLeaseAttested(ClearanceTransaction const&, StoreScope const&) noexcept;
    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const&) noexcept;
    std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(ClearanceTransaction const&,
        RestartGrantClearanceRequest const&);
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
static_assert(!MySqlRestartGrantClearanceSource<TestSource>);
static_assert(!MySqlRestartGrantSource<TestClearanceSource>);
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

[[maybe_unused]] bool BindFencedMarker(MYSQL* handle, MySqlRestartGrantMarkerSettings settings,
    TestSource& source, RecoveryProof::MySqlRecoveryFence& fence,
    RecoveryProof::ExecutionLease const& execution, RecoveryProof::MySqlRecoveryPrimary const& primary)
{
    settings.requirePhysicalFence = true;
    auto const scope = settings.scope;
    MySqlRestartGrantMarkerTransport transport(MySqlCustodyConnection::Connection(handle), std::move(settings), source);
    return transport.BindPhysicalFence(fence, execution, primary) && transport.Open(scope).has_value();
}

[[maybe_unused]] bool OpenWriter(MYSQL* handle, InventoryWriterTransaction const& transaction,
    MySqlCustodySessionSettings settings)
{
    MySqlGrantTransaction writer{MySqlCustodyConnection::Connection(handle)};
    return writer.Begin(transaction, std::move(settings));
}

[[maybe_unused]] RestartGrantMarkerStatus Record(MYSQL* handle, MySqlRestartGrantMarkerSettings settings,
    TestSource& source, RestartGrantMarkerRequest request, MySqlRestartFenceBinding binding)
{
    settings.requirePhysicalFence = true;
    return RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection(handle),
        std::move(settings), source, request, binding);
}

[[maybe_unused]] ClearanceStatus Clear(MYSQL* handle, MySqlRestartGrantClearanceSettings settings,
    TestClearanceSource& source, RestartGrantClearanceRequest request, MySqlRestartFenceBinding binding)
{
    settings.requirePhysicalFence = true;
    return ClearMySqlRestartGrant(MySqlCustodyConnection::Connection(handle), std::move(settings), source, request,
        binding);
}
}
