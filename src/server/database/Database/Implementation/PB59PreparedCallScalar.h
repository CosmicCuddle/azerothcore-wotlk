#pragma once

#include "MySQLWorkaround.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace PB59::Custody
{
// Stable storage for a single prepared CALL. The exclusive statement/connection
// owner must declare this before its handles (or otherwise keep it alive until
// both handles are closed), including all error paths. No reusing or moving a
// bound buffer. This is response parsing, not authorization or commit proof.
class PreparedCallScalarStorage final
{
public:
    PreparedCallScalarStorage() = default;
    PreparedCallScalarStorage(PreparedCallScalarStorage const&) = delete;
    PreparedCallScalarStorage& operator=(PreparedCallScalarStorage const&) = delete;
    PreparedCallScalarStorage(PreparedCallScalarStorage&&) = delete;
    PreparedCallScalarStorage& operator=(PreparedCallScalarStorage&&) = delete;

    [[nodiscard]] std::optional<std::uint64_t> Read(
        MYSQL* connection, MYSQL_STMT* statement, std::uint64_t connectionId) noexcept
    {
        if (std::exchange(_attempted, true))
            return std::nullopt;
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

        std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> metadata(
            mysql_stmt_result_metadata(statement), &mysql_free_result);
        if (!metadata || mysql_num_fields(metadata.get()) != 1)
            return std::nullopt;
        auto const* field = mysql_fetch_fields(metadata.get());
        if (!field || field->type != MYSQL_TYPE_LONGLONG || !(field->flags & UNSIGNED_FLAG) || !healthy())
            return std::nullopt;
        metadata.reset();

        _output.buffer_type = MYSQL_TYPE_LONGLONG;
        _output.buffer = &_value;
        _output.is_unsigned = true;
        _output.is_null = &_isNull;
        _output.error = &_error;
        if (mysql_stmt_bind_result(statement, &_output) || !healthy() ||
            mysql_stmt_fetch(statement) != 0 || _isNull || _error || !healthy())
            return std::nullopt;
        auto const scalar = _value;
        if (mysql_stmt_fetch(statement) != MYSQL_NO_DATA || !healthy() ||
            mysql_stmt_free_result(statement) || !healthy())
            return std::nullopt;

        if (mysql_stmt_next_result(statement) != 0 || !healthy() ||
            mysql_stmt_field_count(statement) != 0)
            return std::nullopt;
        if (mysql_stmt_next_result(statement) != -1 || !healthy() || mysql_more_results(connection))
            return std::nullopt;
        // Only the wire response is checked. Same-transaction EVENT_ID and
        // independent definition/authority fence checks belong to the owner.
        return scalar;
    }

private:
    using BindFlag = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;
    std::uint64_t _value = 0;
    BindFlag _isNull = false, _error = false;
    MYSQL_BIND _output{};
    bool _attempted = false;
};
}
