/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "CatalogLoadStatus.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

using uint8 = std::uint8_t;
using uint32 = std::uint32_t;
using int32 = std::int32_t;

#include "VendorCatalogTypes.inc"

struct Field
{
    std::int64_t value;
    template <typename T> T Get() const { return static_cast<T>(value); }
};

using QueryRows = std::vector<std::vector<Field>>;

struct InterruptedLoad : std::runtime_error
{
    InterruptedLoad() : std::runtime_error("fixture interrupted load") {}
};

struct Result
{
    QueryRows rows;
    bool interrupt = false;
    std::size_t index = 0;

    Field* Fetch() { return rows.at(index).data(); }

    bool NextRow()
    {
        if (interrupt)
            throw InterruptedLoad{};
        return ++index < rows.size();
    }
};

using QueryResult = std::shared_ptr<Result>;
using PreparedQueryResult = QueryResult;

enum Statement
{
    WORLD_SEL_NPC_VENDOR_REF,
    WORLD_INS_NPC_VENDOR,
    WORLD_DEL_NPC_VENDOR
};

struct WorldDatabasePreparedStatement
{
    std::array<uint32, 5> args{};
    void SetData(std::size_t index, uint32 value) { args.at(index) = value; }
};

struct FixtureDatabase
{
    QueryRows ordinary;
    std::unordered_map<uint32, QueryRows> references;
    std::optional<std::uint64_t> reportedOrdinaryRows;
    std::unordered_map<uint32, std::uint64_t> reportedReferenceRows;
    bool interrupt = false;
    unsigned writes = 0;
    WorldDatabasePreparedStatement statement;

    QueryResult QueryWithRowCount(char const*, std::optional<std::uint64_t>* bufferedRows) const
    {
        if (bufferedRows)
            *bufferedRows = reportedOrdinaryRows;
        return ordinary.empty() ? nullptr : std::make_shared<Result>(Result{ordinary, interrupt});
    }

    WorldDatabasePreparedStatement* GetPreparedStatement(Statement) { return &statement; }

    PreparedQueryResult QueryWithRowCount(WorldDatabasePreparedStatement const* stmt,
                                          std::optional<std::uint64_t>* bufferedRows) const
    {
        if (bufferedRows)
        {
            auto const count = reportedReferenceRows.find(stmt->args[0]);
            *bufferedRows = count == reportedReferenceRows.end() ? std::nullopt : std::optional{count->second};
        }
        auto const found = references.find(stmt->args[0]);
        if (found == references.end() || found->second.empty())
            return nullptr;
        return std::make_shared<Result>(Result{found->second});
    }

    void Execute(WorldDatabasePreparedStatement const*) { ++writes; }
};

FixtureDatabase WorldDatabase;

unsigned catalogInvalidations = 0;
void InvalidateCatalogStartupSources() { ++catalogInvalidations; }

struct FixtureCosts : std::unordered_map<uint32, ItemExtendedCostEntry>
{
    ItemExtendedCostEntry const* LookupEntry(uint32 id) const
    {
        auto const found = find(id);
        return found == end() ? nullptr : &found->second;
    }
};

FixtureCosts sItemExtendedCostStore;

struct VendorItemData
{
    std::vector<std::pair<uint32, uint32>> items;

    void Clear() { items.clear(); }
    void AddItem(uint32 item, uint32, uint32, uint32 cost) { items.emplace_back(item, cost); }
    bool RemoveItem(uint32 item)
    {
        return std::erase_if(items, [item](auto const& row) { return row.first == item; }) != 0;
    }
    bool FindItemCostPair(uint32 item, uint32 cost) const
    {
        return std::ranges::find(items, std::pair{item, cost}) != items.end();
    }
};

struct ItemTemplate
{
};
struct Player
{
    void* GetSession() const { return nullptr; }
};

struct ChatHandler
{
    explicit ChatHandler(void*) {}
    template <typename... Args> void PSendSysMessage(Args const&...) {}
};

enum
{
    LANG_ITEM_NOT_FOUND,
    LANG_EXTENDED_COST_NOT_EXIST,
    LANG_ITEM_ALREADY_IN_LIST
};

uint32 getMSTime() { return 0; }
uint32 GetMSTimeDiffToNow(uint32) { return 0; }

template <typename... Args> void IgnoreLog(Args const&...) {}

#define LOG_INFO(...) IgnoreLog(__VA_ARGS__)
#define LOG_WARN(...) IgnoreLog(__VA_ARGS__)
#define LOG_ERROR(...) IgnoreLog(__VA_ARGS__)

void InvalidateCatalogWorldVendorOffer(uint32, uint32) {}

#include "VendorCatalogFixture.inc"

namespace
{
static_assert(
    std::is_same_v<decltype(std::declval<ObjectMgr const&>().CopyOrdinaryVendorCatalog()), OrdinaryVendorCatalog>);
using Items = std::array<uint32, MAX_ITEM_EXTENDED_COST_REQUIREMENTS>;

unsigned checks = 0;
unsigned failures = 0;

void Check(bool pass, char const* what)
{
    ++checks;
    if (!pass)
    {
        ++failures;
        std::cerr << what << '\n';
    }
}

bool HasOffer(std::vector<OrdinaryVendorOffer> const& rows, uint32 seller, uint32 item, uint32 cost,
              std::optional<Items> const& required)
{
    return std::ranges::any_of(rows,
                               [&](auto const& row)
                               {
                                   return row.sellerEntry == seller && row.itemId == item &&
                                          row.extendedCostId == cost && row.requiredItems == required;
                               });
}

bool HasReference(OrdinaryVendorCatalog const& catalog, uint32 seller, uint32 reference, bool available)
{
    return std::ranges::any_of(catalog.referenceQueries,
                               [&](auto const& query)
                               {
                                   return query.sellerEntry == seller && query.referenceId == reference &&
                                          query.resultAvailable == available;
                               });
}

void TestOrdinaryAndEventOffers(ObjectMgr& mgr)
{
    Check(std::as_const(mgr).CopyOrdinaryVendorCatalog().loadState == OrdinaryVendorLoadState::NotLoaded,
          "An unstarted ordinary load needs distinct status");
    sItemExtendedCostStore[7].reqhonorpoints = 25;
    sItemExtendedCostStore[8].reqitem[1] = 901;
    sItemExtendedCostStore[8].reqitem[4] = 902;
    Items const tokens{0, 901, 0, 0, 902};
    WorldDatabase.ordinary = {
        {{10}, {100}, {0}, {0}, {0}},  {{10}, {100}, {0}, {0}, {7}},  {{10}, {100}, {0}, {0}, {0}},
        {{10}, {102}, {0}, {0}, {99}}, {{10}, {103}, {1}, {0}, {0}},  {{10}, {-200}, {0}, {0}, {0}},
        {{20}, {-200}, {0}, {0}, {0}}, {{20}, {-299}, {0}, {0}, {0}},
    };
    WorldDatabase.references[200] = {{{110}, {0}, {0}, {8}}, {{-201}, {0}, {0}, {0}}};
    WorldDatabase.references[201] = {{{111}, {0}, {0}, {7}}, {{112}, {0}, {0}, {99}}, {{-298}, {0}, {0}, {0}}};
    WorldDatabase.references[299] = {};
    mgr.LoadVendors();
    auto snapshot = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(snapshot.loadState == OrdinaryVendorLoadState::RowsObserved && snapshot.offers.size() == 6,
          "The ordinary query should keep all six accepted direct and expanded offers");
    Check(HasOffer(snapshot.offers, 10, 100, 0, Items{}) && HasOffer(snapshot.offers, 10, 100, 7, Items{}),
          "Zero cost ID and an itemless DBC cost must remain distinct for the same offer item");
    Check(HasOffer(snapshot.offers, 10, 110, 8, tokens) && HasOffer(snapshot.offers, 20, 110, 8, tokens),
          "A shared list should keep each real seller and all five item cost slots");
    Check(HasOffer(snapshot.offers, 10, 111, 7, Items{}) && HasOffer(snapshot.offers, 20, 111, 7, Items{}),
          "Each seller must retain the nested reference leaf");
    Check(snapshot.referenceQueries.size() == 7 && HasReference(snapshot, 10, 200, true) &&
              HasReference(snapshot, 20, 200, true) && HasReference(snapshot, 10, 201, true) &&
              HasReference(snapshot, 20, 201, true) && HasReference(snapshot, 10, 298, false) &&
              HasReference(snapshot, 20, 298, false) && HasReference(snapshot, 20, 299, false),
          "Reference lookups should retain each seller, nested result and unavailable list");
    Check(snapshot.rejectedRows == 5 && snapshot.rejectedMissingCosts.size() == 3 &&
              HasOffer(snapshot.rejectedMissingCosts, 10, 102, 99, std::nullopt) &&
              HasOffer(snapshot.rejectedMissingCosts, 10, 112, 99, std::nullopt) &&
              HasOffer(snapshot.rejectedMissingCosts, 20, 112, 99, std::nullopt),
          "Rejected rows must retain missing cost evidence for both direct and expanded inputs");
    auto const* firstVendor = mgr.GetNpcVendorItemList(10);
    auto const* secondVendor = mgr.GetNpcVendorItemList(20);
    Check(firstVendor && firstVendor->items.size() == 4 && secondVendor && secondVendor->items.size() == 2,
          "The existing cache should keep accepted pairs and continue rejecting invalid stock, costs and duplicates");

    unsigned const beforeEvent = catalogInvalidations;
    mgr.AddVendorItem(10, 555, 0, 0, 0, false);
    mgr.AddVendorItem(30, 556, 0, 0, 0, false);
    auto const* eventVendor = mgr.GetNpcVendorItemList(30);
    Check(mgr.RemoveVendorItem(10, 100, false) && eventVendor && eventVendor->FindItemCostPair(556, 0),
          "Event-style calls should still change the gameplay cache");
    auto const afterEvent = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(afterEvent.offers.size() == 6 && HasOffer(afterEvent.offers, 10, 100, 0, Items{}) &&
              !HasOffer(afterEvent.offers, 10, 555, 0, Items{}) && !HasOffer(afterEvent.offers, 30, 556, 0, Items{}),
          "Event additions and removals must not change the ordinary snapshot");
    Check(WorldDatabase.writes == 0, "Reads and event-style operations should perform no persistent writes");
    Check(catalogInvalidations == beforeEvent, "Transient event operations must keep captured ordinary inputs usable");

    std::set<uint32> skip;
    auto const loaded = mgr.LoadReferenceVendor(40, 201, &skip);
    auto const* referenceVendor = mgr.GetNpcVendorItemList(40);
    Check(loaded == 1 && referenceVendor && referenceVendor->FindItemCostPair(111, 7) &&
              std::as_const(mgr).CopyOrdinaryVendorCatalog().referenceQueries.size() == 7,
          "The existing standalone reference loader should update only the gameplay cache");

    snapshot.offers.clear();
    Check(std::as_const(mgr).CopyOrdinaryVendorCatalog().offers.size() == 6, "The snapshot must own its row values");
}

void TestRepeatedAndInterruptedLoads(ObjectMgr& mgr)
{
    WorldDatabase.ordinary = {{{55}, {200}, {0}, {0}, {0}}};
    WorldDatabase.interrupt = true;
    bool interrupted = false;
    try
    {
        mgr.LoadVendors();
    }
    catch (InterruptedLoad const&)
    {
        interrupted = true;
    }
    auto const partial = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(interrupted && partial.loadState == OrdinaryVendorLoadState::Reading && partial.offers.size() == 1 &&
              partial.referenceQueries.empty() && partial.rejectedMissingCosts.empty() &&
              HasOffer(partial.offers, 55, 200, 0, Items{}),
          "An interrupted load should expose only the new attempt and retain incomplete status");

    WorldDatabase.interrupt = false;
    WorldDatabase.ordinary = {};
    mgr.LoadVendors();
    auto const unavailable = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(unavailable.loadState == OrdinaryVendorLoadState::QueryUnavailable && unavailable.offers.empty() &&
              unavailable.referenceQueries.empty() && unavailable.rejectedRows == 0,
          "A null root result must clear the last attempt and stay unknown");

    WorldDatabase.ordinary = {{{60}, {0}, {0}, {0}, {0}}};
    mgr.LoadVendors();
    auto const rejected = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(rejected.loadState == OrdinaryVendorLoadState::RowsObserved && rejected.offers.empty() &&
              rejected.rejectedRows == 1,
          "A query yielding only rejected rows must stay distinct from a null root result");

    WorldDatabase.ordinary = {{{60}, {300}, {0}, {0}, {0}}};
    mgr.LoadVendors();
    auto const next = std::as_const(mgr).CopyOrdinaryVendorCatalog();
    Check(next.loadState == OrdinaryVendorLoadState::RowsObserved && next.offers.size() == 1 &&
              next.referenceQueries.empty() && next.rejectedRows == 0 && HasOffer(next.offers, 60, 300, 0, Items{}),
          "A successful repeat load must replace prior ordinary evidence");
}
void TestAuthoritativeRows(ObjectMgr& mgr)
{
    WorldDatabase.ordinary.clear();
    WorldDatabase.reportedOrdinaryRows = 0;
    mgr.LoadVendors();
    auto const empty = mgr.CopyOrdinaryVendorCatalog();
    Check(empty.loadState == OrdinaryVendorLoadState::EmptyConfirmed && empty.status.IsComplete() &&
              empty.offers.empty(),
          "A driver-confirmed zero count completes an empty load");

    WorldDatabase.ordinary = {{{70}, {-400}, {0}, {0}, {0}}};
    WorldDatabase.reportedOrdinaryRows = 1;
    WorldDatabase.reportedReferenceRows[400] = 0;
    mgr.LoadVendors();
    auto const emptyReference = mgr.CopyOrdinaryVendorCatalog();
    Check(emptyReference.status.IsComplete() && emptyReference.referenceQueries.size() == 1 &&
              emptyReference.referenceQueries.front().status.IsComplete(),
          "A confirmed empty reference is distinct from an unavailable lookup");

    WorldDatabase.reportedReferenceRows[400] = 1;
    mgr.LoadVendors();
    auto const shortReference = mgr.CopyOrdinaryVendorCatalog();
    Check(shortReference.status.IsComplete() && shortReference.referenceQueries.size() == 1 &&
              !shortReference.referenceQueries.front().status.IsComplete(),
          "A short reference result must stay incomplete");

    WorldDatabase.reportedOrdinaryRows = 2;
    mgr.LoadVendors();
    auto const shortRoot = mgr.CopyOrdinaryVendorCatalog();
    Check(!shortRoot.status.IsComplete() && shortRoot.status.visitedRows == 1,
          "A short root result must stay incomplete");

    WorldDatabase.ordinary = {{{70}, {100}, {0}, {0}, {99}}};
    WorldDatabase.reportedOrdinaryRows = 1;
    mgr.LoadVendors();
    auto const rejected = mgr.CopyOrdinaryVendorCatalog();
    Check(!rejected.status.IsComplete() && rejected.status.rejectedRows == 1,
          "A fully read query with a rejected cost must stay incomplete");
}

void TestPersistentEditsInvalidate(ObjectMgr& mgr)
{
    unsigned const initial = catalogInvalidations;
    mgr.AddVendorItem(50, 500, 0, 0, 0, true);
    Check(catalogInvalidations == initial + 1 && WorldDatabase.writes == 1,
          "A persistent add must invalidate and preserve its database operation");
    Check(mgr.RemoveVendorItem(50, 500, true) && catalogInvalidations == initial + 2 && WorldDatabase.writes == 2,
          "A persistent removal must invalidate and preserve its database operation");
}
} // namespace

int main()
{
    ObjectMgr mgr;
    sObjectMgr = &mgr;
    TestOrdinaryAndEventOffers(mgr);
    TestRepeatedAndInterruptedLoads(mgr);
    TestAuthoritativeRows(mgr);
    TestPersistentEditsInvalidate(mgr);
    std::cout << checks - failures << '/' << checks << " Core vendor catalog capture checks passed\n";
    return failures ? 1 : 0;
}
