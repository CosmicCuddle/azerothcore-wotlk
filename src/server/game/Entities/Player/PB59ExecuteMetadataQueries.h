#pragma once

#include "PB59CapturedMetadata.h"
#include "PB59ExecuteReadbackQueries.h"

namespace PB59::Recovery::ReadbackWire
{
namespace MetadataExecutionDetail
{
// Only within the enclosing dedicated owner. Never return a failed or
// partly consumed connection to a pool. Result must be freed before another
// query is sent; check continuity again after destruction.
template<std::size_t N>
[[nodiscard]] std::unique_ptr<CompleteReadbackResult<N>> Capture(MYSQL* connection,
    unsigned long thread, std::string const& sql,
    std::array<MetadataProjection, N> const& projection, std::size_t rowLimit) noexcept
{
    using namespace QueryExecutionDetail;
    if (!SameConnection(connection, thread) || mysql_real_query(connection, sql.data(), static_cast<unsigned long>(sql.size())))
        return {};
    if (!SameConnection(connection, thread))
        return {};
    std::unique_ptr<MYSQL_RES, ResultCloser> result(mysql_store_result(connection));
    if (!result || !SameConnection(connection, thread))
        return {};
    std::array<std::string_view, N> aliases{};
    std::array<std::size_t, N> limits{};
    for (std::size_t i = 0; i < N; ++i)
    {
        aliases[i] = projection[i].name;
        limits[i] = projection[i].bytes;
    }
    auto capture = CaptureBufferedResult(connection, result.get(), aliases, limits, rowLimit);
    result.reset();
    if (!SameConnection(connection, thread))
        return {};
    return capture;
}
// Borrow only inside a dedicated owner's synchronous diagnostic. No
// connection or metadata proof is retained by this helper.
[[nodiscard]] inline bool Inspect(MYSQL* connection, unsigned long thread, std::string_view expectedSchema) noexcept
{
    using namespace QueryExecutionDetail;
    try
    {
        if (expectedSchema.empty() || !SameConnection(connection, thread))
            return false;
        auto plan = BuildMetadataQueryPlan();
        auto tables = Capture(connection, thread, plan.tables, MetadataTablesProjection, MetadataTableRows);
        if (!tables)
            return false;
        auto columns = Capture(connection, thread, plan.columns, MetadataColumnsProjection, MetadataColumnRows);
        if (!columns)
            return false;
        auto primary = Capture(connection, thread, plan.primary, MetadataPrimaryProjection, MetadataPrimaryRows);
        if (!primary)
            return false;
        return ValidateCapturedMetadata(expectedSchema, *tables, *columns, *primary) && SameConnection(connection, thread);
    }
    catch (...)
    {
        return false;
    }
}
}

// Standalone diagnostic only: consumes a fresh, exclusively owned connection
// already authenticated by the caller. Always closes it, including on success.
// A match is NOT a reusable schema attestation or proof of endpoint identity,
// stable DDL, snapshot consistency, custody or permission to release a hold.
[[nodiscard]] inline bool InspectDedicatedReadbackMetadata(OwnedReadbackConnection connection,
    unsigned long thread, std::string_view expectedSchema) noexcept
{
    auto owned = std::move(connection);
    return MetadataExecutionDetail::Inspect(owned.get(), thread, expectedSchema);
}
}
