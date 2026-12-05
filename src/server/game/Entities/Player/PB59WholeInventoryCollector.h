#pragma once

#include "PB59CompleteReadbackResult.h"
#include "PB59ReadbackQueryPlan.h"
#include "PB59ReadbackRowDecoder.h"
#include "PB59WholeInventoryClearance.h"
#include <ranges>

namespace PB59::Custody::InventoryCollector
{
using namespace Recovery::ReadbackWire;

inline constexpr std::size_t PageSize = MaximumReadbackItems;
// A corrupt owner, custom inventory layout or oversized manifest must fail
// without consuming unbounded memory. This bounds the union, not a single page.
inline constexpr std::size_t MaximumKeys = 4096;

enum class ReadMode { SharedLock, ConsistentSnapshot };

template<std::size_t N>
std::string Select(std::array<QueryColumn, N> const& columns, std::string_view table, std::string_view predicate,
    std::string_view schemaPrefix, ReadMode mode = ReadMode::SharedLock)
{
    std::string sql = "SELECT ";
    char const* separator = "";
    for (auto const& column : columns)
    {
        sql += separator;
        separator = ",";
        sql += "SUBSTRING(CAST(`";
        sql += column.name;
        sql += "` AS BINARY),1,";
        QueryPlanDetail::Decimal(sql, column.bytes + 1);
        sql += ") AS `";
        sql += column.name;
        sql += '`';
    }
    sql += " FROM ";
    sql += schemaPrefix;
    sql += table;
    sql += " WHERE ";
    sql += predicate;
    sql += " LIMIT ?";
    if (mode == ReadMode::SharedLock)
        sql += " FOR SHARE NOWAIT";
    return sql;
}

inline std::string KeyPredicate(std::string_view column, std::size_t count)
{
    std::string predicate(column);
    predicate += " IN (?";
    for (std::size_t index = 1; index < count; ++index)
        predicate += ",?";
    predicate += ')';
    return predicate;
}

template<std::size_t N>
std::array<Cell, N> Views(typename CompleteReadbackResult<N>::OwnedRow const& row)
{
    std::array<Cell, N> cells;
    for (std::size_t index = 0; index < N; ++index)
        if (row[index])
            cells[index].emplace(*row[index]);
    return cells;
}

template<class Reader, class Row, class Decode, std::size_t N>
bool ReadItems(Reader& reader, std::string_view table, std::string_view key, std::span<std::uint64_t const> keys,
    std::array<QueryColumn, N> const& columns, std::vector<Row>& output, std::uint32_t Row::* member, Decode decode,
    std::string_view schemaPrefix)
{
    std::vector<std::uint64_t> parameters(keys.begin(), keys.end());
    parameters.push_back(keys.size() + 1);
    auto rows = reader.Query(Select(columns, table, KeyPredicate(key, keys.size()), schemaPrefix),
        columns, parameters, keys.size());
    if (!rows)
        return false;

    for (auto const& row : *rows)
    {
        auto decoded = decode(Views<N>(row));
        if (!decoded || !std::ranges::binary_search(keys, (*decoded).*member))
            return false;
        output.push_back(std::move(*decoded));
    }
    return true;
}

template<class Reader>
bool ReadOwner(Reader& reader, std::uint32_t owner, std::vector<Recovery::InventoryReadbackLink>& output,
    std::string_view schemaPrefix)
{
    // Qualify the numeric sort key. ORDER BY item could select the binary
    // projection alias and sort 10 before 2, breaking keyset pagination.
    auto const first = Select(LinkProjection, "character_inventory", "guid = ? ORDER BY character_inventory.item",
        schemaPrefix);
    auto const next = Select(LinkProjection, "character_inventory",
        "guid = ? AND item > ? ORDER BY character_inventory.item", schemaPrefix);
    std::uint64_t cursor = 0;
    for (;;)
    {
        auto rows = cursor
            ? reader.Query(next, LinkProjection, std::array<std::uint64_t, 3>{owner, cursor, PageSize}, PageSize)
            : reader.Query(first, LinkProjection, std::array<std::uint64_t, 2>{owner, PageSize}, PageSize);
        if (!rows || output.size() + rows->size() > MaximumKeys)
            return false;
        for (auto const& row : *rows)
        {
            auto decoded = Detail::Link(Views<4>(row));
            if (!decoded || decoded->owner != owner || decoded->item <= cursor)
                return false;
            cursor = decoded->item;
            output.push_back(*decoded);
        }
        if (rows->size() < PageSize)
            return true;
    }
}

struct ReferenceQuery
{
    std::string_view table, key;
};

inline constexpr std::array OwnershipReferences{
    ReferenceQuery{"mail_items", "item_guid"}, ReferenceQuery{"auctionhouse", "itemguid"},
    ReferenceQuery{"guild_bank_item", "item_guid"}, ReferenceQuery{"recovery_item", "ItemGuid"}};
inline constexpr std::array AuxiliaryReferences{
    ReferenceQuery{"item_refund_instance", "item_guid"}, ReferenceQuery{"item_soulbound_trade_data", "itemGuid"},
    ReferenceQuery{"item_loot_storage", "containerGUID"}, ReferenceQuery{"character_inventory", "bag"}};

template<class Reader>
bool ReadReference(Reader& reader, ReferenceQuery source, std::span<std::uint64_t const> keys,
    std::string_view filter, std::optional<std::uint32_t> owner, std::vector<std::uint32_t>& references,
    std::string_view schemaPrefix)
{
    std::array const column{QueryColumn{source.key, 20}};
    auto predicate = keys.empty() ? std::string("1 = 0") : KeyPredicate(source.key, keys.size());
    predicate += filter;
    std::vector<std::uint64_t> parameters(keys.begin(), keys.end());
    if (owner)
        parameters.push_back(*owner);
    parameters.push_back(1);
    auto rows = reader.Query(Select(column, source.table, predicate, schemaPrefix), column, parameters, 1);
    if (!rows)
        return false;
    if (rows->empty())
        return true;

    std::uint64_t key = 0;
    if (!Integer(Views<1>(rows->front())[0], key) || !std::ranges::binary_search(keys, key))
        return false;

    references.push_back(static_cast<std::uint32_t>(key));
    return true;
}

template<class Reader>
bool ReadReferences(Reader& reader, std::span<std::uint64_t const> keys, std::vector<std::uint64_t>& unlinked,
    std::uint32_t owner, std::vector<std::uint32_t>& references,
    std::string_view schemaPrefix)
{
    for (auto const& source : OwnershipReferences)
        if (!ReadReference(reader, source, keys, {}, {}, references, schemaPrefix))
            return false;
    if (!keys.empty() &&
        !ReadReference(reader, {"character_inventory", "bag"}, keys, " AND guid <> ?", owner, references, schemaPrefix))
        return false;

    // Metadata can legitimately exist for carried items. For an unlinked key it
    // is a durable trace and must prevent an assertion that the grant is absent.
    if (unlinked.empty())
        return true;
    for (auto const& source : AuxiliaryReferences)
        if (!ReadReference(reader, source, unlinked, {}, {}, references, schemaPrefix))
            return false;
    for (auto& key : unlinked)
        key |= Recovery::InventoryComparisonDetail::ItemPrefix;
    return ReadReference(reader, {"character_aura", "itemGuid"}, unlinked, {}, {}, references, schemaPrefix);
}

template<class Reader>
std::optional<WholeInventoryObservation> Collect(Reader& reader, std::uint32_t owner,
    std::span<std::uint32_t const> requested, std::string_view schemaPrefix = {})
{
    if (!owner || requested.size() > MaximumKeys || std::ranges::find(requested, 0u) != requested.end())
        return std::nullopt;

    std::vector<Recovery::InventoryReadbackLink> ownerLinks;
    if (!ReadOwner(reader, owner, ownerLinks, schemaPrefix))
        return std::nullopt;
    std::set<std::uint64_t> distinct(requested.begin(), requested.end());
    for (auto const& link : ownerLinks)
        distinct.insert(link.item);
    if (distinct.size() > MaximumKeys)
        return std::nullopt;

    std::vector<std::uint64_t> keys(distinct.begin(), distinct.end());
    WholeInventoryObservation result;
    for (auto remaining = std::span<std::uint64_t const>(keys); !remaining.empty();)
    {
        auto const page = remaining.first(std::min(remaining.size(), PageSize));
        auto const firstLink = result.rows.links.size();
        if (!ReadItems(reader, "character_inventory", "item", page, LinkProjection, result.rows.links,
                &Recovery::InventoryReadbackLink::item, Detail::Link, schemaPrefix) ||
            !ReadItems(reader, "item_instance", "guid", page, InstanceProjection, result.rows.instances,
                &Recovery::InventoryReadbackInstance::guid, Detail::Instance, schemaPrefix) ||
            !ReadItems(reader, "character_gifts", "item_guid", page, GiftProjection, result.rows.gifts,
                &Recovery::InventoryReadbackGift::item, Detail::Gift, schemaPrefix))
            return std::nullopt;

        auto const links = std::span(result.rows.links).subspan(firstLink);
        std::vector<std::uint64_t> unlinked;
        for (auto key : page)
            if (std::ranges::find(links, key, &Recovery::InventoryReadbackLink::item) == links.end())
                unlinked.push_back(key);
        if (!ReadReferences(reader, page, unlinked, owner, result.externalReferences, schemaPrefix))
            return std::nullopt;
        remaining = remaining.subspan(page.size());
    }

    // Even empty custody needs the required schema. A missing custom ItemGuid
    // column and an empty reference set must produce distinct outcomes.
    std::vector<std::uint64_t> noKeys;
    if (keys.empty() && !ReadReferences(reader, {}, noKeys, owner, result.externalReferences, schemaPrefix))
        return std::nullopt;

    std::ranges::sort(result.rows.links, {}, &Recovery::InventoryReadbackLink::item);
    auto observed = result.rows.links | std::views::filter([owner](auto const& link)
    {
        return link.owner == owner;
    });
    if (!std::ranges::equal(ownerLinks, observed, [](auto const& left, auto const& right)
        {
            return WholeInventoryDetail::Columns(left) == WholeInventoryDetail::Columns(right);
        }))
        return std::nullopt;
    return result;
}
}
