#include "CreatureDeathLootOverflow.h"
#include <algorithm>
#include <cassert>
#include <iostream>

using Acore::LootPolicy::CreatureDeathLootOverflow;

int main()
{
    unsigned cases = 0;
    // Simulate native stack insertion at the unchanged 18-slot ordinary cap.
    // Every split of 0..40 attempted incidental stacks into two batches.
    for (unsigned dedicated = 1; dedicated <= 2; ++dedicated)
        for (unsigned total = 0; total <= 40; ++total)
            for (unsigned first = 0; first <= total; ++first)
            {
                CreatureDeathLootOverflow audit;
                unsigned occupied = dedicated;
                audit.Begin();
                for (unsigned attempted : {first, total - first})
                {
                    unsigned const inserted = std::min(attempted, 18u - occupied);
                    occupied += inserted;
                    audit.Record(false, attempted, inserted);
                }
                audit.Record(true, 33, 32); // quest storage is not ordinary overflow
                assert(occupied == std::min(18u, dedicated + total));
                assert(audit.Finish() == (dedicated + total > 18 ? dedicated + total - 18 : 0));
                assert(audit.Finish() == 0);
                ++cases;
            }
    CreatureDeathLootOverflow audit;
    audit.Record(false, 20, 0);
    assert(audit.Finish() == 0); ++cases;
    audit.Begin(); audit.Record(false, 3, 1); audit.Reset();
    assert(audit.Finish() == 0); ++cases;
    audit.Begin(); audit.Record(false, 3, 1); audit.Begin();
    assert(audit.Finish() == 0); ++cases;
    audit.Begin(); audit.Record(false, 1, 2);
    assert(audit.Finish() == 0); ++cases;
    audit.Begin(); audit.Record(false, 0, 0);
    assert(audit.Finish() == 0); ++cases;
    audit.Begin(); audit.Record(false, std::numeric_limits<std::uint32_t>::max(), 0);
    audit.Record(false, 5, 0);
    assert(audit.Finish() == std::numeric_limits<std::uint32_t>::max()); ++cases;
    std::cout << "RFC_LOOT_OVERFLOW_PASS cases=" << cases << '\n';
}
