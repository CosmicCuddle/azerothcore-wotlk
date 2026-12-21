#include "LootGroupPreimage.h"
#include <cassert>
#include <iostream>
#include <list>

struct Row
{
    std::uint32_t itemid;
    float chance;
    int reference = 0;
    bool needs_quest = false;
    std::uint8_t groupid = 1;
    std::uint16_t lootmode = 1;
    int mincount = 1;
    int maxcount = 1;
    std::vector<int> conditions;
};

using Acore::LootPolicy::ExpectedPlainRow;
using Acore::LootPolicy::MatchesExactPlainGroup;

int main()
{
    unsigned cases = 0;
    auto check = [&](std::vector<ExpectedPlainRow> const& expected)
    {
        Row a{expected[0].itemId, expected[0].chance,0,false,1,1,1,1,{}};
        Row b{expected[1].itemId, expected[1].chance,0,false,1,1,1,1,{}};
        Row c{expected[2].itemId, expected[2].chance,0,false,1,1,1,1,{}};
        std::list<Row*> rows{&a,&b,&c}, equal;
        auto verify = [&](bool wanted) {
            assert(MatchesExactPlainGroup(rows,equal,1,1,expected) == wanted);
            ++cases;
        };
        verify(true);
        rows.reverse(); verify(true);
        rows.pop_back(); verify(false); rows.push_back(&a);
        rows.push_back(&a); verify(false); rows.pop_back();
        equal.push_back(&a); verify(false); equal.clear();
        rows.back() = nullptr; verify(false); rows.back() = &a;
        a.chance += 1; verify(false); a.chance -= 1;
        a.itemid = b.itemid; verify(false); a.itemid = expected[0].itemId;
        a.reference = 24060; verify(false); a.reference = 0;
        a.needs_quest = true; verify(false); a.needs_quest = false;
        a.groupid = 2; verify(false); a.groupid = 1;
        a.lootmode = 3; verify(false); a.lootmode = 1;
        a.mincount = 2; verify(false); a.mincount = 1;
        a.maxcount = 2; verify(false); a.maxcount = 1;
        a.conditions.push_back(1); verify(false); a.conditions.clear();
        verify(true);
        auto duplicate = expected; duplicate[1] = duplicate[0];
        assert(!MatchesExactPlainGroup(rows,equal,1,1,duplicate)); ++cases;
        assert(!MatchesExactPlainGroup(rows,equal,0,1,expected)); ++cases;
        assert(!MatchesExactPlainGroup(rows,equal,1,0,expected)); ++cases;
        assert(!MatchesExactPlainGroup(rows,equal,1,1,{})); ++cases;
    };
    check({{14147,40},{14150,40},{14151,20}});
    check({{14145,20},{14148,40},{14149,40}});
    std::cout << "RFC_LOOT_GROUP_PREIMAGE_PASS cases=" << cases << '\n';
}
