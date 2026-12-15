// REP Balance & Gates: observational provenance, not reward eligibility.
#pragma once
#include <cstdint>

namespace CreatureSummonReputation
{
struct Origin
{
    std::uint32_t spell = 0, entry = 0, properties = 0, map = 0, zone = 0;
    std::uint8_t effect = 255;
};

constexpr bool IsReviewedPair(std::uint32_t spell, std::uint32_t entry)
{
    return (spell == 40632 && entry == 23163) ||
           (spell == 40640 && entry == 23165) ||
           (spell == 40642 && entry == 23161) ||
           (spell == 40644 && entry == 23162);
}

// Called only after the actual wild summon returned successfully.
// This does not establish altar interaction, payment or recipient access.
constexpr Origin Capture(std::uint32_t spell, std::uint32_t entry,
    std::uint32_t properties, std::uint32_t map, std::uint32_t zone,
    std::uint8_t effect, bool selfPlayerCast, bool normalCostPath,
    bool exactTemporarySummon)
{
    if (!IsReviewedPair(spell, entry) || effect != 0 || properties != 64 ||
        map != 530 || zone != 3519 || !selfPlayerCast || !normalCostPath ||
        !exactTemporarySummon)
        return {};
    return {spell, entry, properties, map, zone, effect};
}
}
