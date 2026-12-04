// TEST-ONLY: prints the exact reference-lookup SQL that PB59WholeInventoryCollector.h builds, for N keys, one
// statement per line as "<table>\t<sql>". Used by run_collector_index_matrix.py to EXPLAIN Core's own statement text.
#include "PB59MySqlWholeInventoryCollector.h"

#include <iostream>
#include <string>

int main(int argc, char** argv)
{
    using namespace PB59::Custody::InventoryCollector;
    if (argc != 2)
        return 64;
    std::size_t const count = std::stoul(argv[1]);
    auto print = [count](ReferenceQuery source, std::string const& filter) {
        std::array const column{QueryColumn{source.key, 20}};
        std::cout << source.table << "\t" << Select(column, source.table, KeyPredicate(source.key, count) + filter)
                  << "\n";
    };
    for (auto const& source : OwnershipReferences)
        print(source, {});
    print({"character_inventory", "bag"}, " AND guid <> ?");
    for (auto const& source : AuxiliaryReferences)
        print(source, {});
    print({"character_aura", "itemGuid"}, {});
    return 0;
}
