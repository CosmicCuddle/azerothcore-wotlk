#include "PB59MySqlRestartGrantClearance.h"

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
