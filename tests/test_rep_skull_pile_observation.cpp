#include "CreatureSummonReputationEncounter.h"
#include <cassert>
#include <cstdint>
#include <iostream>

using namespace CreatureSummonReputation;
int main()
{
    constexpr std::uint32_t spells[] = {0, 40632, 40642, 40640, 40644, 41004};
    std::uint64_t checks = 0;
    for (unsigned action = 0; action < 256; ++action)
        for (auto spell : spells)
            for (unsigned flags = 0; flags < 128; ++flags)
            {
                bool live = flags & 1, incomplete = flags & 2, rewarded = flags & 4;
                auto entry = flags & 8 ? 185913u : 185928u;
                auto map = flags & 16 ? 530u : 0u;
                auto zone = flags & 32 ? 3519u : 3520u;
                auto guid = flags & 64 ? UINT64_C(0x123456789abcdef0) : 0;
                auto observation = ObserveSkullPile(spell, entry, map, zone, guid,
                    static_cast<std::uint8_t>(action), live, incomplete, rewarded);
                bool expected = action >= 1 && action <= 4 && spell == spells[action] &&
                    live && entry == 185913 && map == 530 && zone == 3519 && guid;
                assert(observation.Matches(spell) == expected); ++checks;
                assert(!observation.Matches(41004)); ++checks;
                if (expected)
                {
                    assert(observation.altarGuid == guid && observation.action == action &&
                        observation.entry == entry && observation.map == map && observation.zone == zone); ++checks;
                    assert(observation.questIncomplete == incomplete && observation.questRewarded == rewarded); ++checks;
                    for (auto other : spells) { assert(observation.Matches(other) == (other == spell)); ++checks; }
                }
                else { assert(observation.spell == 0 && observation.altarGuid == 0); ++checks; }
            }
    std::cout << checks << " assertions passed\n";
}
