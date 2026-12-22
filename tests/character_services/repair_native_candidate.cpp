// CosmicCuddle - native compile and typed-plan checks only, no database.
#include "ManagedCharacterCoordinator.h"
#include <cassert>
#include <cstdio>
using namespace Acore::CharacterWriteOrdering;
int main()
{
    ManagedRepairFixture p{{{42,7,"11111111111111111111111111111111"},11,1},
        100,999,20,900,1234,1000,250,0,100,15};
    using S=ManagedRepairFixtureSql;
    assert(S::Valid(p) && S::Same(p,p) && S::Next(p).revision==2);
    auto before=S::ExactImage(p,false), after=S::ExactImage(p,true), proof=S::Proof(p);
    assert(before.find("money=1000")!=std::string::npos && after.find("money=750")!=std::string::npos);
    assert(after.find("i.durability=100")!=std::string::npos && after.find("v.bag=0 AND v.slot=15")!=std::string::npos);
    assert(proof.find("attempt_id=100")!=std::string::npos && proof.find("settled_revision=2")!=std::string::npos);
    assert(proof.find("resolution=0 AND open_guid=42")!=std::string::npos);
    assert(proof.find("ip_alt_active_operation")!=std::string::npos);
    auto bad=p; bad.fence.key.token[0]='2'; assert(!S::Same(p,bad));
    bad=p; bad.cost=0; assert(!S::Valid(bad));
    bad=p; bad.cost=1001; assert(!S::Valid(bad));
    bad=p; bad.beforeMoney=2147483647u; assert(!S::Valid(bad));
    bad=p; bad.slot=19; assert(!S::Valid(bad));
    bad=p; bad.fence.revision=std::numeric_limits<uint64>::max(); assert(!S::Valid(bad));
    bad=p; bad.maximum=0; assert(!S::Valid(bad));
    bad=p; ++bad.npc; assert(!S::Same(p,bad));
    bad=p; ++bad.prepared; assert(!S::Same(p,bad));
    bad=p; ++bad.item; assert(!S::Same(p,bad));
    bad=p; ++bad.entry; assert(!S::Same(p,bad));
    bad=p; ++bad.durability; assert(!S::Same(p,bad));
    ManagedCharacterCoordinator c(901);
    ManagedSessionAttachment session{std::make_shared<ManagedSessionToken const>(),2};
    assert(!c.BeginRepairFixture(p.fence.key,p.attempt,session,false));
    assert(!c.BeginRepairFixture(p.fence.key,p.attempt,session,true));
    assert(!c.SubmitRepairFixture(p,session));
    assert(!c.MatchesHeldRepairFixture(p,session));
    assert(!c.MatchesRepairFixturePreparation(p));
    assert(!c.ClaimRepairFixtureReconciliation(p,session));
    assert(!c.MatchesRepairFixtureReconciliation(p,session));
    assert(!c.FinishRepairFixtureReconciliationHeld(p,session,true));
    assert(c.Drained());
    std::puts("PASS native typed repair fixture shape, exact proof and unattached refusal; no SQL executed");
}
