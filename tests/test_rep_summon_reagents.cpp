#include "CreatureSummonReputationOrigin.h"
#include <cassert>
#include <iostream>
#include <limits>
using namespace CreatureSummonReputation;
int main()
{
    unsigned checks = 0;
    auto check = [&](bool ok) { ++checks; assert(ok); };
    for (unsigned spell : {40632u,40640u,40642u,40644u,40635u,41004u,0u})
        check(IsReviewedSpell(spell) == (spell == 40632 || spell == 40640 || spell == 40642 || spell == 40644));
    for (unsigned before = 0; before <= 40; ++before)
        for (unsigned after = 0; after <= 40; ++after)
            for (unsigned item : {0u,32620u,32720u})
                for (unsigned count : {0u,9u,10u,11u}) {
                    ReagentObservation r;
                    check(!r.ExactDelta());
                    r.Begin();
                    check(!r.ExactDelta());
                    r.Record(item,count,before,after);
                    bool expected = item == 32620 && count == 10 && before == after + 10;
                    check(r.ExactDelta() == expected);
                    auto secondPass = r;
                    secondPass.Begin();
                    check(!secondPass.ExactDelta());
                    r.Record(32620,10,20,10);
                    check(!r.ExactDelta());
                }
    ReagentObservation missing;
    missing.Record(32620,10,10,0);
    check(!missing.ExactDelta());
    missing.Begin();
    check(!missing.ExactDelta());
    ReagentObservation max;
    max.Begin();
    max.Record(32620,10,std::numeric_limits<unsigned>::max(),std::numeric_limits<unsigned>::max()-10);
    check(max.ExactDelta());
    Origin o = Capture(40632,23163,64,530,3519,0,true,true,true);
    check(!o.reagents.ExactDelta());
    o.reagents = max;
    check(o.reagents.ExactDelta());
    Origin other;
    check(!other.reagents.ExactDelta());
    std::cout << checks << " reagent observation checks passed\n";
}
