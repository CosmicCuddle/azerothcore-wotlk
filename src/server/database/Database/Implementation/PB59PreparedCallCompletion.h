#pragma once

#include "PB59PreparedCallScalar.h"

namespace PB59::Custody
{
// Internal completion primitive for an exclusively owned, already executed
// fixed CALL. The two handles must belong to the same physical connection.
// Reattest must verify the pre-CALL transaction event, session and authority
// fence, not just connection status. This is not an execution or commit API.
// Refusal is uncertain until independently settled; it is not rollback proof.
struct AcceptPreparedCallScalar
{
    bool operator()(std::uint64_t) const noexcept { return true; }
};

template<class ConnectionDeleter, class StatementDeleter, class Reattest,
    class ValidateScalar = AcceptPreparedCallScalar>
[[nodiscard]] std::optional<std::uint64_t> FinishPreparedCallScalar(
    std::unique_ptr<MYSQL, ConnectionDeleter>& connection,
    std::unique_ptr<MYSQL_STMT, StatementDeleter> statement,
    std::uint64_t connectionId, Reattest&& reattest, ValidateScalar validateScalar = {}) noexcept
{
    static_assert(std::is_nothrow_invocable_r_v<bool, Reattest&>);
    static_assert(std::is_nothrow_invocable_r_v<bool, ValidateScalar&, std::uint64_t>);
    PreparedCallScalarStorage storage;
    auto const scalar = storage.Read(connection.get(), statement.get(), connectionId);
    // Close the statement explicitly while its result bindings still live.
    // The unique_ptr is empty even if the C API reports a close failure.
    bool const closed = statement && mysql_stmt_close(statement.release()) == 0;
    auto const healthy = [&]() noexcept
    {
        return connection && connectionId && mysql_thread_id(connection.get()) == connectionId &&
            (connection->server_status & SERVER_STATUS_IN_TRANS) &&
            !(connection->server_status & SERVER_STATUS_IN_TRANS_READONLY) &&
            !mysql_errno(connection.get()) && !mysql_warning_count(connection.get()) &&
            !mysql_more_results(connection.get());
    };
    if (!scalar || !closed || !healthy() || !validateScalar(*scalar) || !reattest() || !healthy())
    {
        // Do not run an application query or COMMIT after a refused response.
        // The enclosing lease must also invalidate its logical state.
        connection.reset();
        return std::nullopt;
    }
    return scalar;
}
}
