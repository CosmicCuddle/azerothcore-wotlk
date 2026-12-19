#include "AltProgressionNaturalOrigin.h"
#include <cassert>
#include <initializer_list>
using namespace Acore::AltProgressionNaturalOrigin;
int main()
{
    Observation q{Path::ClientQuestTurnIn,Kind::Quest,10,42,8743,123,1,0,true,true};
    assert(IsOrdinaryPathCandidate(q) && !MayCertify(q));
    for (auto path : {Path::Unknown,Path::AdministrativeQuestReward,Path::AdministrativeKill,Path::RewardedCreatureKill})
    {
        auto bad=q; bad.path=path;
        assert(!IsOrdinaryPathCandidate(bad) && !MayCertify(bad));
    }
    auto bad=q; bad.normalRecipient=false; assert(!IsOrdinaryPathCandidate(bad));
    bad=q; bad.recipientEligible=false; assert(!IsOrdinaryPathCandidate(bad));
    bad=q; bad.account=0; assert(!IsOrdinaryPathCandidate(bad));
    bad=q; bad.sourceGuid=0; assert(!IsOrdinaryPathCandidate(bad));
    bad=q; bad.milestoneId=66007; assert(!IsOrdinaryPathCandidate(bad));
    Observation b{Path::RewardedCreatureKill,Kind::Encounter,10,42,351019,124,533,1,true,true};
    assert(IsOrdinaryPathCandidate(b) && !MayCertify(b));
    b.path=Path::AdministrativeKill; assert(!IsOrdinaryPathCandidate(b) && !MayCertify(b));
    assert(!MayCertify({}));
}
