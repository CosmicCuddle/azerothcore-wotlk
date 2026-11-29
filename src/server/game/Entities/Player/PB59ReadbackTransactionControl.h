#pragma once

#include "PB59ExecuteReadbackQueries.h"

namespace PB59::Recovery::ReadbackWire::QueryExecutionDetail
{
// Only fixed, non-result transaction-control commands on the dedicated
// connection. Any unexpected result or warning forces the owner to close.
inline bool SnapshotCommand(MYSQL* connection, unsigned long thread, std::string_view sql) noexcept
{
    return SameConnection(connection, thread) &&
        !mysql_real_query(connection, sql.data(), static_cast<unsigned long>(sql.size())) &&
        SameConnection(connection, thread) && mysql_field_count(connection) == 0 &&
        mysql_affected_rows(connection) == 0;
}

[[nodiscard]] inline bool BeginReadOnlySnapshot(MYSQL* connection, unsigned long thread) noexcept
{
    return SnapshotCommand(connection, thread, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") &&
        SnapshotCommand(connection, thread, "START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY");
}
}
