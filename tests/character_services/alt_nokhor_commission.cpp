#include "../../src/server/game/Entities/Player/AltProgressionNokhorCommissionGate.h"
#include <cassert>
#include <iostream>
using namespace IndividualProgressionForwardBaseline;

// Exact independent fixture encoder following the pinned commissioning
// byte layout; the production candidate writer is tested by DEV-01.
static std::string Fixture(Baseline const& b)
{
    std::string out="IPB1";
    auto put=[&](U32 n,unsigned count)
    { for (;count;--count) out.push_back(static_cast<char>((n>>(8*(count-1)))&255u)); };
    put(b.guid,4); put(b.account,4); put(b.money,4);
    put(b.race,1); put(b.playerClass,1); put(b.level,1);
    for (auto state:b.rewards) put(state,1);
    put(static_cast<U32>(b.receipt.size()),2); out+=b.receipt; put(0,1);
    return out;
}
int main()
{
    Baseline b;
    b.guid=0x01020304; b.account=0x10203040; b.money=0xffffffff;
    b.race=1; b.playerClass=8; b.level=60;
    b.rewards[0]=2; b.rewards[6]=2; b.rewards[18]=1;
    b.receipt="1 0 1 1 12345 123 0 0 ";
    auto bytes=Fixture(b);
    auto decoded=Decode(bytes,1,b.guid,b.account);
    assert(decoded && decoded->guid==b.guid && decoded->account==b.account && decoded->money==b.money);
    assert(decoded->race==1 && decoded->playerClass==8 && decoded->level==60);
    assert(decoded->rewards==b.rewards && decoded->receipt==b.receipt);
    assert(Fixture(*decoded)==bytes);
    assert(!NoPriorTrackedReward(*decoded,8743));
    assert(NoPriorTrackedReward(*decoded,108743));
    assert(NoPriorTrackedReward(*decoded,108744));
    assert(!NoPriorTrackedReward(*decoded,66007) && !NoPriorTrackedReward(*decoded,999999));
    assert(!Decode(bytes,2,b.guid,b.account));
    assert(!Decode(bytes,1,b.guid+1,b.account));
    assert(!Decode(bytes,1,b.guid,b.account+1));
    for (std::size_t size=0;size<bytes.size();++size)
        assert(!Decode(std::string_view(bytes).substr(0,size),1,b.guid,b.account));
    auto bad=bytes; bad.push_back(0); assert(!Decode(bad,1,b.guid,b.account));
    bad=bytes; bad[3]='2'; assert(!Decode(bad,1,b.guid,b.account));
    bad=bytes; bad.back()=1; assert(!Decode(bad,1,b.guid,b.account));
    bad=bytes; bad[19]=3; assert(!Decode(bad,1,b.guid,b.account));
    bad=bytes; bad[16]=0; assert(!Decode(bad,1,b.guid,b.account));
    bad=bytes; bad[41]=1; assert(!Decode(bad,1,b.guid,b.account));
    for (auto receipt:{"", "0 0 0 1 0 0 0 0", "0 0 0 2 0 0 0 0 ", "1 0 0 1 0 0 0 0 ", "00 0 0 1 0 0 0 0 "})
    {
        auto wrong=b; wrong.receipt=receipt;
        assert(!Decode(Fixture(wrong),1,b.guid,b.account));
    }
    auto changed=b; changed.rewards[20]=2;
    decoded=Decode(Fixture(changed),1,b.guid,b.account);
    assert(decoded && !NoPriorTrackedReward(*decoded,108744));
    namespace N=IndividualProgressionNokhorRouteRead;
    // Administrative command preflight uses the same exact route list.
    for (auto quest:N::Quests)
    {
        assert(N::BlocksAdministrativeQuestMutation(true,quest));
        assert(!N::BlocksAdministrativeQuestMutation(false,quest));
    }
    for (auto quest:{0u,1u,10259u,66007u,108742u,108748u,108851u,108854u,108856u})
    {
        assert(!N::BlocksAdministrativeQuestMutation(true,quest));
        assert(!N::BlocksAdministrativeQuestMutation(false,quest));
    }
    namespace G=Acore::AltProgressionNokhorCommission;
    N::PreAccept original;
    original.domain=91; original.realmRevision=4; original.accountRevision=5;
    original.characterRevision=8; original.generationRevision=1;
    original.commissionedAt=90; original.epoch=987; original.policy=1;
    original.baselineVersion=1; original.baseline=bytes; original.commissionAudit="fixture";
    original.route.guid=b.guid; original.route.account=b.account; original.route.generation=103;
    original.route.quests[0].reward=2;
    original.route.quests[3].reward=2;
    original.route.quests[4].reward=2;
    original.route.quests[5].reward=2;
    assert(G::ValidPreAccept(original,b.guid,b.account,987));
    // Original gong is sufficient without the alternative war-effort path.
    // Alternative gong alone is insufficient recorded prerequisite evidence.
    auto alternative=original.route;
    alternative.quests[0].reward=0;
    alternative.quests[1].reward=2;
    assert(!N::ReadyForFreshAcceptance(alternative) && !N::Encode(alternative));
    alternative.quests[6].reward=1;
    assert(!N::ReadyForFreshAcceptance(alternative));
    alternative.quests[6].reward=2;
    assert(N::ReadyForFreshAcceptance(alternative) && N::Encode(alternative));
    alternative.quests[6].reward=0;
    alternative.quests[7].reward=2;
    assert(N::ReadyForFreshAcceptance(alternative) && N::Encode(alternative));
    alternative.quests[7].reward=1;
    assert(!N::ReadyForFreshAcceptance(alternative));
    alternative.quests[0].reward=2;
    assert(N::ReadyForFreshAcceptance(alternative));

    assert(!G::ValidPreAccept(original,b.guid+1,b.account,987));
    assert(!G::ValidPreAccept(original,b.guid,b.account+1,987));
    assert(!G::ValidPreAccept(original,b.guid,b.account,988));
    for (unsigned reward:{1u,2u})
    {
        auto copy=b; copy.rewards[20]=static_cast<U8>(reward);
        auto old=original; old.baseline=Fixture(copy);
        assert(!G::ValidPreAccept(old,b.guid,b.account,987));
    }
    auto wrong=original; wrong.baseline=std::string("\0base\xFF",6);
    assert(!G::ValidPreAccept(wrong,b.guid,b.account,987));
    wrong=original; wrong.policy=2;
    assert(!G::ValidPreAccept(wrong,b.guid,b.account,987));
    wrong=original; wrong.baselineVersion=2;
    assert(!G::ValidPreAccept(wrong,b.guid,b.account,987));
    wrong=original; wrong.route.quests[2].objective.emplace();
    assert(!G::ValidPreAccept(wrong,b.guid,b.account,987));
    wrong=original; wrong.route.quests[5].reward=0;
    assert(!G::ValidPreAccept(wrong,b.guid,b.account,987));
    namespace T=Acore::AltProgressionTrustedSave;
    namespace O=Acore::AltProgressionNaturalOrigin;
    original.retryCursor=T::NokhorRetryCursor{91,103,0,0,0,b.guid,b.account};
    original.giver=N::GiverBinding{123,456,15693,15693,15693,1,1377,1,1,true,false};
    original.acceptedAt=100;
    O::Observation accepted{O::Path::ClientQuestAccept,O::Kind::Quest,b.guid,b.account,108744,123,1,0,true,false};
    accepted.sourceEntry=15693; accepted.questAccept.emplace();
    auto& f=*accepted.questAccept;
    f.priorStatusAbsent=f.priorLogAbsent=f.priorRewardAbsent=f.priorObjectiveRowAbsent=true;
    f.activeIncompleteAfter=f.objectiveRowAfter=true;
    f.requiredNpcOrGo[0]=15818; f.requiredNpcOrGoCounts[0]=1;
    auto request=G::PrepareCandidate(original,accepted,b.guid,b.account,987);
    assert(request && request->sequence==0 && request->occurrence.requestKey=="IPNQ1:91:103:0" &&
        request->occurrence.startedAt==100 && request->startedAt==100 && request->generation==103 &&
        request->baseline==bytes && request->commissionAudit=="fixture" && request->epoch==987 &&
        request->freshStart==N::Encode(original.route) && request->nokhorGiver &&
        request->nokhorGiver->spawn==456 && request->occurrence.canonicalStart.find(":IPNG1:123:456:")!=std::string::npos);
    assert(T::BuildDurableNokhorAllocation(*request,original.route,&*original.retryCursor));
    auto forged=*request; forged.nokhorGiver->spawn++;
    assert(!T::BuildQuestAllocation(forged,&original.route,false,&*original.retryCursor));
    auto different=original; different.giver->spawn++;
    auto other=G::PrepareCandidate(different,accepted,b.guid,b.account,987);
    assert(other && other->occurrence.requestKey==request->occurrence.requestKey &&
        other->occurrence.canonicalStart!=request->occurrence.canonicalStart);
    auto refuse=[&](N::PreAccept const& x,O::Observation const& a)
    { assert(!G::PrepareCandidate(x,a,b.guid,b.account,987)); };
    different=original; different.giver.reset(); refuse(different,accepted);
    different=original; different.giver->summoned=true; refuse(different,accepted);
    different=original; different.giver->runtimeGuid++; refuse(different,accepted);
    different=original; different.giver->zone=1; refuse(different,accepted);
    different=original; different.retryCursor.reset(); refuse(different,accepted);
    different=original; different.acceptedAt=89; refuse(different,accepted);
    auto badAccept=accepted; badAccept.questAccept->npcOrGoCreditAfter[0]=1; refuse(original,badAccept);
    badAccept=accepted; badAccept.path=O::Path::ClientQuestTurnIn; refuse(original,badAccept);
    assert(!O::MayCertify(accepted));
    std::cout << "PASS original native acceptance constructs exact durable allocation candidate, giver drift refused; no write or authority\n";
    std::cout << "PASS native Nokhor commission gate: strict IPB1, owner/epoch, ready route, prior reward refusal; no authority\n";
}
