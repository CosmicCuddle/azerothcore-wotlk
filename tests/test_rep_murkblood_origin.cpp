#include "MurkbloodReputationOrigin.h"
#include <cassert>
#include <iostream>
using namespace MurkbloodReputation;
int main()
{
    unsigned checks = 0;
    struct Wave { unsigned captive, spawn, quest, wave, duration, mask; };
    constexpr Wave waves[] = {{18210,65108,9868,0,25000,11}, {18210,65108,9868,6,25000,5},
        {18209,84459,9879,0,50000,14}, {18209,84459,9879,9,25000,9}};
    constexpr unsigned entries[] = {18202,18203,18207,18211,21838};
    for (auto const& w : waves)
        for (unsigned i = 0; i < 5; ++i)
            for (unsigned f = 0; f < 8192; ++f)
            {
                Encounter e{f&1 ? 7u : 0u, f&2 ? 8u : 0u, f&4 ? w.spawn : 1u,
                    f&8 ? w.captive : 1u, f&16 ? w.quest : 1u, f&32 ? w.wave : 99u, f&64 ? 530u : 0u};
                auto result = Capture(e, entries[i], f&128 ? entries[i] : 1u,
                    f&256 ? w.duration : 1u, f&512 ? 3518u : 3519u,
                    f&1024 ? 7u : 9u, f&2048 ? 0u : 1u, f&4096, true, true);
                bool expected = f == 8191 && (w.mask & (1u<<i));
                assert(bool(result.entry) == expected); ++checks;
                if (expected) { assert(result.encounter.starterGuid == 8 && result.entry == entries[i] && result.duration == w.duration); ++checks; }
            }
    Encounter e{7,8,65108,18210,9868,0,530};
    assert(!Capture(e,18202,18202,25000,3518,7,0,true,false,true).entry); ++checks;
    assert(!Capture(e,18202,18202,25000,3518,7,0,true,true,false).entry); ++checks;
    auto o = Capture(e,18202,18202,25000,3518,7,0,true,true,true);
    e.starterGuid = 9;
    assert(o.encounter.starterGuid == 8); ++checks;
    std::cout << checks << " assertions passed\n";
}
