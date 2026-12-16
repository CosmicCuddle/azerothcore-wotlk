// REP: per-cast Skull Pile action observation, never an access decision.
#pragma once
#include <cstdint>

namespace CreatureSummonReputation
{
struct SkullPileObservation
{
    std::uint32_t spell = 0, entry = 0, map = 0, zone = 0;
    std::uint64_t altarGuid = 0;
    std::uint8_t action = 0;
    bool questIncomplete = false, questRewarded = false;
    bool selectedNativeMenu = false;

    constexpr bool Matches(std::uint32_t spellId) const
    {
        return spell != 0 && spell == spellId;
    }
};

constexpr std::uint32_t SkullPileSpell(std::uint8_t action)
{
    switch (action)
    {
        case 1: return 40632;
        case 2: return 40642;
        case 3: return 40640;
        case 4: return 40644;
        default: return 0;
    }
}

constexpr SkullPileObservation ObserveSkullPile(std::uint32_t spell,
    std::uint32_t entry, std::uint32_t map, std::uint32_t zone,
    std::uint64_t altarGuid, std::uint8_t action, bool sameLiveMap,
    bool questIncomplete, bool questRewarded, bool selectedNativeMenu = false)
{
    if (!spell || SkullPileSpell(action) != spell || entry != 185913 ||
        map != 530 || zone != 3519 || !altarGuid || !sameLiveMap)
        return {};
    // The original action handler does not independently enforce quest status.
    return {spell, entry, map, zone, altarGuid, action, questIncomplete, questRewarded, selectedNativeMenu};
}
}
