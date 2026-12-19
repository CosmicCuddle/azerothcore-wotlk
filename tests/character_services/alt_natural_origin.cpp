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
    auto other=b; other.milestoneId=23863; assert(!IsOrdinaryPathCandidate(other));
    other=b; other.recipientEligible=false; assert(!IsOrdinaryPathCandidate(other));
    b.path=Path::AdministrativeKill; assert(!IsOrdinaryPathCandidate(b) && !MayCertify(b));
    int victim=0,leader=0,nested=0;
    assert(RewardScope::Match(&victim,&leader)==Path::Unknown);
    {
        RewardScope scope(&victim,&leader,true,false);
        assert(RewardScope::Match(&victim,&leader)==Path::RewardedCreatureKill);
        assert(RewardScope::Match(&victim,&nested)==Path::Unknown);
        assert(RewardScope::Match(&nested,&leader)==Path::Unknown);
        {
            RewardScope inner(&nested,&leader,false,false);
            assert(RewardScope::Match(&nested,&leader)==Path::Unknown);
            assert(RewardScope::Match(&victim,&leader)==Path::Unknown);
        }
        assert(RewardScope::Match(&victim,&leader)==Path::RewardedCreatureKill);
        {
            AdministrativeKillScope admin;
            RewardScope inner(&nested,&leader,true,false);
            assert(RewardScope::Match(&nested,&leader)==Path::AdministrativeKill);
        }
        assert(RewardScope::Match(&victim,&leader)==Path::RewardedCreatureKill);
    }
    assert(RewardScope::Match(&victim,&leader)==Path::Unknown);
    {
        RewardScope privileged(&victim,&leader,true,true);
        assert(RewardScope::Match(&victim,&leader)==Path::AdministrativeKill);
    }
    assert(!MayCertify({}));
}
