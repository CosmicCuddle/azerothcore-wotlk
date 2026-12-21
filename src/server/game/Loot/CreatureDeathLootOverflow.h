#pragma once

#include <cstdint>
#include <limits>

namespace Acore::LootPolicy
{
// Diagnostics only: never alter a roll, limit, or generated item.
// One generation owns the counter. Quest storage is deliberately excluded.
class CreatureDeathLootOverflow
{
public:
    void Begin() noexcept
    {
        _active = true;
        _lostStacks = 0;
    }

    void Record(bool quest, std::uint32_t attempted, std::uint32_t inserted) noexcept
    {
        if (!_active || quest || inserted >= attempted)
            return;
        std::uint32_t const lost = attempted - inserted;
        std::uint32_t const remaining = std::numeric_limits<std::uint32_t>::max() - _lostStacks;
        _lostStacks += lost > remaining ? remaining : lost;
    }

    std::uint32_t Finish() noexcept
    {
        std::uint32_t const result = _lostStacks;
        Reset();
        return result;
    }

    void Reset() noexcept
    {
        _active = false;
        _lostStacks = 0;
    }

private:
    bool _active = false;
    std::uint32_t _lostStacks = 0;
};
}
