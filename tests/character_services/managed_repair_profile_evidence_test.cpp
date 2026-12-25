#include "ManagedRepairProfileEvidence.h"
#include <cassert>
#include <cstdio>
using namespace Acore::ManagedRepairProfileEvidence;
struct Quote
{
    struct { struct { struct { std::uint32_t guid=7,account=9; } key; } fence; } preimage;
    std::uint64_t activatedAt=12;
    std::uint32_t schema=3,handler=1,classificationRevision=2;
    std::array<std::uint8_t,7> quarters{4,4,4,4,4,4,4};
    std::vector<Override> overrides{{1,50,51,2,"test"}};
};
int main()
{
    Quote q;
    Image neutral{Status::VerifiedNeutral,7,9,12,3,1,2,q.quarters,q.overrides};
    assert(Matches(neutral,q));
    assert(!Matches(Image{},q)); // matching price at 1x not authority
    auto x=neutral;
    x.status=Status::VerifiedNonneutral;
    assert(!Matches(x,q));
    x=neutral; x.activatedAt++; assert(!Matches(x,q));
    x=neutral; x.account++; assert(!Matches(x,q));
    x=neutral; x.schema++; assert(!Matches(x,q));
    x=neutral; x.handler++; assert(!Matches(x,q));
    x=neutral; x.classificationRevision++; assert(!Matches(x,q));
    x=neutral; x.quarters[0]++; assert(!Matches(x,q));
    x=neutral; x.overrides[0].reason="different"; assert(!Matches(x,q));
    x=neutral; x.overrides.clear(); assert(!Matches(x,q));
    Selection absent;
    assert(absent.Add(Image{}) && !absent.Get());
    Selection valid;
    assert(valid.Add(Image{}) && valid.Add(neutral) && valid.Get());
    assert(!valid.Add(neutral) && !valid.Get());
    Selection refusal;
    x=neutral; x.status=Status::Refused;
    assert(!refusal.Add(x) && !refusal.Add(neutral) && !refusal.Get());
    Selection benefit;
    x=neutral; x.status=Status::VerifiedNonneutral;
    assert(!benefit.Add(x) && !benefit.Get());
    std::puts("PASS exact neutral repair profile evidence; absent, conflicting, duplicate or nonneutral provider refuses");
}
