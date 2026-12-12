/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; either version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 */

#ifndef ACORE_CATALOG_LOAD_STATUS_H
#define ACORE_CATALOG_LOAD_STATUS_H

#include <cstdint>
#include <optional>

struct CatalogLoadStatus
{
    std::optional<std::uint64_t> bufferedRows;
    std::uint64_t visitedRows = 0;
    std::uint64_t rejectedRows = 0;
    bool finished = false;
    std::uint64_t normalizedRows = 0;

    [[nodiscard]] bool IsComplete() const
    {
        return finished && bufferedRows && *bufferedRows == visitedRows && rejectedRows == 0;
    }
};

#endif
