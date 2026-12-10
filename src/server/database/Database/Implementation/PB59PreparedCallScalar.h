#pragma once

#include "MySQLWorkaround.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>

namespace PB59::Custody
{
// Consume an already executed, fixed prepared CALL. The owning lease must
// invalidate and close on every failure, and must reattest the physical
// thread, session and authority before any subsequent operation. This helper
// does not execute SQL, authorize a mutation, commit, or release custody.
// The caller must own both handles exclusively on the same physical session.
[[nodiscard]] inline std::optional<std::uint64_t> ReadPreparedCallScalar(
    MYSQL* connection, MYSQL_STMT* statement, std::uint64_t connectionId) noexcept
{
    auto const healthy = [&]() noexcept
    {
        return connection && statement && connectionId &&
            mysql_thread_id(connection) == connectionId &&
            (connection->server_status & SERVER_STATUS_IN_TRANS) &&
            !(connection->server_status & SERVER_STATUS_IN_TRANS_READONLY) &&
            !mysql_errno(connection) && !mysql_stmt_errno(statement) &&
            !mysql_warning_count(connection);
    };
    if (!healthy() || mysql_stmt_field_count(statement) != 1)
        return std::nullopt;

    // Reject missing metadata and implicit numeric/string conversions.
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> metadata(
        mysql_stmt_result_metadata(statement), &mysql_free_result);
    if (!metadata || mysql_num_fields(metadata.get()) != 1)
        return std::nullopt;
    auto const* field = mysql_fetch_fields(metadata.get());
    if (!field || field->type != MYSQL_TYPE_LONGLONG || !(field->flags & UNSIGNED_FLAG) || !healthy())
        return std::nullopt;
    metadata.reset();

    std::uint64_t value = 0;
    MYSQL_BIND output{};
    using BindFlag = std::remove_pointer_t<decltype(output.is_null)>;
    BindFlag isNull = false, error = false;
    output.buffer_type = MYSQL_TYPE_LONGLONG;
    output.buffer = &value;
    output.is_unsigned = true;
    output.is_null = &isNull;
    output.error = &error;
    if (mysql_stmt_bind_result(statement, &output) || !healthy() ||
        mysql_stmt_fetch(statement) != 0 || isNull || error || !healthy())
        return std::nullopt;
    auto const scalar = value;
    // Fetch at most two rows. Do not buffer an unbounded unexpected result.
    if (mysql_stmt_fetch(statement) != MYSQL_NO_DATA || !healthy() ||
        mysql_stmt_free_result(statement) || !healthy())
        return std::nullopt;

    // A prepared CALL must finish with exactly one status, not another row set.
    if (mysql_stmt_next_result(statement) != 0 || !healthy() ||
        mysql_stmt_field_count(statement) != 0)
        return std::nullopt;
    if (mysql_stmt_next_result(statement) != -1 || !healthy() || mysql_more_results(connection))
        return std::nullopt;
    return scalar;
}
}
