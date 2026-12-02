// TEST-ONLY: prints the exact PB59ReadbackQueryPlan SQL for the given item GUID counters, one query per line
// (links, instances, gifts). Used by run_inventory_db_acceptance.py so the readback text is Core's, not a copy.
#include "PB59ReadbackQueryPlan.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    std::vector<std::uint64_t> items;
    for (int i = 1; i < argc; ++i)
        items.push_back((std::uint64_t(0x4000) << 48) | std::stoull(argv[i]));
    auto const plan = PB59::Recovery::ReadbackWire::BuildReadbackQueryPlan(items);
    if (!plan)
        return 1;
    std::cout << plan->links << "\n" << plan->instances << "\n" << plan->gifts << "\n";
    return 0;
}
