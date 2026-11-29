#pragma once

#include "PB59ExecuteDecodedReadback.h"
#include "PB59ReadbackTransactionControl.h"

namespace PB59::Recovery::ReadbackWire
{
// Caller must provide a fresh, exclusively owned authenticated connection,
// with no active transaction, verified InnoDB schema and reconnect disabled.
// SET TRANSACTION applies to the next transaction only. A successful START
// does not by itself prove all tables are transactional or writer exclusion.
// No commit or automatic retry; the executor closes the dedicated connection.
[[nodiscard]] inline std::optional<InventoryReadbackRows> ExecuteSnapshotReadback(
    OwnedReadbackConnection connection, unsigned long expectedThread, std::span<std::uint64_t const> items) noexcept
{
    try
    {
        if (!BuildReadbackQueryPlan(items) || items.size() > MaximumOriginals)
            return std::nullopt;
        if (!QueryExecutionDetail::BeginReadOnlySnapshot(connection.get(), expectedThread))
            return std::nullopt;
        return ExecuteDecodedReadback(std::move(connection), expectedThread, items);
    }
    catch (...)
    {
        return std::nullopt;
    }
}
}
