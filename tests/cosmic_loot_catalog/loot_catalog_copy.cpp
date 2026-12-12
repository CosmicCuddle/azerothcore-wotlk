/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright
 * information.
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
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <list>
#include <set>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

using uint8 = std::uint8_t;
using uint16 = std::uint16_t;
using uint32 = std::uint32_t;
using int32 = std::int32_t;
using int64 = std::int64_t;

class Condition;
class LootStore;
class LootTemplate;
class Player;
struct Loot;
struct LootItem;

#include "LootCatalogFixture.inc"

struct LootCatalogFixture
{
    static LootTemplate& AddTemplate(LootStore& store, uint32 entry)
    {
        LootTemplate*& loot = store.m_LootTemplates[entry];
        if (!loot)
            loot = new LootTemplate;
        return *loot;
    }
};

namespace
{
static_assert(
    std::is_same_v<decltype(std::declval<LootStore const&>().CopyCatalogRows()), std::vector<LootCatalogRow>>);

using Row = std::tuple<uint32, uint32, uint32>;

unsigned checks = 0;
unsigned failures = 0;

void Check(bool condition, char const* label)
{
    ++checks;
    if (condition)
        return;

    ++failures;
    std::cerr << label << '\n';
}

void Add(LootTemplate& loot, uint32 item, int32 reference = 0, float chance = 10.0f, uint8 group = 0)
{
    loot.AddEntry(new LootStoreItem(item, reference, chance, false, 1, group, 1, 1));
}

bool HasRows(std::vector<LootCatalogRow> const& rows, std::initializer_list<Row> expected)
{
    std::vector<Row> actual;
    for (auto const& row : rows)
        actual.emplace_back(row.entry, row.item, row.reference);
    return std::ranges::is_permutation(actual, expected);
}

void TestEmptyAndOwnedRows()
{
    std::vector<LootCatalogRow> snapshot;
    {
        LootStore store("test", "entry", true);
        Check(std::as_const(store).CopyCatalogRows().empty(), "An empty store should copy zero rows");
        auto& loot = LootCatalogFixture::AddTemplate(store, 11);
        Check(std::as_const(store).CopyCatalogRows().empty(), "A template with zero entries should copy zero rows");

        Add(loot, 31);
        snapshot = std::as_const(store).CopyCatalogRows();
        Check(HasRows(snapshot, {{11, 31, 0}}), "An ungrouped item should preserve its template and item IDs");
        if (!snapshot.empty())
            snapshot.front().item = 99;
        Check(HasRows(std::as_const(store).CopyCatalogRows(), {{11, 31, 0}}), "Editing a copy must preserve the store");
    }
    Check(HasRows(snapshot, {{11, 99, 0}}), "An owned copy should survive destruction of its store");
}

void TestGroupedRowsAndReferenceEdges()
{
    LootStore creature("creature", "entry", true);
    auto& first = LootCatalogFixture::AddTemplate(creature, 11);
    auto& second = LootCatalogFixture::AddTemplate(creature, 12);
    Add(first, 31, 0, 15.0f, 1);
    Add(first, 32, 0, 0.0f, 1);
    // Repeat the item in a second group, leaving unpopulated group slots between them.
    Add(first, 32, 0, 0.0f, 4);
    Add(first, 41, -401, 10.0f, 4);
    Add(first, 41, -401, 0.0f, 4);
    Add(second, 42, 401);
    Add(second, 43, std::numeric_limits<int32>::min());

    std::initializer_list<Row> const expected{{11, 31, 0},   {11, 32, 0},   {11, 32, 0},          {11, 41, 401},
                                              {11, 41, 401}, {12, 42, 401}, {12, 43, 2147483648u}};
    auto const creatureRows = std::as_const(creature).CopyCatalogRows();
    Check(HasRows(creatureRows, expected), "Group members and reference edges should preserve IDs and multiplicity");

    LootStore references("reference", "entry", false);
    auto& outer = LootCatalogFixture::AddTemplate(references, 401);
    auto& inner = LootCatalogFixture::AddTemplate(references, 402);
    Add(outer, 51);
    Add(outer, 52, 402, 0.0f, 3);
    Add(inner, 61, 0, 0.0f, 1);
    Check(HasRows(std::as_const(references).CopyCatalogRows(), {{401, 51, 0}, {401, 52, 402}, {402, 61, 0}}),
          "Nested reference templates should keep their own roots and outbound edges");
    Check(HasRows(std::as_const(creature).CopyCatalogRows(), expected),
          "Copying the reference store should preserve the creature store's unexpanded edges");
}
} // namespace

int main()
{
    TestEmptyAndOwnedRows();
    TestGroupedRowsAndReferenceEdges();
    std::cout << checks - failures << '/' << checks << " Core loot catalog extraction checks passed\n";
    return failures ? 1 : 0;
}
