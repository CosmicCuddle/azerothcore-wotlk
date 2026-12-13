/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogLoadStatus.h"
#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <vector>

using uint8 = std::uint8_t;
using uint16 = std::uint16_t;
using uint32 = std::uint32_t;
using uint64 = std::uint64_t;

#include "StartupCatalogTypes.inc"

void InvalidateCatalogStartupSources();
unsigned worldInvalidations = 0;
void InvalidateCatalogWorldSources() { ++worldInvalidations; }

struct LootStore
{
    CatalogLoadStatus status;
    std::vector<LootCatalogRow> rows;
    bool invalidateOnCopy = false;

    CatalogLoadStatus GetCatalogLoadStatus() const { return status; }
    std::vector<LootCatalogRow> CopyCatalogRows() const
    {
        if (invalidateOnCopy)
            InvalidateCatalogStartupSources();
        return rows;
    }
};

LootStore LootTemplates_Creature, LootTemplates_Gameobject, LootTemplates_Item, LootTemplates_Reference;

struct ObjectMgr
{
    TrainerCatalogLoadStatus trainerStatus;
    OrdinaryVendorCatalog vendor;
    std::vector<CreatureDefaultTrainerCatalogEntry> trainers;

    TrainerCatalogLoadStatus GetTrainerCatalogLoadStatus() const { return trainerStatus; }
    OrdinaryVendorCatalog CopyOrdinaryVendorCatalog() const { return vendor; }
    std::vector<CreatureDefaultTrainerCatalogEntry> CopyCreatureDefaultTrainerCatalog() const { return trainers; }
};

ObjectMgr mgr;
ObjectMgr* const sObjectMgr = &mgr;

#include "StartupCatalogFixture.inc"

namespace
{
unsigned checks = 0;
unsigned failures = 0;

void Check(bool pass, char const* label)
{
    ++checks;
    if (!pass)
    {
        ++failures;
        std::cerr << label << '\n';
    }
}

CatalogLoadStatus Complete(uint64 rows = 0) { return {rows, rows, 0, true}; }

bool Captured()
{
    CaptureCatalogStartupSources();
    return bool(GetCatalogStartupSources());
}

void TestVerifiedCapture()
{
    Check(!Captured(), "Unstarted sources must leave the snapshot unavailable");
    LootTemplates_Creature.status = Complete();
    LootTemplates_Gameobject.status = Complete();
    LootTemplates_Item.status = Complete();
    LootTemplates_Reference.status = Complete();
    mgr.trainerStatus = {Complete(), Complete(), Complete()};
    mgr.vendor.status = Complete();
    Check(Captured(), "Confirmed empty sources should publish an owned empty input snapshot");

    LootTemplates_Creature = {Complete(1), {{1, 100, 100}}};
    LootTemplates_Reference = {Complete(2), {{100, 200, 200}, {200, 901, 0}}};
    mgr.vendor.status = Complete(1);
    mgr.vendor.offers = {{10, 700, 12, std::array<uint32, MAX_ITEM_EXTENDED_COST_REQUIREMENTS>{901}}};
    mgr.trainerStatus = {Complete(1), Complete(), Complete(1)};
    mgr.trainers = {{10, 30, std::vector<uint32>{}}};

    Check(Captured(), "Known nested references, vendor costs and empty trainer spells must publish");
    auto const held = GetCatalogStartupSources();
    Check(held && held->creatureLoot.size() == 1 && held->referenceLoot.size() == 2 &&
              held->ordinaryVendorOffers.size() == 1 && held->trainerBindings.size() == 1,
          "A verified snapshot must hold all of its values together");

    InvalidateCatalogStartupSources();
    LootTemplates_Creature.rows.clear();
    Check(!GetCatalogStartupSources() && held && held->creatureLoot.size() == 1,
          "Invalidation clears the current snapshot while retained owned evidence survives");
    LootTemplates_Creature.rows = {{1, 100, 100}};
}

void TestIncompletenessAndInvalidation()
{
    mgr.vendor.referenceQueries.push_back({10, 42, false, {}});
    Check(!Captured(), "An unavailable ordinary reference blocks publication");
    mgr.vendor.referenceQueries.front().status = Complete();
    Check(!Captured(), "An empty query does not prove that the referenced vendor list exists");
    mgr.vendor.referenceQueries.clear();
    mgr.vendor.offers.front().requiredItems.reset();
    Check(!Captured(), "An unresolved nonzero cost blocks publication");
    mgr.vendor.offers.front().requiredItems.emplace();
    Check(Captured(), "A resolved itemless nonzero cost permits publication");

    mgr.trainers.front().spellIds.reset();
    Check(!Captured(), "A dangling trainer definition blocks publication");
    mgr.trainers.front().spellIds.emplace();
    LootTemplates_Reference.rows.back().entry = 300;
    Check(!Captured(), "A dangling nested loot reference blocks publication");
    LootTemplates_Reference.rows.back().entry = 200;
    LootTemplates_Item.status = {2, 1, 0, true};
    Check(!Captured(), "A short successful-looking result blocks publication");
    LootTemplates_Item.status = Complete();

    LootTemplates_Creature.invalidateOnCopy = true;
    Check(!Captured(), "Invalidation during capture prevents stale source publication");
    LootTemplates_Creature.invalidateOnCopy = false;
    Check(Captured(), "A fresh stable capture can publish a new generation");
}
} // namespace

int main()
{
    TestVerifiedCapture();
    if (!failures)
        TestIncompletenessAndInvalidation();
    std::cout << checks - failures << '/' << checks << " Core catalogue startup source checks passed\n";
    return failures ? 1 : 0;
}
