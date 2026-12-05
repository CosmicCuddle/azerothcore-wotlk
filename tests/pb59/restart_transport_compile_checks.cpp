#include "PB59MySqlRestartGrantMarker.h"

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

static_assert(RestartGrantMarkerTransport<MySqlRestartGrantMarkerTransport<TestSource>>);

[[maybe_unused]] RestartGrantMarkerStatus Record(MYSQL* handle, MySqlRestartGrantMarkerSettings settings,
    TestSource& source, RestartGrantMarkerRequest request)
{
    return RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection(handle),
        std::move(settings), source, request);
}
}
