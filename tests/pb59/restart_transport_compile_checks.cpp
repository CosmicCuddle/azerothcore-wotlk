#include "PB59MySqlRestartGrantClearance.h"
#include "PB59MySqlGrantTransaction.h"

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

static_assert(RestartGrantMarkerTransport<MySqlRestartGrantMarkerTransport<TestSource>>);
static_assert(RestartGrantClearanceTransport<RestartGrantDetail::MySqlRestartGrantClearanceTransport<TestClearanceSource>>);
static_assert(!MySqlRestartGrantClearanceSource<TestSource>);
static_assert(!MySqlRestartGrantSource<TestClearanceSource>);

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
    TestSource& source, RestartGrantMarkerRequest request)
{
    return RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection(handle),
        std::move(settings), source, request);
}

[[maybe_unused]] ClearanceStatus Clear(MYSQL* handle, MySqlRestartGrantClearanceSettings settings,
    TestClearanceSource& source, RestartGrantClearanceRequest request)
{
    return ClearMySqlRestartGrant(MySqlCustodyConnection::Connection(handle), std::move(settings), source, request);
}
}
