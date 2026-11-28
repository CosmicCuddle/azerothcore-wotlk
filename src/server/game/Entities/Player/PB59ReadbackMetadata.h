#pragma once

#include "PB59ReadbackSchemaContract.h"
#include <optional>

namespace PB59::Recovery::ReadbackWire
{
// Typed projections of future INFORMATION_SCHEMA TABLES, COLUMNS and
// STATISTICS reads. All non-optional fields must be non-NULL at capture.
// Complete row sets, provenance, SQL result validation and schema stability
// are obligations of the future producer, not established by this helper.
struct MetadataTable
{
    std::string_view schema, table, tableType, engine;
};
struct MetadataColumn
{
    std::string_view schema, table, name, dataType, columnType, isNullable, extra;
    std::optional<std::string_view> charset;
};
struct MetadataPrimary
{
    std::string_view schema, table, index, sequence, nonUnique, column;
    std::optional<std::string_view> subPart;
};
namespace MetadataDetail
{
inline std::optional<SchemaColumn> Normalize(MetadataColumn const& row) noexcept
{
    if (row.name.empty() || !row.extra.empty() || (row.isNullable != "YES" && row.isNullable != "NO"))
        return std::nullopt;
    bool isUnsigned = false;
    if (row.dataType == "int" || row.dataType == "tinyint" || row.dataType == "smallint")
    {
        if (row.charset)
            return std::nullopt;
        auto type = row.columnType;
        if (type.ends_with(" unsigned"))
        {
            isUnsigned = true;
            type.remove_suffix(9);
        }
        // Accept no display width (modern MySQL) or the standard legacy
        // widths for these exact signedness/type combinations. No zerofill.
        auto legacy = row.dataType == "int" ? (isUnsigned ? "int(10)" : "int(11)") :
            row.dataType == "tinyint" ? (isUnsigned ? "tinyint(3)" : "tinyint(4)") :
            (isUnsigned ? "smallint(5)" : "smallint(6)");
        if (type != row.dataType && type != legacy)
            return std::nullopt;
    }
    else if (row.dataType == "text" || row.dataType == "tinytext")
    {
        if (row.columnType != row.dataType || !row.charset || *row.charset != "utf8mb4")
            return std::nullopt;
    }
    else
        return std::nullopt;
    return SchemaColumn{row.name, row.dataType, row.charset.value_or(std::string_view{}),
        isUnsigned, row.isNullable == "YES", false};
}
}
// No dynamic allocation, no truncation, no filtering out unexpected rows.
// Every row must belong to exactly one of the three expected tables.
[[nodiscard]] inline bool MatchesReadbackMetadata(std::string_view schema,
    std::span<MetadataTable const> tables, std::span<MetadataColumn const> columns,
    std::span<MetadataPrimary const> primary) noexcept
{
    using namespace SchemaContractDetail;
    if (schema.empty() || tables.size() != 3 || columns.size() != 22 || primary.size() != 3)
        return false;
    std::array<SchemaTable, 3> normalized{};
    std::array<std::array<SchemaColumn, 14>, 3> storage{};
    std::array<std::string_view, 3> keys{};
    std::array<std::size_t, 3> counts{};
    std::array<bool, 3> seenTable{}, seenKey{};
    auto lookup = [&](std::string_view rowSchema, std::string_view table) noexcept -> std::size_t
    {
        if (rowSchema == schema)
            for (std::size_t i = 0; i < Expected.size(); ++i)
                if (table == Expected[i].name)
                    return i;
        return Expected.size();
    };
    for (auto const& row : tables)
    {
        auto i = lookup(row.schema, row.table);
        if (i >= Expected.size() || seenTable[i])
            return false;
        seenTable[i] = true;
        normalized[i] = {row.table, row.schema, row.engine, row.tableType == "BASE TABLE", {}, {}};
    }
    for (auto const& row : columns)
    {
        auto i = lookup(row.schema, row.table);
        if (i >= Expected.size() || counts[i] >= Expected[i].columns.size())
            return false;
        auto column = MetadataDetail::Normalize(row);
        if (!column)
            return false;
        storage[i][counts[i]++] = *column;
    }
    for (auto const& row : primary)
    {
        auto i = lookup(row.schema, row.table);
        if (i >= Expected.size() || seenKey[i] || row.index != "PRIMARY" || row.sequence != "1" ||
            row.nonUnique != "0" || row.subPart || row.column.empty())
            return false;
        seenKey[i] = true;
        keys[i] = row.column;
    }
    for (std::size_t i = 0; i < Expected.size(); ++i)
    {
        if (!seenTable[i] || !seenKey[i] || counts[i] != Expected[i].columns.size())
            return false;
        normalized[i].columns = std::span(storage[i]).first(counts[i]);
        normalized[i].primaryKey = std::span(keys).subspan(i, 1);
    }
    return MatchesReadbackSchema(schema, normalized);
}
}
