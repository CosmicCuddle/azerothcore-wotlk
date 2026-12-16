#pragma once
#include <cstdint>

// CosmicCuddle: creation-only capital standing policy. Never call on login.
namespace CapitalStartingReputation
{
using Id = std::uint32_t;
constexpr bool AllianceCity(Id f) { return f == 47 || f == 54 || f == 69 || f == 72 || f == 930; }
constexpr bool HordeCity(Id f) { return f == 68 || f == 76 || f == 81 || f == 530 || f == 911; }
constexpr bool AllianceRace(Id r) { return r == 1 || r == 3 || r == 4 || r == 7 || r == 11; }
constexpr bool HordeRace(Id r) { return r == 2 || r == 5 || r == 6 || r == 8 || r == 10; }
constexpr bool FriendlyCity(Id r, Id f)
{
    switch (r)
    {
        case 1: return f == 72;
        case 2: case 8: return f == 76 || f == 530;
        case 3: case 7: return f == 47 || f == 54;
        case 4: return f == 69;
        case 5: return f == 68;
        case 6: return f == 81;
        case 10: return f == 911;
        case 11: return f == 930;
        default: return false;
    }
}
// Preserve unknown races, noncapital factions and opposite-team standings.
// Unexpected negative allied bases are held rather than overriding hostility.
constexpr std::int32_t Target(Id race, Id faction, std::int32_t base)
{
    if (base < 0 || !((AllianceRace(race) && AllianceCity(faction)) ||
                       (HordeRace(race) && HordeCity(faction))))
        return base;
    return FriendlyCity(race, faction) ? 3000 : 0;
}
}
