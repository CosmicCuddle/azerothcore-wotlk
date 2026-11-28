#pragma once

#include <array>
#include <span>
#include <string_view>

namespace PB59::Recovery::ReadbackWire
{
// Pure metadata comparison only. The future authenticated producer must bind
// complete metadata to its dedicated connection and independently establish
// schema stability, endpoint/account trust, and custody. No SQL or authority.
struct SchemaColumn
{
    std::string_view name, type, charset;
    bool isUnsigned, nullable, generated;
    bool operator==(SchemaColumn const&) const = default;
};
struct SchemaTable
{
    std::string_view name, schema, engine;
    bool baseTable;
    std::span<SchemaColumn const> columns;
    std::span<std::string_view const> primaryKey;
};
namespace SchemaContractDetail
{
constexpr SchemaColumn Int(std::string_view name, std::string_view type = "int",
    bool isUnsigned = true, bool nullable = false) noexcept
{
    return {name, type, {}, isUnsigned, nullable, false};
}
constexpr SchemaColumn Text(std::string_view name, std::string_view type, bool nullable) noexcept
{
    return {name, type, "utf8mb4", false, nullable, false};
}
inline constexpr std::array Inventory{Int("guid"), Int("bag"), Int("slot", "tinyint"), Int("item")};
inline constexpr std::array Instances{Int("guid"), Int("itemEntry", "int", true, true), Int("owner_guid"),
    Int("creatorGuid"), Int("giftCreatorGuid"), Int("count"), Int("duration", "int", false),
    Text("charges", "tinytext", true), Int("flags", "int", true, true), Text("enchantments", "text", false),
    Int("randomPropertyId", "smallint", false), Int("durability", "smallint"), Int("playedTime"), Text("text", "text", true)};
inline constexpr std::array Gifts{Int("guid"), Int("item_guid"), Int("entry"), Int("flags")};
struct ExpectedTable
{
    std::string_view name, primary;
    std::span<SchemaColumn const> columns;
};
inline constexpr std::array Expected{ExpectedTable{"character_inventory", "item", Inventory},
    ExpectedTable{"item_instance", "guid", Instances}, ExpectedTable{"character_gifts", "item_guid", Gifts}};
}
// Strict pinned baseline: additional columns or alternative key/type layouts
// refuse until reviewed. Order of metadata rows is irrelevant; duplicates fail.
[[nodiscard]] inline bool MatchesReadbackSchema(std::string_view expectedSchema,
    std::span<SchemaTable const> tables) noexcept
{
    using namespace SchemaContractDetail;
    if (expectedSchema.empty() || tables.size() != Expected.size())
        return false;
    for (auto const& expected : Expected)
    {
        SchemaTable const* found = nullptr;
        for (auto const& table : tables)
            if (table.name == expected.name)
            {
                if (found)
                    return false;
                found = &table;
            }
        if (!found || found->schema != expectedSchema || !found->baseTable || found->engine != "InnoDB" ||
            found->primaryKey.size() != 1 || found->primaryKey.front() != expected.primary ||
            found->columns.size() != expected.columns.size())
            return false;
        for (auto const& column : expected.columns)
        {
            unsigned matches = 0;
            for (auto const& actual : found->columns)
                if (actual == column)
                    ++matches;
            if (matches != 1)
                return false;
        }
    }
    return true;
}
}
