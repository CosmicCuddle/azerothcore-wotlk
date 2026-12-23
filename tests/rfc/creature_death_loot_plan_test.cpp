#include "CreatureDeathLootPlan.h"
#include <cassert>
#include <iostream>

using namespace Acore::LootPolicy;

int main()
{
    unsigned sourceCases = 0;
    for (unsigned mask = 0; mask < 512; ++mask)
    {
        auto bit = [=](unsigned n) { return (mask & (1u << n)) != 0; };
        assert(EligibleCreatureDeathSource(bit(0),bit(1),bit(2),bit(3),bit(4),bit(5),bit(6),bit(7),bit(8)) == (mask == 315));
        ++sourceCases;
    }
    auto item = [](std::uint32_t id) { return id == 102000 || id == 102003; };
    auto group = [](std::uint8_t id, std::vector<ExpectedPlainRow> const& rows) {
        return id == 1 && rows.size() == 1 && rows[0].itemId == 14145 && rows[0].chance == 100;
    };
    unsigned planCases = 0;
    auto check = [&](std::vector<CreatureDeathLootPlan> offers, bool wanted) {
        assert(ValidateCreatureDeathLootPlan(offers,item,group) == wanted);
        ++planCases;
    };
    check({},false);
    check({{102000,0,0,{}}},true);
    check({{102000,102003,0,{}}},true);
    check({{102000,102000,0,{}}},false);
    check({{0,102003,0,{}}},false);
    check({{999,0,0,{}}},false);
    check({{102000,999,0,{}}},false);
    check({{102000,0,1,{}}},false);
    check({{102000,0,0,{{14145,100}}}},false);
    check({{102000,0,1,{{14145,100}}}},true);
    check({{102000,102003,1,{{14145,100}}}},true);
    check({{102000,0,2,{{14145,100}}}},false);
    check({{102000,0,1,{{14145,99}}}},false);
    check({{102000,0,1,{{14145,100},{14148,1}}}},false);
    check({{102000,0,0,{}},{102003,0,0,{}}},false);
    std::cout << "RFC_DEATH_LOOT_PLAN_PASS source_cases=" << sourceCases << " plan_cases=" << planCases << '\n';
}
