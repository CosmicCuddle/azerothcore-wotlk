#include "CreatureSummonReputationOrigin.h"
#include <cassert>
#include <iostream>
using namespace CreatureSummonReputation;
int main()
{
    unsigned checks = 0;
    auto check = [&](bool ok) { ++checks; assert(ok); };
    constexpr unsigned spells[] = {40632,40640,40642,40644,41004,40635,0};
    constexpr unsigned entries[] = {23163,23165,23161,23162,21838,0};
    for (unsigned i=0; i<7; ++i)
        for (unsigned j=0; j<6; ++j)
            for (unsigned props : {0u,64u,65u})
                for (unsigned map : {0u,530u,571u})
                    for (unsigned zone : {0u,3518u,3519u})
                        for (unsigned effect : {0u,1u,255u})
                            for (unsigned mask=0; mask<8; ++mask) {
                                auto o=Capture(spells[i],entries[j],props,map,zone,effect,
                                    bool(mask&1),bool(mask&2),bool(mask&4));
                                bool expected=i<4 && i==j && props==64 && map==530 && zone==3519 && effect==0 && mask==7;
                                check((o.spell!=0)==expected);
                                if (expected)
                                    check(o.spell==spells[i] && o.entry==entries[j] && o.properties==64 && o.map==530 && o.zone==3519 && o.effect==0);
                                else
                                    check(o.spell==0 && o.entry==0 && o.properties==0 && o.map==0 && o.zone==0 && o.effect==255);
                            }
    Origin blank;
    check(blank.spell==0 && blank.entry==0 && blank.effect==255);
    std::cout << checks << " summon origin checks passed\n";
}
