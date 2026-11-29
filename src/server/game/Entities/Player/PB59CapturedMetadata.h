#pragma once

#include "PB59CompleteReadbackResult.h"
#include "PB59MetadataQueryPlan.h"
#include "PB59ReadbackMetadata.h"

namespace PB59::Recovery::ReadbackWire
{
namespace CapturedMetadataDetail
{
// Views are confined to the synchronous validation call and never escape.
template<std::size_t N>
[[nodiscard]] bool ValidRow(typename CompleteReadbackResult<N>::OwnedRow const& row,
    std::array<MetadataProjection, N> const& projection, std::size_t mandatory) noexcept
{
    for (std::size_t i = 0; i < N; ++i)
        if ((!row[i] && i < mandatory) || (row[i] && row[i]->size() > projection[i].bytes))
            return false;
    return true;
}
inline std::optional<std::string_view> OptionalView(std::optional<std::string> const& value) noexcept
{
    return value ? std::optional<std::string_view>(*value) : std::nullopt;
}
}
// Diagnostic comparison of complete owned result bytes. Actual producer must
// establish result identity, column aliases, binary types and connection
// provenance. This is not authentication, schema stability or release proof.
[[nodiscard]] inline bool ValidateCapturedMetadata(std::string_view schema,
    CompleteReadbackResult<4>& tables, CompleteReadbackResult<8>& columns,
    CompleteReadbackResult<7>& primary) noexcept
{
    using namespace CapturedMetadataDetail;
    // Consume every capture, even if another capture has failed or was taken.
    auto t = tables.Take();
    auto c = columns.Take();
    auto p = primary.Take();
    if (!t || !c || !p || t->size() != MetadataTableRows ||
        c->size() != MetadataColumnRows || p->size() != MetadataPrimaryRows)
        return false;
    std::array<MetadataTable, MetadataTableRows> tv{};
    std::array<MetadataColumn, MetadataColumnRows> cv{};
    std::array<MetadataPrimary, MetadataPrimaryRows> pv{};
    for (std::size_t i = 0; i < tv.size(); ++i)
    {
        auto const& row = (*t)[i];
        if (!ValidRow(row, MetadataTablesProjection, 4))
            return false;
        tv[i] = {*row[0], *row[1], *row[2], *row[3]};
    }
    for (std::size_t i = 0; i < cv.size(); ++i)
    {
        auto const& row = (*c)[i];
        if (!ValidRow(row, MetadataColumnsProjection, 7))
            return false;
        cv[i] = {*row[0], *row[1], *row[2], *row[3], *row[4], *row[5], *row[6], OptionalView(row[7])};
    }
    for (std::size_t i = 0; i < pv.size(); ++i)
    {
        auto const& row = (*p)[i];
        if (!ValidRow(row, MetadataPrimaryProjection, 6))
            return false;
        pv[i] = {*row[0], *row[1], *row[2], *row[3], *row[4], *row[5], OptionalView(row[6])};
    }
    return MatchesReadbackMetadata(schema, tv, cv, pv);
}
}
