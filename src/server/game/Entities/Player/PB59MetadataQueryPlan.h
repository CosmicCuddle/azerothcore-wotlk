#pragma once

#include <array>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>

namespace PB59::Recovery::ReadbackWire
{
// Fixed diagnostic query plans only. Requires a trusted, exclusively owned
// connection with the expected default schema. DATABASE() is a filter, not
// authentication. No caller-supplied SQL, names, predicates or limits.
struct MetadataProjection
{
    std::string_view name;
    std::size_t bytes;
};
inline constexpr std::array MetadataTablesProjection{
    MetadataProjection{"TABLE_SCHEMA", 256}, MetadataProjection{"TABLE_NAME", 64},
    MetadataProjection{"TABLE_TYPE", 32}, MetadataProjection{"ENGINE", 32}};
inline constexpr std::array MetadataColumnsProjection{
    MetadataProjection{"TABLE_SCHEMA", 256}, MetadataProjection{"TABLE_NAME", 64},
    MetadataProjection{"COLUMN_NAME", 64}, MetadataProjection{"DATA_TYPE", 32},
    MetadataProjection{"COLUMN_TYPE", 64}, MetadataProjection{"IS_NULLABLE", 3},
    MetadataProjection{"EXTRA", 128}, MetadataProjection{"CHARACTER_SET_NAME", 32}};
inline constexpr std::array MetadataPrimaryProjection{
    MetadataProjection{"TABLE_SCHEMA", 256}, MetadataProjection{"TABLE_NAME", 64},
    MetadataProjection{"INDEX_NAME", 64}, MetadataProjection{"SEQ_IN_INDEX", 10},
    MetadataProjection{"NON_UNIQUE", 1}, MetadataProjection{"COLUMN_NAME", 64},
    MetadataProjection{"SUB_PART", 10}};
inline constexpr std::size_t MetadataTableRows = 3, MetadataColumnRows = 22, MetadataPrimaryRows = 3;
struct MetadataQueryPlan
{
    std::string tables, columns, primary;
};
namespace MetadataQueryDetail
{
inline void Decimal(std::string& out, std::size_t value)
{
    char buffer[32];
    auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}
template<std::size_t N>
std::string Select(std::array<MetadataProjection, N> const& projection,
    std::string_view source, std::size_t rows, bool primary)
{
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < N; ++i)
    {
        if (i) sql += ',';
        sql += "SUBSTRING(CAST(`";
        sql += projection[i].name;
        sql += "` AS BINARY),1,";
        Decimal(sql, projection[i].bytes + 1);
        sql += ") AS `";
        sql += projection[i].name;
        sql += '`';
    }
    sql += " FROM `information_schema`.`";
    sql += source;
    sql += "` WHERE CAST(`TABLE_SCHEMA` AS BINARY)=CAST(DATABASE() AS BINARY)"
        " AND CAST(`TABLE_NAME` AS BINARY) IN ('character_inventory','item_instance','character_gifts')";
    if (primary)
        sql += " AND CAST(`INDEX_NAME` AS BINARY)='PRIMARY'";
    sql += " LIMIT ";
    Decimal(sql, rows + 1);
    return sql;
}
}
// One extra row/byte is an overflow sentinel, never accepted by capture.
// Do not filter out malformed types, nullable fields or composite key rows.
// Metadata may change independently of these SELECTs; no stability proof.
[[nodiscard]] inline MetadataQueryPlan BuildMetadataQueryPlan()
{
    using MetadataQueryDetail::Select;
    return {Select(MetadataTablesProjection, "TABLES", MetadataTableRows, false),
        Select(MetadataColumnsProjection, "COLUMNS", MetadataColumnRows, false),
        Select(MetadataPrimaryProjection, "STATISTICS", MetadataPrimaryRows, true)};
}
}
