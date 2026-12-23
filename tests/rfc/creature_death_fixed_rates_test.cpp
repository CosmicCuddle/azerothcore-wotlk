#include "CreatureDeathLootPlan.h"
#include <cassert>
#include <iostream>
#include <limits>

using namespace Acore::LootPolicy;

struct Row
{
    std::uint32_t itemid;
    std::int32_t reference = 0;
    float chance = 2;
    bool needs_quest = false;
    std::uint16_t lootmode = 1;
    std::uint8_t groupid = 0, mincount = 1, maxcount = 1;
    std::vector<int> conditions = {};
};

int main()
{
    Row hood{102025}, slippers{102027}, gloves{102029}, quest{16746};
    slippers.chance = 3;
    quest.needs_quest = true;
    quest.chance = 100;
    std::vector<Row const*> rows{&quest,&slippers,&hood,&gloves};
    std::vector<Row const*> matched;
    CreatureDeathLootPlan plan;
    plan.fixedRateRows = {{102025,2},{102027,3},{102029,2}};
    auto item = [](std::uint32_t id) { return id >= 102025 && id <= 102034; };
    auto checkRows = [&](auto const& wants) { return MatchFixedRateRows(rows,wants,1,matched); };
    auto group = [](auto,auto const&) { return true; };
    unsigned cases = 0;
    auto check = [&](std::vector<CreatureDeathLootPlan> offers, bool wanted)
    {
        matched.clear();
        assert(ValidateCreatureDeathFixedRates(offers,item,checkRows) == wanted);
        if (wanted)
            assert((matched == std::vector<Row const*>{&hood,&slippers,&gloves}));
        else
            assert(matched.empty());
        ++cases;
    };
    check({plan},true);
    assert(!ValidateCreatureDeathLootPlan({plan},item,group));
    check({},false);
    check({plan,plan},false);
    auto mixed = plan; mixed.primary=102025; check({mixed},false);
    assert(!ValidateCreatureDeathLootPlan({mixed},item,group));
    mixed=plan; mixed.secondary=102027; check({mixed},false);
    mixed=plan; mixed.replacedGroup=1; check({mixed},false);
    mixed=plan; mixed.expectedGroup={{14145,100}}; check({mixed},false);
    mixed=plan; mixed.fixedRateRows.clear(); check({mixed},false);
    mixed=plan; mixed.fixedRateRows.push_back({102025,2}); check({mixed},false);
    mixed=plan; mixed.fixedRateRows[0].itemId=0; check({mixed},false);
    mixed=plan; mixed.fixedRateRows[0].itemId=102035; check({mixed},false);
    mixed=plan; mixed.fixedRateRows[0].itemId=102028; check({mixed},false);
    for (float chance : {0.0f,-1.0f,100.0f,101.0f,3.0f,std::numeric_limits<float>::quiet_NaN()})
    {
        mixed=plan; mixed.fixedRateRows[0].chance=chance; check({mixed},false);
    }
    Row const original=hood;
    hood.chance=3; check({plan},false); hood=original;
    hood.needs_quest=true; check({plan},false); hood=original;
    hood.lootmode=3; check({plan},false); hood=original;
    hood.groupid=1; check({plan},false); hood=original;
    hood.reference=12; check({plan},false); hood=original;
    hood.mincount=2; check({plan},false); hood=original;
    hood.maxcount=2; check({plan},false); hood=original;
    hood.conditions={1}; check({plan},false); hood=original;
    rows.push_back(&hood); check({plan},false); rows.pop_back();
    rows.push_back(nullptr); check({plan},false); rows.pop_back();
    check({plan},true);
    // Existing primary boss proposals remain independent of ordinary offers.
    CreatureDeathLootPlan boss{102025,0,0,{}};
    assert(ValidateCreatureDeathLootPlan({boss},item,group));
    check({boss},false);
    check({boss,plan},false);
    std::cout << "RFC_FIXED_RATE_POLICY_PASS cases=" << cases << "; exact row identity only\n";
}
