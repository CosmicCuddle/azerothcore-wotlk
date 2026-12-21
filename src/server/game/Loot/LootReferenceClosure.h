#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <vector>

namespace Acore::LootPolicy
{
struct ClosureRow
{
    std::uint32_t item;
    std::int32_t reference;
};

// Conservative inspection: include every group/mode of each reachable reference.
// Missing references, cycles, invalid rows and excessive traversal all reject.
// No random draws and no mutation of the loaded loot tables.
template <typename Lookup>
bool IsDisjointLootClosure(std::vector<ClosureRow> const& root,
    std::set<std::uint32_t> const& forbidden, Lookup&& lookup)
{
    std::set<std::uint32_t> active, verified;
    std::size_t remaining = 4096;
    auto visit = [&](auto&& self, std::vector<ClosureRow> const& rows, unsigned depth) -> bool
    {
        if (depth > 32 || rows.size() > remaining)
            return false;
        remaining -= rows.size();
        for (auto const& row : rows)
        {
            if (!row.reference)
            {
                if (!row.item || forbidden.count(row.item))
                    return false;
                continue;
            }
            if (row.reference == std::numeric_limits<std::int32_t>::min())
                return false; // native reference processing cannot safely take abs(INT_MIN)
            auto const id = static_cast<std::uint32_t>(row.reference < 0 ? -std::int64_t(row.reference) : row.reference);
            if (active.count(id))
                return false;
            if (verified.count(id))
                continue;
            auto next = lookup(id);
            if (!next || next->empty())
                return false;
            active.insert(id);
            if (!self(self, *next, depth + 1))
                return false;
            active.erase(id);
            verified.insert(id);
        }
        return true;
    };
    return !forbidden.empty() && visit(visit, root, 0);
}
}
