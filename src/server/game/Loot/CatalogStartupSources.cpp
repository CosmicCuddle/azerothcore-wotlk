/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogStartupSources.h"
#include "CatalogWorldGeneration.h"
#include <algorithm>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace
{
std::mutex snapshotLock;
uint64 snapshotGeneration = 0;
std::shared_ptr<CatalogStartupSources const> startupSources;

uint64 ResetStartupSources()
{
    std::lock_guard lock(snapshotLock);
    startupSources.reset();
    return ++snapshotGeneration;
}

bool ReferencesResolve(CatalogStartupSources const& sources)
{
    std::unordered_set<uint32> targets;
    for (auto const& row : sources.referenceLoot)
        targets.insert(row.entry);

    auto const missing = [&](LootCatalogRow const& row) { return row.reference && !targets.contains(row.reference); };
    for (auto const* rows : {&sources.creatureLoot, &sources.chestLoot, &sources.containerLoot, &sources.referenceLoot})
        if (std::ranges::any_of(*rows, missing))
            return false;

    return true;
}
} // namespace

void CaptureCatalogStartupSources()
{
    InvalidateCatalogWorldSources();
    uint64 const generation = ResetStartupSources();
    for (LootStore const* store :
         {&LootTemplates_Creature, &LootTemplates_Gameobject, &LootTemplates_Item, &LootTemplates_Reference})
        if (!store->GetCatalogLoadStatus().IsComplete())
            return;

    auto const trainers = sObjectMgr->GetTrainerCatalogLoadStatus();
    if (!trainers.definitions.IsComplete() || !trainers.spells.IsComplete() || !trainers.bindings.IsComplete())
        return;

    auto vendor = sObjectMgr->CopyOrdinaryVendorCatalog();
    if (!vendor.status.IsComplete() || vendor.rejectedRows ||
        std::ranges::any_of(vendor.referenceQueries, [](OrdinaryVendorReferenceQuery const& reference)
                            { return !reference.resultAvailable || !reference.status.IsComplete(); }) ||
        std::ranges::any_of(vendor.offers, [](OrdinaryVendorOffer const& offer)
                            { return !offer.sellerEntry || !offer.itemId || !offer.requiredItems; }))
        return;

    auto bindings = sObjectMgr->CopyCreatureDefaultTrainerCatalog();
    if (std::ranges::any_of(bindings, [](CreatureDefaultTrainerCatalogEntry const& binding)
                            { return !binding.creatureEntry || !binding.trainerId || !binding.spellIds; }))
        return;

    CatalogStartupSources sources{
        LootTemplates_Creature.CopyCatalogRows(),
        LootTemplates_Gameobject.CopyCatalogRows(),
        LootTemplates_Item.CopyCatalogRows(),
        LootTemplates_Reference.CopyCatalogRows(),
        std::move(vendor.offers),
        std::move(bindings),
    };
    if (!ReferencesResolve(sources))
        return;

    auto verified = std::make_shared<CatalogStartupSources const>(std::move(sources));
    std::lock_guard lock(snapshotLock);
    if (generation == snapshotGeneration)
        startupSources = std::move(verified);
}

void InvalidateCatalogStartupSources()
{
    InvalidateCatalogWorldSources();
    ResetStartupSources();
}

std::shared_ptr<CatalogStartupSources const> GetCatalogStartupSources()
{
    std::lock_guard lock(snapshotLock);
    return startupSources;
}
