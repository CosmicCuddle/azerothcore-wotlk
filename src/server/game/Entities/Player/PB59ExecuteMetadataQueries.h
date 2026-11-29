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
}

// Standalone diagnostic only: consumes a fresh, exclusively owned connection
// already authenticated by the caller. Always closes it, including on success.
// A match is NOT a reusable schema attestation or proof of endpoint identity,
// stable DDL, snapshot consistency, custody or permission to release a hold.
[[nodiscard]] inline bool InspectDedicatedReadbackMetadata(OwnedReadbackConnection connection,
    unsigned long thread, std::string_view expectedSchema) noexcept
{
    // Move into a local so close occurs inside the call, before the result
    // is observed, even if the caller passed a temporary owner.
    auto owned = std::move(connection);
    using namespace QueryExecutionDetail;
    using MetadataExecutionDetail::Capture;
    try
    {
        if (expectedSchema.empty() || !SameConnection(owned.get(), thread))
            return false;
        auto plan = BuildMetadataQueryPlan();
        auto tables = Capture(owned.get(), thread, plan.tables, MetadataTablesProjection, MetadataTableRows);
        if (!tables)
            return false;
        auto columns = Capture(owned.get(), thread, plan.columns, MetadataColumnsProjection, MetadataColumnRows);
        if (!columns)
            return false;
        auto primary = Capture(owned.get(), thread, plan.primary, MetadataPrimaryProjection, MetadataPrimaryRows);
        if (!primary)
            return false;
        return ValidateCapturedMetadata(expectedSchema, *tables, *columns, *primary) && SameConnection(owned.get(), thread);
    }
    catch (...)
    {
        return false;
    }
}
}
