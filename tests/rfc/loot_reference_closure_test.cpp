#include "LootReferenceClosure.h"
#include <cassert>
#include <iostream>
#include <limits>
#include <map>

using namespace Acore::LootPolicy;
using Rows = std::vector<ClosureRow>;

int main()
{
    std::set<std::uint32_t> forbidden{14145,102000,102024};
    std::map<std::uint32_t,Rows> refs;
    unsigned cases = 0;
    auto check = [&](Rows root, bool expected) {
        auto lookup = [&](std::uint32_t id) -> std::optional<Rows> {
            auto it = refs.find(id);
            if (it == refs.end()) return std::nullopt;
            return it->second;
        };
        assert(IsDisjointLootClosure(root,forbidden,lookup) == expected);
        ++cases;
    };
    check({},true);
    check({{1,0},{2,0}},true);
    for (auto id : forbidden) check({{id,0}},false);
    check({{0,0}},false);
    check({{0,1}},false);
    refs[1] = {}; check({{0,1}},false);
    refs[1] = {{2,0}}; check({{0,1},{0,-1}},true);
    refs[1] = {{0,2}}; refs[2] = {{3,0}}; check({{0,1},{0,2}},true);
    for (auto id : forbidden) { refs[2] = {{id,0}}; check({{0,1}},false); }
    refs[2] = {{0,1}}; check({{0,1}},false);
    refs[1] = {{0,1}}; check({{0,1}},false);
    refs.clear();
    refs[2147483648u] = {{4,0}};
    check({{0,std::numeric_limits<std::int32_t>::min()}},false);
    for (unsigned n=1; n<=40; ++n)
    {
        refs.clear();
        for (unsigned i=1;i<n;++i) refs[i] = {{0,static_cast<std::int32_t>(i+1)}};
        refs[n] = {{2,0}};
        check({{0,1}},n<=32);
    }
    for (unsigned n : {4095u,4096u,4097u}) check(Rows(n,{2,0}),n<=4096);
    refs.clear(); refs[1]=Rows(4095,{2,0}); check({{0,1}},true);
    refs[1].push_back({2,0}); check({{0,1}},false);
    std::cout << "RFC_REFERENCE_CLOSURE_PASS cases=" << cases << '\n';
}
