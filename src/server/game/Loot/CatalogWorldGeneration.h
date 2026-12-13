/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#ifndef ACORE_CATALOG_WORLD_GENERATION_H
#define ACORE_CATALOG_WORLD_GENERATION_H

#include "CatalogLoadStatus.h"
#include <memory>

struct CatalogWorldSources;

// Covered world-owner mutations retire the complete view before touching its backing stores.
void InvalidateCatalogWorldSources();
void InvalidateCatalogWorldVendorOffer(uint32 seller, uint32 item);
void RecordCatalogConditionLoad(CatalogLoadStatus const& receipt);
void CaptureCatalogWorldSources();

[[nodiscard]] std::shared_ptr<CatalogWorldSources const> GetCatalogWorldSources();

#endif
