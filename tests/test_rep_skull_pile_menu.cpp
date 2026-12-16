#include "CreatureSummonReputationOrigin.h"
#include <cassert>
#include <iostream>
using namespace CreatureSummonReputation;
int main()
{
    unsigned checks = 0;
    constexpr unsigned spells[] = {40632, 40642, 40640, 40644};
    constexpr unsigned entries[] = {23163, 23161, 23165, 23162};
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned flags = 0; flags < 256; ++flags)
        {
            bool menu = flags & 1, incomplete = flags & 2, rewarded = flags & 4;
            bool live = flags & 8, native = flags & 16;
            auto entry = flags & 32 ? 185913u : 185928u;
            auto action = static_cast<std::uint8_t>(flags & 64 ? i + 1 : 0);
            auto guid = flags & 128 ? 7u : 0u;
            Origin o = Capture(spells[i], entries[i], 64, 530, 3519, 0, true, true, true);
            o.skullPile = ObserveSkullPile(spells[i], entry, 530, 3519, guid, action, live, incomplete, rewarded, menu);
            bool valid = live && entry == 185913 && action && guid;
            assert(o.skullPile.Matches(spells[i]) == valid); ++checks;
            assert(o.skullPile.selectedNativeMenu == (valid && menu)); ++checks;
            auto copy = ForNativeKill(o, native, entries[i], entries[i], 530, 0);
            assert(copy.skullPile.selectedNativeMenu == (native && valid && menu)); ++checks;
            if (native) { assert(SameObservation(o, copy)); ++checks; }
            auto changed = o;
            changed.skullPile.selectedNativeMenu = !o.skullPile.selectedNativeMenu;
            assert(!SameObservation(o, changed)); ++checks;
        }
    std::cout << checks << " assertions passed\n";
}
