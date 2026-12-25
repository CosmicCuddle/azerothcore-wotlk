// CosmicCuddle - noninstalled shared cap composition policy test.
#include "PersonalXPAwardCap.h"
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <limits>

int main()
{
    using namespace Acore::PersonalXPAwardCap;
    using U=std::uint32_t;
    auto identity=[](U cap){return cap;};
    auto unchanged=[](U&){};
    assert(Compose(80u,identity,unchanged)==80);
    unsigned personalCalls=0,challengeCalls=0;
    auto ip=[&](U cap){++personalCalls; assert(cap==80); return 60u;};
    auto challenge=[&](U& cap){++challengeCalls; assert(cap==60); cap=40;};
    assert(Compose(80u,ip,challenge)==40);
    assert(personalCalls==1 && challengeCalls==1);
    assert(Compose(80u,[](U){return 60u;},[](U& cap){cap=70;})==60);
    assert(Compose(20u,[](U){return 60u;},[](U& cap){cap=80;})==20);
    assert(Compose(80u,identity,[](U& cap){cap=0;})==0);
    auto cap=Compose(80u,[](U){return 60u;},[](U& limit){limit=40;});
    U level=39;
    auto getLevel=[&]{return level;};
    auto threshold=[] {return 100u;};
    auto grant=[&](U target){level=target;};
    assert(Apply(90u,200u,RecruitBonus(200),cap,getLevel,threshold,grant)==0);
    assert(level==40);
    level=39;
    assert(Apply(90u,200u,0u,cap,getLevel,threshold,[](U){})==99);
    assert(level==39);
    level=40;
    assert(Apply(0u,std::numeric_limits<U>::max(),RecruitBonus(std::numeric_limits<U>::max()),cap,getLevel,threshold,grant)==0);
    assert(level==40);
    std::puts("PASS composed realm/trial/IP/Challenge cap never raises prior ceiling; no reduced-cap overflow or repeated veto");
}
