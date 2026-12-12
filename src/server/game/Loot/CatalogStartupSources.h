/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#ifndef ACORE_CATALOG_STARTUP_SOURCES_H
#define ACORE_CATALOG_STARTUP_SOURCES_H

#include "LootMgr.h"
#include "ObjectMgr.h"
#include <memory>
#include <vector>

// Verified loader inputs for these Core stores. Placement and other catalogue producers are separate.
struct CatalogStartupSources
{
    std::vector<LootCatalogRow> creatureLoot;
    std::vector<LootCatalogRow> chestLoot;
    std::vector<LootCatalogRow> containerLoot;
    std::vector<LootCatalogRow> referenceLoot;
    std::vector<OrdinaryVendorOffer> ordinaryVendorOffers;
    std::vector<CreatureDefaultTrainerCatalogEntry> trainerBindings;
};

// Capture once from the world owner at the stable startup boundary.
void CaptureCatalogStartupSources();
void InvalidateCatalogStartupSources();
[[nodiscard]] std::shared_ptr<CatalogStartupSources const> GetCatalogStartupSources();

#endif
