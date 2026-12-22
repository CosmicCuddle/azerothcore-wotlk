#include "AltProgressionNaturalOrigin.h"
#include <cassert>
#include <initializer_list>
using namespace Acore::AltProgressionNaturalOrigin;
int main()
{
    assert(BlocksAdministrativeCreatureDamage(true,1,15818,15818));
    assert(BlocksAdministrativeCreatureDamage(true,1,123,15818));
    assert(BlocksAdministrativeCreatureDamage(true,1,15818,123));
    assert(BlocksAdministrativeCreatureDamage(true,531,15589,15589));
    assert(BlocksAdministrativeCreatureDamage(true,531,15727,15727));
    assert(BlocksAdministrativeCreatureDamage(true,531,123,15727));
    assert(!BlocksAdministrativeCreatureDamage(false,531,15727,15727));
    assert(!BlocksAdministrativeCreatureDamage(false,1,15818,15818));
    assert(!BlocksAdministrativeCreatureDamage(true,531,15818,15818));
    assert(!BlocksAdministrativeCreatureDamage(true,1,15727,15727));
    assert(!BlocksAdministrativeCreatureDamage(true,531,15517,15517));
    assert(BlocksAdministrativeEncounterState(true,531,8));
    assert(!BlocksAdministrativeEncounterState(false,531,8));
    assert(!BlocksAdministrativeEncounterState(true,531,7));
    assert(!BlocksAdministrativeEncounterState(true,531,717));
    assert(!BlocksAdministrativeEncounterState(true,533,8));
    Observation q{Path::ClientQuestTurnIn,Kind::Quest,10,42,8743,123,1,0,true,true};
    assert(IsOrdinaryPathCandidate(q) && !MayCertify(q));
    for (auto path : {Path::Unknown,Path::AdministrativeQuestReward,Path::AdministrativeKill,Path::RewardedCreatureKill,Path::ClientQuestBeforeSave})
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
    // Synthetic transport validation only, not real trusted completion proof.
    TrustBinding trust{10,42,1,7,11,TrustStatus::Active,true};
    AttemptBinding attempt{10,42,1,7,{4,5},Kind::Quest,4,8743,8743,true};
    CompletionBinding completed{q,{4,5},{4,6},8743,7,11,true,true,true};
    assert(PendingShapeMatches(trust,attempt,completed,1));
    assert(!MayCertify(completed.credit));
    auto key=EncodeEventKey(completed.completion,attempt.kind,attempt.stage,attempt.milestoneId);
    assert(key && key->size()==26 && key->substr(0,4)=="IPN1");
    assert(static_cast<unsigned char>((*key)[20])==1);
    assert(static_cast<unsigned char>((*key)[21])==4);
    assert(*key!=*EncodeEventKey({4,7},Kind::Quest,4,8743));
    assert(*key!=*EncodeEventKey({4,6},Kind::Quest,4,108743));
    assert(*key!=*EncodeEventKey({5,6},Kind::Quest,4,8743));
    assert(!EncodeEventKey({0,6},Kind::Quest,4,8743));
    assert(!EncodeEventKey({4,6},Kind::Quest,7,8743));
    assert(!EncodeEventKey({4,6},Kind::Encounter,7,8743));
    assert(!EncodeEventKey({4,6},Kind::Encounter,11,23863));
    auto changedTrust=trust; changedTrust.status=TrustStatus::Suspended;
    assert(!PendingShapeMatches(changedTrust,attempt,completed,1));
    changedTrust=trust; changedTrust.generation++;
    assert(!PendingShapeMatches(changedTrust,attempt,completed,1));
    changedTrust=trust; changedTrust.preparationEpoch++;
    assert(!PendingShapeMatches(changedTrust,attempt,completed,1));
    changedTrust=trust; changedTrust.verifiedBaseline=false;
    assert(!PendingShapeMatches(changedTrust,attempt,completed,1));
    auto changedAttempt=attempt; changedAttempt.freshAfterCommission=false;
    assert(!PendingShapeMatches(trust,changedAttempt,completed,1));
    changedAttempt=attempt; changedAttempt.account=43;
    assert(!PendingShapeMatches(trust,changedAttempt,completed,1));
    auto changed=completed; changed.attempt.sequence++;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.canonicalRoute++;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.canonicalCompletionVerified=false;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.sourceCreditVerified=false;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.interventionClear=false;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.credit.path=Path::AdministrativeQuestReward;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    changed=completed; changed.credit.guid++;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    assert(!PendingShapeMatches(trust,attempt,completed,0));
    assert(!PendingShapeMatches(trust,attempt,completed,2));
    // Group credit carries the same completion identity but exact recipient.
    auto boss=b; boss.path=Path::RewardedCreatureKill;
    AttemptBinding raid{10,42,1,7,{4,8},Kind::Encounter,7,351019,123,true};
    CompletionBinding killed{boss,{4,8},{4,9},123,7,11,true,true,true};
    assert(PendingShapeMatches(trust,raid,killed,1));
    auto bossKey=EncodeEventKey(killed.completion,raid.kind,raid.stage,raid.milestoneId);
    assert(bossKey && static_cast<unsigned char>((*bossKey)[20])==0);
    auto altTrust=trust; altTrust.guid=12;
    auto altRaid=raid; altRaid.guid=12;
    auto altKilled=killed; altKilled.credit.guid=12;
    assert(PendingShapeMatches(altTrust,altRaid,altKilled,1));
    assert(bossKey==EncodeEventKey(altKilled.completion,altRaid.kind,altRaid.stage,altRaid.milestoneId));
    altKilled.credit.recipientEligible=false;
    assert(!PendingShapeMatches(altTrust,altRaid,altKilled,1));
    assert(!MayCertify(killed.credit));
    auto acceptance=q;
    acceptance.path=Path::ClientQuestAccept;
    acceptance.questAccept.emplace();
    acceptance.questAccept->priorStatusAbsent=true;
    acceptance.questAccept->activeIncompleteAfter=true;
    acceptance.questAccept->objectiveRowAfter=true;
    // Acceptance facts must never be accepted as a reward or certification,
    // even if a caller accidentally sets the recipient eligibility bit.
    assert(!IsOrdinaryPathCandidate(acceptance) && !MayCertify(acceptance));
    changed=completed; changed.credit=acceptance;
    assert(!PendingShapeMatches(trust,attempt,changed,1));
    // Source-reviewed Nokhor route: exact zero-to-one actual objective delta,
    // scoped recipient/victim match; still an observation, not certification.
    int recipient=0, stranger=0;
    assert(IsNokhorCredit(108744,15818,15818,0,0,1,1));
    assert(!IsNokhorCredit(108744,15818,999,0,0,1,1));
    assert(!IsNokhorCredit(108744,15818,15818,1,0,1,1));
    assert(!IsNokhorCredit(108744,15818,15818,0,1,2,2));
    {
        QuestCreditScope scope(&recipient,55,Path::RewardedCreatureKill);
        QuestCreditScope::Record(&stranger,55,108744,15818,15818,0,0,1,1);
        QuestCreditScope::Record(&recipient,56,108744,15818,15818,0,0,1,1);
        assert(!scope.Facts());
        {
            QuestCreditScope inner(&recipient,55,Path::AdministrativeKill);
            QuestCreditScope::Record(&recipient,55,108744,15818,15818,0,0,1,1);
            assert(!inner.Facts() && !scope.Facts());
        }
        QuestCreditScope::Record(&recipient,55,108744,15818,15818,0,0,1,1);
        assert(scope.Facts() && scope.Facts()->currentCount==1);
    }
    auto credit=q;
    credit.path=Path::RewardedQuestKillCredit;
    credit.milestoneId=108744;
    credit.sourceEntry=15818;
    credit.questKill=QuestKillFacts{15818,0,0,1,1};
    assert(!IsOrdinaryPathCandidate(credit) && !MayCertify(credit));
    // Exact transient route is one-shot and never grants authority.
    Observation accept{Path::ClientQuestAccept,Kind::Quest,10,42,108744,123,1,0,true,false};
    accept.sourceEntry=15693;
    accept.questAccept.emplace();
    auto& f=*accept.questAccept;
    f.priorStatusAbsent=f.priorLogAbsent=f.priorRewardAbsent=f.priorObjectiveRowAbsent=true;
    f.activeIncompleteAfter=f.objectiveRowAfter=true;
    f.requiredNpcOrGo[0]=15818; f.requiredNpcOrGoCounts[0]=1;
    auto turn=accept;
    turn.path=Path::ClientQuestBeforeSave; turn.recipientEligible=true; turn.questAccept.reset();
    credit.map=1;credit.instance=0;credit.sourceGuid=555;
    NokhorSpawnFacts spawn{650123,15818,15818,15818,1,65536,1,
        -7644.985840f,1422.093628f,3.326948f,5.378395f,true,false};
    assert(IsReviewedNokhorSpawn(spawn));
    auto otherSpawn=spawn; otherSpawn.spawn=650128;
    assert(!IsReviewedNokhorSpawn(otherSpawn)); // mismatched placement
    otherSpawn.x=-7830.405273f;otherSpawn.y=851.316223f;otherSpawn.z=-4.844313f;otherSpawn.orientation=4.929938f;
    assert(IsReviewedNokhorSpawn(otherSpawn));
    otherSpawn.spawn=650133;otherSpawn.x=-6322.091797f;otherSpawn.y=738.599060f;
    otherSpawn.z=8.332182f;otherSpawn.orientation=2.500710f;
    assert(IsReviewedNokhorSpawn(otherSpawn));
    auto invalidSpawn=spawn;invalidSpawn.spawn=123;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    invalidSpawn=spawn;invalidSpawn.summoned=true;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    invalidSpawn=spawn;invalidSpawn.dbData=false;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    invalidSpawn=spawn;invalidSpawn.originalEntry=1;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    invalidSpawn=spawn;invalidSpawn.phase=1;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    invalidSpawn=spawn;invalidSpawn.x+=1;assert(!IsReviewedNokhorSpawn(invalidSpawn));
    NokhorTrail trail;
    assert(trail.Accept(accept,7) && !trail.Credit(credit,7)); // no source match
    credit.nokhorSpawn=invalidSpawn;
    assert(trail.Accept(accept,7) && !trail.Credit(credit,7));
    credit.nokhorSpawn=spawn;
    assert(!trail.Take(turn,7));
    assert(trail.Accept(accept,7));
    assert(!trail.Take(turn,7)); // no actual kill observation
    assert(trail.Accept(accept,7) && trail.Credit(credit,7));
    assert(!trail.Take(turn,8)); // successor attachment
    assert(trail.Accept(accept,7) && trail.Credit(credit,7));
    auto observed=trail.Take(turn,7);
    assert(observed && observed->epoch==7 && observed->acceptGiver==123 && observed->creditedVictim==555 && observed->creditedSpawn==650123);
    turn.nokhorTrail=observed;
    assert(!MayCertify(turn) && !IsOrdinaryPathCandidate(turn) && !trail.Take(turn,7));
    assert(trail.Accept(accept,7));
    trail.Reset();
    assert(!trail.Credit(credit,7));
    auto stale=accept; stale.questAccept->priorObjectiveRowAbsent=false;
    assert(!trail.Accept(stale,7));
    assert(trail.Accept(accept,7)); auto wrong=credit; wrong.guid=11;
    assert(!trail.Credit(wrong,7) && !trail.Take(turn,7));
    auto raidCredit=b; raidCredit.path=Path::RewardedCreatureKill;
    raidCredit.milestoneId=15727; raidCredit.map=531; raidCredit.instance=7; raidCredit.sourceGuid=222;
    CthunStart start{111,222,11,22,531,7,0};
    assert(start.Valid());
    {
        CthunDeathScope scope(&victim);
        CthunDeathScope::Capture(&victim,100,raidCredit);
        auto alt=raidCredit; alt.guid=12;
        CthunDeathScope::Capture(&victim,101,alt);
        CthunDeathScope::Finish(&victim,start,222,22,531,7,0,false);
        assert(!scope.Completed());
        {
            CthunDeathScope nestedScope(nullptr);
            CthunDeathScope::Finish(&victim,start,222,22,531,7,0,true);
            assert(!scope.Completed());
        }
        CthunDeathScope::Finish(&victim,start,222,22,531,8,0,true);
        assert(!scope.Completed());
        CthunDeathScope::Finish(&victim,start,222,22,531,7,0,true);
        auto* result=scope.Completed();
        assert(result && result->size()==2 && (*result)[1].credit.guid==12);
        assert((*result)[0].credit.path==Path::CthunTerminalCredit);
        assert(!IsOrdinaryPathCandidate((*result)[0].credit) && !MayCertify((*result)[0].credit));
    }
    {
        CthunDeathScope scope(&victim);
        CthunDeathScope::Capture(&victim,100,raidCredit);
        CthunDeathScope::Capture(&victim,100,raidCredit);
        CthunDeathScope::Finish(&victim,start,222,22,531,7,0,true);
        assert(!scope.Completed());
    }
}
