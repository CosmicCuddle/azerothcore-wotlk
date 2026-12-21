// CosmicCuddle: synthetic occurrence allocation/completion, no gameplay.
#include "AltProgressionTrustedSaveSql.h"
#include "AltProgressionSettlementRecoveryRead.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "../../src/server/game/Entities/Player/AltProgressionRewardSettlement.h"
#include "IndividualProgressionForwardCommissionSql.h"
#include "IndividualProgressionNokhorRouteReadSql.h"
#include "IndividualProgressionForwardBaseline.h"
#include "IndividualProgressionForwardReadSql.h"
#include "IndividualProgressionForwardAssertionSql.h"
#include "IndividualProgressionForwardOfferSql.h"
#include "IndividualProgressionProtectedPurchaseSql.h"
#include "DatabaseEnv.h"
#include "QueryResult.h"
#include "Field.h"
#include "MySQLThreading.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <cstdio>
#include <string_view>
namespace T=Acore::AltProgressionTrustedSave;
using R=decltype(CharacterDatabase)::ExclusiveIdleResult;
static bool Env(char const* k,std::string_view expected)
{
    auto* v=std::getenv(k); return v && std::string_view(v)==expected;
}
static bool Safe(std::string_view s)
{
    constexpr std::string_view prefix="127.0.0.1;",suffix=";trustwriter;trustwriter;ip_trust_writer_harness";
    if (!s.starts_with(prefix) || !s.ends_with(suffix) || s.size()<=prefix.size()+suffix.size()) return false;
    auto port=s.substr(prefix.size(),s.size()-prefix.size()-suffix.size());
    unsigned n=0; auto parsed=std::from_chars(port.data(),port.data()+port.size(),n);
    return parsed.ec==std::errc{} && parsed.ptr==port.data()+port.size() && n && n<=65535;
}
static bool Predicate(std::string const& sql)
{
    auto row=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
}
static R Submit(T::Step const& step,bool inject=false)
{
    auto tx=CharacterDatabase.BeginTransaction();
    tx->Append(step.statement);
    return CharacterDatabase.TryExclusiveIdleTransactionOnce(inject?"1":step.precondition,tx,step.committedProof);
}
static R SubmitSettlement(T::SettlementPlan const& plan,bool inject=false,bool failLast=false)
{
    auto tx=CharacterDatabase.BeginTransaction();
    for (auto const& sql:plan.statements) tx->Append(sql);
    if (failLast)
        tx->Append("UPDATE ip_alt_trust_scope SET revision=0 WHERE scope_kind=0 AND scope_id=1");
    return CharacterDatabase.TryExclusiveIdleTransactionOnce(inject?"1":plan.precondition,tx,plan.committedProof);
}
static uint64 Lookup(T::OccurrenceStart const& start)
{
    auto query=T::LookupAllocatedOccurrence(start);
    assert(query);
    auto row=CharacterDatabase.Query(*query);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull()?row->Fetch()[0].Get<uint64>():0;
}
static uint64 RecipientId(T::RecipientStart const& s)
{
    auto query=T::LookupAllocatedRecipient(s);
    assert(query);
    auto row=CharacterDatabase.Query(*query);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull()?row->Fetch()[0].Get<uint64>():0;
}
static void Test(bool failFinalization=false,bool failPrepare=false,bool earlierSource=false)
{
    assert(Predicate("DATABASE()='ip_trust_writer_harness' AND CURRENT_USER() LIKE 'trustwriter@%'"));
    T::OccurrenceStart s{91,4,100,1,351019,77,7,0,std::string("\0request'\\",10),std::string("\0start\xFF",7)};
    auto invalid=s; invalid.domain=0;
    assert(!T::BuildOccurrenceAllocation(invalid));
    invalid=s; invalid.canonicalStart.assign(1025,'x');
    assert(!T::BuildOccurrenceAllocation(invalid));
    auto stale=s; stale.realmRevision=3;
    auto stalePlan=T::BuildOccurrenceAllocation(stale);
    assert(stalePlan && Submit(*stalePlan)==R::PreconditionRejected);
    assert(Submit(*stalePlan,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=0"));
    {
        auto rejected=s;
        rejected.requestKey="fixture-injected-allocation-failure";
        rejected.canonicalStart="fixture-injected-allocation-start";
        auto failingPlan=T::BuildOccurrenceAllocation(rejected);
        assert(failingPlan && Predicate(failingPlan->precondition));
        assert(CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(rejected)==R::Uncertain);
        assert(!Lookup(rejected));
        auto sameRequest=rejected; sameRequest.canonicalStart="fixture-replacement-start";
        auto sameStart=rejected; sameStart.requestKey="fixture-replacement-request";
        assert(Predicate(T::BuildOccurrenceAllocation(sameRequest)->precondition) &&
            Predicate(T::BuildOccurrenceAllocation(sameStart)->precondition));
        assert(CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(sameRequest)==R::Unavailable &&
            CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(sameStart)==R::Unavailable &&
            CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(rejected)==R::Unavailable);
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=0"));
        auto questOnly=s; questOnly.kind=1;
        assert(CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(questOnly)==R::Unavailable);
        assert(CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(invalid)==R::Unavailable);
        assert(CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(stale)==R::PreconditionRejected);
        std::puts("PASS failed shared allocation retains exact request/start hold before gate release; no readback clearance");
    }
    auto plan=T::BuildOccurrenceAllocation(s);
    assert(plan && CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(s)==R::VerifiedCommit);
    auto id=Lookup(s);
    assert(id && CharacterDatabase.TryAllocateTrustedBossOccurrenceOnce(s)==R::PreconditionRejected && Lookup(s)==id);
    std::puts("PASS typed shared boss allocation and independent zero-sequence request; replay refused");
    auto conflict=s; conflict.canonicalStart="different";
    auto conflictPlan=T::BuildOccurrenceAllocation(conflict);
    assert(conflictPlan && Submit(*conflictPlan)==R::PreconditionRejected && !Lookup(conflict));
    conflict=s; conflict.requestKey="different-request";
    conflictPlan=T::BuildOccurrenceAllocation(conflict);
    assert(conflictPlan && Submit(*conflictPlan)==R::PreconditionRejected);
    T::RecipientStart a{s,id,101,1,90,99,5,6,100,72001,42,1,
        std::string("\0base\xFF",6),"fixture-a",std::string("\0fresh\xFF",7)};
    T::RecipientStart b=a; b.guid=72002; b.generation=102; b.epoch=100;
    b.characterRevision=7; b.commissionAudit="fixture-b";
    auto staleA=a; staleA.characterRevision=5;
    auto staleAttempt=T::BuildRecipientAllocation(staleA);
    assert(staleAttempt && Submit(*staleAttempt)==R::PreconditionRejected);
    assert(Submit(*staleAttempt,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt)=0"));
    auto foreign=a; foreign.account=43;
    auto foreignPlan=T::BuildRecipientAllocation(foreign);
    assert(foreignPlan && Submit(*foreignPlan)==R::PreconditionRejected);
    auto planA=T::BuildRecipientAllocation(a), planB=T::BuildRecipientAllocation(b);
    assert(planA && planB && Submit(*planA)==R::VerifiedCommit && Submit(*planB)==R::VerifiedCommit);
    auto aid=RecipientId(a),bid=RecipientId(b);
    assert(aid && bid && aid!=bid);
    // Third registered recipient from another account. A positively
    // complete terminal fixture will establish that C received no credit.
    T::RecipientStart noCredit{s,id,103,1,90,100,5,8,100,72003,43,1,
        std::string("\0base\xFF",6),"fixture-c","fixture-left-before-credit"};
    auto third=T::BuildRecipientAllocation(noCredit);
    assert(third && Submit(*third)==R::VerifiedCommit);
    auto thirdId=RecipientId(noCredit); assert(thirdId && thirdId!=aid && thirdId!=bid);
    assert(Submit(*planA)==R::PreconditionRejected && RecipientId(a)==aid);
    auto changed=a; changed.freshStart="not-the-original-start";
    auto changedPlan=T::BuildRecipientAllocation(changed);
    assert(changedPlan && Submit(*changedPlan)==R::PreconditionRejected && !RecipientId(changed));
    T::OccurrenceCompletion done{s,id,101,std::string("\0proof\xFF",7)};
    auto wrong=done; wrong.start.realmRevision=3;
    auto wrongPlan=T::BuildOccurrenceCompletion(wrong);
    assert(wrongPlan && Submit(*wrongPlan)==R::PreconditionRejected && Submit(*wrongPlan,true)==R::Uncertain);
    assert(Lookup(s)==id);
    T::RecipientCredit creditA{a,done,aid,102,std::string("\0credit\xFF",8)};
    auto ca=T::BuildRecipientCredit(creditA);
    assert(ca && Submit(*ca)==R::PreconditionRejected); // occurrence not complete
    auto complete=T::BuildOccurrenceCompletion(done);
    {
        T::RegisteredOccurrenceCompletion shared{done,{{a,aid},{b,bid},{noCredit,thirdId}}};
        auto exact=T::BuildRegisteredOccurrenceCompletion(shared);
        assert(complete && exact && Predicate(exact->precondition));
        auto omitted=shared; omitted.recipients.pop_back();
        auto incomplete=T::BuildRegisteredOccurrenceCompletion(omitted);
        assert(incomplete && CharacterDatabase.TryCompleteTrustedOccurrenceOnce(omitted)==R::PreconditionRejected &&
            Submit(*incomplete,true)==R::Uncertain);
        auto stale=shared; ++stale.recipients.back().start.epoch;
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(stale)==R::PreconditionRejected);
        auto duplicated=shared; duplicated.recipients.push_back(duplicated.recipients.front());
        assert(!T::BuildRegisteredOccurrenceCompletion(duplicated));
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(shared,{a.guid,a.epoch})==R::Unavailable);
        // No active player token is needed for a shared completion.
        // Each exact original pending recipient remains unchanged.
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(shared)==R::VerifiedCommit &&
            Predicate(exact->committedProof) &&
            CharacterDatabase.TryCompleteTrustedOccurrenceOnce(shared)==R::PreconditionRejected);
        std::puts("PASS shared typed completion exact original registration partition and replay; no individual credit");
    }
    assert(Submit(*complete)==R::PreconditionRejected && Predicate(complete->committedProof));
    assert(Submit(*plan)==R::PreconditionRejected && !Lookup(s));
    auto staleCredit=creditA; staleCredit.start.accountRevision=4;
    auto staleC=T::BuildRecipientCredit(staleCredit);
    assert(staleC && Submit(*staleC)==R::PreconditionRejected && Submit(*staleC,true)==R::Uncertain);
    assert(Submit(*ca)==R::VerifiedCommit && Submit(*ca)==R::PreconditionRejected);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=0)=2"));
    T::RecipientCredit creditB{b,done,bid,103,"second-recipient"};
    auto cb=T::BuildRecipientCredit(creditB);
    assert(cb && Submit(*cb)==R::VerifiedCommit && Submit(*cb)==R::PreconditionRejected);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1 AND revision=2)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event)=0"));
    std::puts("PASS native occurrence and separate recipient allocation, exact binary credit, stale/conflicting refusal, independent pending credit; zero earned authority");

    // Only B has an already persisted stage-7 marker in the fixture.
    // A's missing marker must refuse even if the outer check is bypassed.
    T::Settlement settleA{creditA,1,0,104,0};
    auto sa=T::BuildRecipientSettlement(settleA);
    assert(sa && SubmitSettlement(*sa)==R::PreconditionRejected);
    assert(SubmitSettlement(*sa,true)==R::Uncertain);
    T::Settlement settleB{creditB,1,0,104,0};
    auto sb=T::BuildRecipientSettlement(settleB);
    assert(sb && SubmitSettlement(*sb,false,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_natural_event)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_scope WHERE scope_kind=2 AND natural_revision=1)=2"));
    assert(SubmitSettlement(*sb)==R::VerifiedCommit && SubmitSettlement(*sb)==R::PreconditionRejected);
    assert(Predicate(sb->committedProof));
    using D=T::TerminalRecipientDisposition;
    T::CompletedNoncreditDisposition noncredit{done,104,"fixture-terminal-noncredit",{
        {a,aid,D::CreditedRecorded,102,0,creditA.exactCredit},
        {b,bid,D::CreditedSettled,103,104,creditB.exactCredit},
        {noCredit,thirdId,D::NotCredited,0,0,{}}}};
    auto unknown=noncredit; unknown.recipients[2].disposition=D::Unknown;
    assert(!T::BuildCompletedNoncreditDisposition(unknown));
    auto duplicateTerminalRecipient=noncredit;
    duplicateTerminalRecipient.recipients.push_back(duplicateTerminalRecipient.recipients.back());
    assert(!T::BuildCompletedNoncreditDisposition(duplicateTerminalRecipient));
    auto omitted=noncredit; omitted.recipients.erase(omitted.recipients.begin());
    auto incomplete=T::BuildCompletedNoncreditDisposition(omitted);
    assert(incomplete && SubmitSettlement(*incomplete)==R::PreconditionRejected &&
        SubmitSettlement(*incomplete,true)==R::Uncertain);
    auto falseClassification=noncredit;
    falseClassification.recipients[0]={a,aid,D::NotCredited,0,0,{}};
    auto falsePlan=T::BuildCompletedNoncreditDisposition(falseClassification);
    assert(falsePlan && SubmitSettlement(*falsePlan)==R::PreconditionRejected &&
        SubmitSettlement(*falsePlan,true)==R::Uncertain);
    auto staleTerminal=noncredit; ++staleTerminal.recipients[1].start.epoch;
    auto staleTerminalPlan=T::BuildCompletedNoncreditDisposition(staleTerminal);
    assert(staleTerminalPlan && SubmitSettlement(*staleTerminalPlan)==R::PreconditionRejected &&
        SubmitSettlement(*staleTerminalPlan,true)==R::Uncertain);
    auto nc=T::BuildCompletedNoncreditDisposition(noncredit);
    assert(nc && Predicate(nc->precondition) && !Predicate(nc->committedProof));
    assert(SubmitSettlement(*nc,false,true)==R::Uncertain && Predicate(nc->precondition));
    {
        assert(CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(unknown)==R::Unavailable);
        assert(CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(omitted)==R::PreconditionRejected);
        assert(CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(staleTerminal)==R::PreconditionRejected);
        assert(CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(noncredit)==R::VerifiedCommit &&
            Predicate(nc->committedProof) &&
            CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(noncredit)==R::PreconditionRejected);
        std::puts("PASS typed completed boss noncredit disposition through protected submission gate");
    }
    assert(Predicate(ca->committedProof) && Predicate(sb->committedProof) &&
        Predicate(complete->committedProof) &&
        Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=72003)"));
    std::puts("PASS completed occurrence noncredit exact complete partition, credited/settled preservation, rollback and replay; synthetic only");
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=2)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002 AND ordinal=1)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72001)=0"));

    // Second synthetic occurrence for B: a mapped quest. The actual
    // production template/acquisition proof is NOT established by this.
    auto quest=s; quest.startedAt=105; quest.eventId=8743; quest.stage=4; quest.kind=1;
    quest.requestKey="quest-request"; quest.canonicalStart="fixture-quest-start";
    auto qb=b; qb.occurrence=quest; qb.sequence=0; qb.startedAt=105; qb.freshStart="fixture-quest-fresh";
    namespace OwnerFence=Acore::CharacterWriteOrdering::Fence;
    auto oldOwner=CharacterDatabase.AdmitCharacterLoad(qb.guid);
    assert(oldOwner.Allowed() && CharacterDatabase.ReleaseCharacterLoad(oldOwner.token)==OwnerFence::ReleaseResult::Released);
    auto questOwner=CharacterDatabase.AdmitCharacterLoad(qb.guid);
    assert(questOwner.Allowed() && questOwner.token.epoch!=oldOwner.token.epoch);
    qb.epoch=questOwner.token.epoch;
    {
        auto plan=T::BuildQuestAllocation(qb); assert(plan && Predicate(plan->precondition));
        auto stale=qb; stale.epoch=oldOwner.token.epoch;
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(oldOwner.token,stale)==R::Unavailable &&
            CharacterDatabase.TryAllocateTrustedQuestOnce(oldOwner.token,qb)==R::Unavailable);
        auto foreign=qb; foreign.guid=72003;
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,foreign)==R::Unavailable);
        auto staleScope=qb; staleScope.characterRevision=1;
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,staleScope)==R::PreconditionRejected);
        auto badSequence=qb; badSequence.sequence=1;
        assert(!T::BuildQuestAllocation(badSequence));
        auto failed=qb; failed.occurrence.requestKey="fixture-failed-quest-request";
        failed.occurrence.canonicalStart="fixture-failed-quest-start";
        failed.freshStart="fixture-injected-quest-registration-failure";
        auto failure=T::BuildQuestAllocation(failed);
        assert(failure && Predicate(failure->precondition));
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,failed)==R::Uncertain &&
            !Lookup(failed.occurrence));
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=1"));
        failed.freshStart="fixture-replacement-quest-fresh";
        assert(Predicate(T::BuildQuestAllocation(failed)->precondition) &&
            CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,failed)==R::Unavailable);
        auto exclusion=CharacterDatabase.AdmitCharacterLoad(72995);
        assert(exclusion.Allowed() && CharacterDatabase.ReleaseCharacterLoad(exclusion.token)==OwnerFence::ReleaseResult::Released);
        assert(CharacterDatabase.BeginCharacterPurchaseProtection(72995,176005)==OwnerFence::BeginResult::Protected);
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,qb)==R::Unavailable &&
            !Lookup(quest));
        assert(CharacterDatabase.EndCharacterPurchaseProtection(72995,176005)==OwnerFence::EndResult::Ended);
        auto successor=CharacterDatabase.AdmitCharacterLoad(72995);
        assert(successor.Allowed() && CharacterDatabase.ReleaseCharacterLoad(successor.token)==OwnerFence::ReleaseResult::Released);
        assert(CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,qb)==R::VerifiedCommit &&
            Predicate(plan->committedProof) &&
            CharacterDatabase.TryAllocateTrustedQuestOnce(questOwner.token,qb)==R::PreconditionRejected);
        std::puts("PASS atomic attached quest allocation and sole recipient, stale/foreign/purchase exclusion, rejected second insert rollback and sticky hold");
    }
    auto qid=Lookup(quest); assert(qid && qid!=id);
    qb.sequence=qid;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(questOwner.token,qb)==R::Unavailable);
    auto qaid=RecipientId(qb); assert(qaid && qaid!=bid);
    T::OccurrenceCompletion qdone{quest,qid,106,"fixture-quest-proof"};
    auto qcp=T::BuildOccurrenceCompletion(qdone); assert(qcp);
    T::RecipientCredit qcredit{qb,qdone,qaid,107,"fixture-quest-credit"};
    {
        auto attachedCredit=T::BuildRecipientCredit(qcredit,true);
        assert(attachedCredit && !Predicate(attachedCredit->precondition));
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(questOwner.token,qcredit)==R::PreconditionRejected);
        T::RegisteredOccurrenceCompletion questCompletion{qdone,{{qb,qaid}}};
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(questCompletion)==R::Unavailable);
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(questCompletion,oldOwner.token)==R::Unavailable);
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(questCompletion,questOwner.token)==R::VerifiedCommit &&
            Predicate(attachedCredit->precondition));
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(questCompletion,questOwner.token)==R::PreconditionRejected);
        std::puts("PASS quest typed completion requires exact attached original owner");
        auto staleCredit=qcredit; staleCredit.start.epoch=oldOwner.token.epoch;
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(oldOwner.token,staleCredit)==R::Unavailable);
        auto foreignCreditOwner=CharacterDatabase.AdmitCharacterLoad(72003);
        assert(foreignCreditOwner.Allowed());
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(foreignCreditOwner.token,qcredit)==R::Unavailable);
        assert(CharacterDatabase.ReleaseCharacterLoad(foreignCreditOwner.token)==OwnerFence::ReleaseResult::Released);
        auto creditExcludedOwner=CharacterDatabase.AdmitCharacterLoad(72997);
        assert(creditExcludedOwner.Allowed() &&
            CharacterDatabase.ReleaseCharacterLoad(creditExcludedOwner.token)==OwnerFence::ReleaseResult::Released);
        assert(CharacterDatabase.BeginCharacterPurchaseProtection(72997,176003)==OwnerFence::BeginResult::Protected);
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(questOwner.token,qcredit)==R::Unavailable &&
            Predicate(attachedCredit->precondition));
        assert(CharacterDatabase.EndCharacterPurchaseProtection(72997,176003)==OwnerFence::EndResult::Ended);
        auto creditExcludedSuccessor=CharacterDatabase.AdmitCharacterLoad(72997);
        assert(creditExcludedSuccessor.Allowed() &&
            CharacterDatabase.ReleaseCharacterLoad(creditExcludedSuccessor.token)==OwnerFence::ReleaseResult::Released);
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(questOwner.token,qcredit)==R::VerifiedCommit &&
            Predicate(attachedCredit->committedProof));
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(questOwner.token,qcredit)==R::PreconditionRejected);
        std::puts("PASS attached credit exact original owner, completed occurrence, purchase exclusion and replay; no authority grant");
    }
    T::Settlement qsettle{qcredit,2,2,108,1};
    auto qs=T::BuildRecipientSettlement(qsettle); assert(qs);
    // The fixture deliberately lacks the actual rewarded source quest.
    assert(SubmitSettlement(*qs)==R::PreconditionRejected && SubmitSettlement(*qs,true)==R::Uncertain);
    // New bounded candidate: neither source nor hidden marker is
    // persisted. The actual reward-row writes and event commit together.
    auto native=T::BuildNativeSourceMarkerSettlement({qsettle,false});
    auto earlier=T::BuildNativeSourceMarkerSettlement({qsettle,true});
    assert(native && earlier && Predicate(native->precondition));
    assert(SubmitSettlement(*earlier)==R::PreconditionRejected);
    assert(SubmitSettlement(*native,false,true)==R::Uncertain && Predicate(native->precondition));
    assert(!Predicate(T::PersistedSource(qb)) &&
        Predicate("NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest IN (8743,66004))"));
    // An inactive existing source is not equivalent to absence. Native
    // INSERT IGNORE would leave it inactive, not reactivate it.
    T::Step inactive{"NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743)",
        "INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (72002,8743,0)",
        "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743 AND active=0)"};
    assert(Submit(inactive)==R::VerifiedCommit);
    assert(SubmitSettlement(*native)==R::PreconditionRejected &&
        SubmitSettlement(*native,true)==R::Uncertain &&
        SubmitSettlement(*earlier)==R::PreconditionRejected && Predicate(inactive.committedProof));
    T::Step inactiveRewardCleanup{inactive.committedProof,"DELETE FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743 AND active=0",inactive.precondition};
    assert(Submit(inactiveRewardCleanup)==R::VerifiedCommit && Predicate(native->precondition));
    if (earlierSource)
    {
        // A separate native-equivalent INSERT IGNORE fixture commits the
        // actual source before marker settlement. This is not attestation
        // of a live RewardQuest callback or of its queued save.
        T::Step saveSource{
            "NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743)",
            "INSERT IGNORE INTO character_queststatus_rewarded(guid,quest,active) VALUES (72002,8743,1)",
            "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743 AND active=1)"};
        assert(Submit(saveSource)==R::VerifiedCommit && Predicate(earlier->precondition) &&
            !Predicate(native->precondition));
        // Prove that a failed marker/event transaction does NOT roll back
        // the independently committed source. No trusted runtime retry:
        // this forced rollback uses only the disposable raw builder fixture.
        assert(SubmitSettlement(*earlier,false,true)==R::Uncertain &&
            Predicate(saveSource.committedProof) && Predicate(earlier->precondition) &&
            Predicate("NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=66004)"));
        T::NativeSourceMarkerSave request{qsettle,true};
        auto intent=T::BuildDurableSettlementIntent(request);
        assert(intent && Predicate(intent->prepare.precondition));
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,{qsettle,false})==R::PreconditionRejected);
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,request)==R::VerifiedCommit &&
            Predicate(intent->finish.committedProof) && Predicate(earlier->committedProof) &&
            Predicate(saveSource.committedProof));
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,request)==R::PreconditionRejected &&
            CharacterDatabase.ReleaseCharacterLoad(questOwner.token)==OwnerFence::ReleaseResult::Released);
        assert(Predicate("(SELECT COUNT(*) FROM character_queststatus_rewarded WHERE guid=72002 AND quest IN (8743,66004) AND active=1)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE character_guid=72002 AND state=1)=1"));
        std::puts("PASS earlier independently persisted source retained through marker rollback and exact typed marker/event settlement; no source rewrite or replay; synthetic only");
        return;
    }
    T::NativeSourceMarkerSave typed{qsettle,false};
    auto durableSettlement=T::BuildDurableSettlementIntent(typed);
    assert(durableSettlement && Predicate(durableSettlement->prepare.precondition));
    auto changedIntent=typed; ++changedIntent.settlement.settledAt;
    auto changedDurable=T::BuildDurableSettlementIntent(changedIntent);
    assert(changedDurable && changedDurable->prepare.statement!=durableSettlement->prepare.statement);
    auto oldTyped=typed; oldTyped.settlement.credit.start.epoch=oldOwner.token.epoch;
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(oldOwner.token,oldTyped)==R::Unavailable);
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(oldOwner.token,typed)==R::Unavailable);
    auto otherOwner=CharacterDatabase.AdmitCharacterLoad(72003);
    assert(otherOwner.Allowed());
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(otherOwner.token,typed)==R::Unavailable);
    assert(CharacterDatabase.ReleaseCharacterLoad(otherOwner.token)==OwnerFence::ReleaseResult::Released);
    auto excludedOwner=CharacterDatabase.AdmitCharacterLoad(72998);
    assert(excludedOwner.Allowed() && CharacterDatabase.ReleaseCharacterLoad(excludedOwner.token)==OwnerFence::ReleaseResult::Released);
    assert(CharacterDatabase.BeginCharacterPurchaseProtection(72998,176002)==OwnerFence::BeginResult::Protected);
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,typed)==R::Unavailable);
    assert(Predicate(native->precondition));
    assert(CharacterDatabase.EndCharacterPurchaseProtection(72998,176002)==OwnerFence::EndResult::Ended);
    auto excludedSuccessor=CharacterDatabase.AdmitCharacterLoad(72998);
    assert(excludedSuccessor.Allowed() && CharacterDatabase.ReleaseCharacterLoad(excludedSuccessor.token)==OwnerFence::ReleaseResult::Released);
    namespace RewardDirty=Acore::AltProgressionRewardDirty;
    RewardDirty::Owner dirtyOwner{qb.guid,qb.account,questOwner.token.epoch};
    RewardDirty::Tracker dirty(dirtyOwner);
    using Mutation=RewardDirty::Mutation;
    assert(dirty.Changed(dirtyOwner,8743,Mutation::InsertIgnore));
    assert(dirty.Changed(dirtyOwner,66004,Mutation::InsertIgnore));
    assert(dirty.Changed(dirtyOwner,66005,Mutation::InsertIgnore));
    auto dirtyBefore=dirty.Capture(dirtyOwner,66004,8743);
    assert(dirtyBefore && dirty.Current(dirtyOwner,*dirtyBefore));
    auto wrongAccount=typed; ++wrongAccount.settlement.credit.start.account;
    assert(RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,wrongAccount).outcome==R::Unavailable);
    assert(RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,{qsettle,true}).outcome==R::Unavailable);
    assert(dirty.Current(dirtyOwner,*dirtyBefore));
    if (failPrepare)
    {
        // Actual rejection of the write-ahead intent INSERT. The effect
        // must never be submitted; no durable intent row exists.
        auto dirtyFailure=RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,typed);
        assert(dirtyFailure.outcome==R::Uncertain && !dirtyFailure.acknowledged.count &&
            dirty.Current(dirtyOwner,*dirtyBefore));
        assert(Predicate(native->precondition) && !Predicate(native->committedProof) &&
            !Predicate(durableSettlement->prepare.committedProof) &&
            Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent)=0"));
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,typed)==R::Unavailable);
        assert(CharacterDatabase.ReleaseCharacterLoad(questOwner.token)==OwnerFence::ReleaseResult::Released);
        // A different buyer on the original reference account. Its
        // protected step must fail before SQL even if a predicate passes.
        // Use an inert fixture transaction, not a real purchase.
        auto buyer=CharacterDatabase.AdmitCharacterLoad(72001);
        assert(buyer.Allowed() && CharacterDatabase.ReleaseCharacterLoad(buyer.token)==OwnerFence::ReleaseResult::Released);
        assert(CharacterDatabase.BeginCharacterPurchaseProtection(72001,176006)==OwnerFence::BeginResult::Protected);
        auto tx=CharacterDatabase.BeginTransaction();
        tx->Append("UPDATE characters SET money=money WHERE guid=72001");
        using PR=decltype(CharacterDatabase)::PurchaseStepResult;
        assert(CharacterDatabase.TryAuthorizedPurchaseStepOnce(72001,176006,OwnerFence::Step::Hold,
            "1",tx,"1",nullptr,42)==PR::Unavailable);
        assert(CharacterDatabase.EndCharacterPurchaseProtection(72001,176006)==OwnerFence::EndResult::Ended);
        assert(Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=72001) AND "
            "EXISTS (SELECT 1 FROM characters WHERE guid=72001 AND money=1000) AND "
            "NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest IN (8743,66004))"));
        std::puts("PASS actual intent prepare rejection prevents effect and same-account protected payment despite absent durable intent");
        return;
    }
    if (failFinalization)
    {
        // The disposable BEFORE UPDATE trigger rejects only intent
        // finalization. The actual source/marker/event effect must commit.
        auto dirtyFailure=RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,typed);
        assert(dirtyFailure.outcome==R::Uncertain && !dirtyFailure.acknowledged.count &&
            dirty.Current(dirtyOwner,*dirtyBefore));
        assert(Predicate(native->committedProof) &&
            Predicate(durableSettlement->prepare.committedProof) &&
            !Predicate(durableSettlement->finish.committedProof));
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,typed)==R::Unavailable &&
            CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,changedIntent)==R::Unavailable);
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state=0)=1 AND "
            "(SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"));
        assert(CharacterDatabase.ReleaseCharacterLoad(questOwner.token)==OwnerFence::ReleaseResult::Released);
        auto nextOwner=CharacterDatabase.AdmitCharacterLoad(qb.guid);
        assert(nextOwner.Allowed() && nextOwner.token.epoch!=questOwner.token.epoch);
        auto nextRequest=typed; nextRequest.settlement.credit.start.epoch=nextOwner.token.epoch;
        assert(CharacterDatabase.TrySettleTrustedRecipientOnce(nextOwner.token,nextRequest)==R::Unavailable);
        assert(CharacterDatabase.ReleaseCharacterLoad(nextOwner.token)==OwnerFence::ReleaseResult::Released);
        namespace O=IndividualProgressionForwardOffer;
        namespace S=IndividualProgressionEarnedAuthority::Forward::Sql;
        namespace E=IndividualProgressionEarnedAuthority::EvidencePredicate;
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        // Evidence remains readable and intact; it is the purchase
        // assertion, not the independent evidence, that must refuse.
        auto evidence=S::Read(query,72001,42,1,1);
        assert(evidence);
        auto bound=E::BindForward(174099,72001,42,1,1,*evidence,false);
        assert(bound && !Predicate("1"+bound->For(174099,72001,42,false)));
        assert(!O::Display::Capture(query,72001,42,1,1,false) &&
            !O::CaptureBound(query,174100,72001,42,1,1,false));
        assert(!O::Display::Capture(query,72002,42,1,1,true) &&
            !O::CaptureBound(query,174101,72002,42,1,1,true));
        auto unrelated=O::Display::Capture(query,72104,72104,1,1,false);
        assert(unrelated && unrelated->Bind(query,174102,72104,72104,false));
        std::puts("PASS actual pending settlement refuses affected account forward display/binding and exact purchase assertion; unrelated account unaffected");
        std::puts("PASS actual intent finalization rejection after verified terminal effect; exact pending intent and sticky hold retained, no retry");
        return;
    }
    auto dirtyResult=RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,typed);
    assert(dirtyResult.outcome==R::VerifiedCommit && dirtyResult.acknowledged.count==2 &&
        dirtyResult.acknowledged.quests[0]==8743 && dirtyResult.acknowledged.quests[1]==66004 &&
        !dirty.Current(dirtyOwner,*dirtyBefore) && dirty.Capture(dirtyOwner,66005,std::nullopt));
    assert(RewardDirty::SubmitNewRewards(dirty,dirtyOwner,questOwner.token,typed).outcome==R::Unavailable);
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,typed)==R::PreconditionRejected &&
        Predicate(native->committedProof));
    std::puts("PASS exact typed settlement acknowledges only captured dirty rows after verified commit; unrelated row retained");
    assert(Predicate(durableSettlement->finish.committedProof) && !Predicate(durableSettlement->prepare.precondition) &&
        !Predicate(changedDurable->finish.committedProof));
    std::puts("PASS durable exact settlement intent prepared before effect and finalized on verified commit; no replacement");
    assert(CharacterDatabase.ReleaseCharacterLoad(questOwner.token)==OwnerFence::ReleaseResult::Released);
    assert(CharacterDatabase.TrySettleTrustedRecipientOnce(questOwner.token,typed)==R::Unavailable);
    std::puts("PASS typed attached settlement executor exact original owner, stale/foreign/released refusal, purchase exclusion and replay");
    assert(Predicate(qs->committedProof) && SubmitSettlement(*earlier)==R::PreconditionRejected);
    std::puts("PASS native typed source and marker writes plus earned settlement in one synthetic transaction; inactive refusal and rollback");
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72001)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72002 AND natural_revision=3)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72002 AND revision=3 AND revoked=0)=1 AND"
        " (SELECT COUNT(*) FROM characters WHERE money=1000)=2"));
    std::puts("PASS native atomic recipient settlement, persisted marker/source refusal, forced rollback, independent recipient, append once; synthetic only");

    namespace F=IndividualProgressionEarnedAuthority::Forward;
    namespace S=F::Sql;
    auto read=[](uint32 buyer=72001,uint32 account=42)
    {
        return S::Read([](std::string const& sql){return CharacterDatabase.Query(sql);},buyer,account,1,1);
    };
    auto before=read();
    assert(before && before->evidence.characters.size()==2 && before->evidence.occurrences.size()==2);
    auto const& beforeA=before->evidence.characters[0];
    auto const& beforeB=before->evidence.characters[1];
    assert(beforeA.current.guid==72001 && beforeA.attempts.size()==1 && beforeA.attempts[0].state==1);
    assert(beforeB.current.guid==72002 && beforeB.heads.size()==1 && beforeB.heads[0].events.size()==2 &&
        !beforeB.heads[0].natural.revoked && beforeB.legacy && beforeB.legacy->revision==9);
    assert(beforeA.attempts[0].creditProof && *beforeA.attempts[0].creditProof==creditA.exactCredit);
    assert(!read(72001,43) && !read(99999,42));
    auto missingGateRows=before->rows;
    auto gate=std::find_if(missingGateRows.begin(),missingGateRows.end(),[](auto const& row)
    {return row[0] && *row[0]=="1" && row[1] && *row[1]=="0";});
    assert(gate!=missingGateRows.end());
    missingGateRows.erase(gate);
    assert(!S::Decode(72001,42,1,1,std::move(missingGateRows)));
    namespace A=IndividualProgressionForwardAssertion;
    auto exactBefore=A::Build(72001,42,1,1,*before);
    assert(exactBefore && Predicate(*exactBefore));
    assert(!A::Build(72001,43,1,1,*before));
    namespace E=IndividualProgressionEarnedAuthority::EvidencePredicate;
    constexpr uint64 operation=921001;
    auto bound=E::BindForward(operation,72001,42,1,1,*before,false);
    assert(bound && Predicate("1"+bound->For(operation,72001,42,false)));
    assert(!Predicate("1"+bound->For(operation+1,72001,42,false)));
    assert(!Predicate("1"+bound->For(operation,72002,42,false)));
    assert(!Predicate("1"+bound->For(operation,72001,43,false)));
    assert(!Predicate("1"+bound->For(operation,72001,42,true)));
    assert(!E::BindForward(0,72001,42,1,1,*before,false));
    assert(!E::BindForward(operation,72001,43,1,1,*before,false));
    auto expansionBound=E::BindForward(operation,72001,42,1,1,*before,true);
    assert(expansionBound && Predicate("1"+expansionBound->For(operation,72001,42,true)) &&
        !Predicate("1"+expansionBound->For(operation,72001,42,false)));
    // Synthetic unrelated CHECK target, with a distinct durable postimage
    // for each attempt. A proof already true before submission is invalid.
    // Test rows are disposable observations only, never earned authority.
    auto boundPredicate="1"+bound->For(operation,72001,42,false);
    auto makeCheck=[&](uint32 fixtureEvent)
    {
        auto event=std::to_string(fixtureEvent);
        auto proof="EXISTS (SELECT 1 FROM ip_alt_event_observation WHERE character_guid=72001"
            " AND account_id=42 AND stage=7 AND event_kind=0 AND event_id="+event+" AND observed_at=100)";
        return T::Step{boundPredicate+" AND NOT ("+proof+")",
            "INSERT INTO ip_alt_event_observation(character_guid,account_id,stage,event_kind,event_id,observed_at)"
            " SELECT IF(("+boundPredicate+"),72001,0),42,7,0,"+event+",100",proof};
    };
    auto boundCheck=makeCheck(900001);
    auto staleCheck=makeCheck(900002);
    assert(!Predicate(boundCheck.committedProof) && !Predicate(staleCheck.committedProof));
    assert(Submit(boundCheck)==R::VerifiedCommit && Predicate(boundCheck.committedProof));
    assert(Submit(boundCheck)==R::PreconditionRejected);

    auto changedBytes=*before;
    auto creditRow=std::find_if(changedBytes.rows.begin(),changedBytes.rows.end(),[](auto const& row)
    {return row[0] && *row[0]=="5" && row[20] && !row[20]->empty();});
    assert(creditRow!=changedBytes.rows.end());
    creditRow->at(20)->back()=creditRow->at(20)->back()=='0'?'1':'0';
    auto different=A::Build(72001,42,1,1,changedBytes);
    assert(different && !Predicate(*different));
    auto duplicate=*before;
    duplicate.rows.insert(duplicate.rows.begin(),duplicate.rows.front());
    assert(!A::Build(72001,42,1,1,duplicate));
    // Suspend A before a hypothetical administrative intervention.
    T::ScopeSnapshot scopeA{2,1,72001,42,6,1,89,std::nullopt,"fixture-a","synthetic"};
    T::ScopeSnapshot scopeB{2,1,72002,42,7,3,89,std::nullopt,"fixture-b","synthetic"};
    T::ScopeSuspension suspend{scopeA,109,"fixture-suspend-a","fixture-intervention"};
    auto wrongSuspend=suspend; wrongSuspend.before.revision=5;
    auto wsp=T::BuildScopeSuspension(wrongSuspend);
    assert(wsp && Submit(*wsp)==R::PreconditionRejected && Submit(*wsp,true)==R::Uncertain);
    auto sp=T::BuildScopeSuspension(suspend);
    assert(sp && Submit(*sp)==R::VerifiedCommit && Submit(*sp)==R::PreconditionRejected);
    assert(!Predicate(T::RecipientGate(a)) && Predicate(T::RecipientGate(b)));
    assert(!Predicate(*exactBefore));
    assert(!Predicate(boundPredicate) && Submit(staleCheck)==R::PreconditionRejected);
    auto staleOutcome=Submit(staleCheck,true);
    if (staleOutcome!=R::Uncertain || Predicate(staleCheck.committedProof))
        std::fprintf(stderr,"Bound stale outcome=%d freshProof=%d staleProof=%d\n",
            static_cast<int>(staleOutcome),Predicate(boundCheck.committedProof),Predicate(staleCheck.committedProof));
    assert(staleOutcome==R::Uncertain && !Predicate(staleCheck.committedProof) &&
        Predicate(boundCheck.committedProof) && Predicate("(SELECT COUNT(*) FROM ip_alt_event_observation)=1"));
    std::puts("PASS exact forward evidence operation/buyer/account/scope binding and forced inner stale CHECK refusal; synthetic only");
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE character_guid=72001 AND state=1)=1"));
    assert(SubmitSettlement(*sa)==R::PreconditionRejected);

    // Revoke B's one natural head without changing its scope state, legacy
    // authorization, source rewards, settled attempts, or either balance.
    T::NaturalRevocation rev{scopeB,102,3,110,std::string("\0revoke\xFF",8)};
    auto staleRev=rev; staleRev.character.naturalRevision=4; // valid shape, wrong captured DB revision
    auto sr=T::BuildNaturalRevocation(staleRev);
    assert(sr && SubmitSettlement(*sr)==R::PreconditionRejected && SubmitSettlement(*sr,true)==R::Uncertain);
    auto rp=T::BuildNaturalRevocation(rev);
    assert(rp && SubmitSettlement(*rp,false,true)==R::Uncertain);
    assert(Predicate(qs->committedProof));
    assert(SubmitSettlement(*rp)==R::VerifiedCommit && SubmitSettlement(*rp)==R::PreconditionRejected);
    assert(Predicate(rp->committedProof) && !Predicate(qs->committedProof));
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE character_guid=72002 AND state=2)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72002 AND state=1 AND revision=7 AND natural_revision=4)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_legacy_authorization WHERE character_guid=72002 AND revision=9 AND revoked=0 AND earned_final_mask=1)=1 AND"
        " (SELECT COUNT(*) FROM character_queststatus_rewarded WHERE guid IN (72001,72002))=3 AND"
        " (SELECT COUNT(*) FROM characters WHERE money=1000)=2"));
    std::puts("PASS audited scoped suspension and terminal natural revocation, forced rollback, independent legacy and historical evidence retained; synthetic only");

    // A was suspended, but its pending credit must be explicitly invalidated
    // before the old generation can close. B's shared occurrence is retained.
    auto suspendedA=scopeA; suspendedA.state=0; suspendedA.revision=7;
    suspendedA.changedAt=109; suspendedA.audit=suspend.audit; suspendedA.reason=suspend.reason;
    T::GenerationSnapshot genA{101,1,90,72001,42,1,1,1,a.baseline,a.commissionAudit,std::nullopt,std::nullopt};
    T::GenerationClosure closeA{suspendedA,genA,112,"fixture-close-a"};
    auto cl=T::BuildGenerationClosure(closeA);
    assert(cl && SubmitSettlement(*cl)==R::PreconditionRejected && SubmitSettlement(*cl,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trust_generation WHERE generation=101 AND state=1 AND revision=1)=1"));
    T::AttemptInvalidation inv{suspendedA,genA,a,aid,111,creditA,"fixture-invalidate-a"};
    auto wrongInv=inv; wrongInv.scope.revision=8;
    auto wi=T::BuildAttemptInvalidation(wrongInv);
    assert(wi && Submit(*wi)==R::PreconditionRejected && Submit(*wi,true)==R::Uncertain);
    auto ip=T::BuildAttemptInvalidation(inv);
    assert(ip && Submit(*ip)==R::VerifiedCommit && Submit(*ip)==R::PreconditionRejected);
    assert(Predicate(ip->committedProof));
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE character_guid=72001 AND state=3 AND revision=3 AND credit_proof IS NOT NULL)=1"));
    assert(SubmitSettlement(*cl,false,true)==R::Uncertain && Predicate(ip->committedProof));
    assert(SubmitSettlement(*cl)==R::VerifiedCommit && SubmitSettlement(*cl)==R::PreconditionRejected);
    assert(Predicate(cl->committedProof));
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trust_generation WHERE generation=101 AND state=2 AND revision=2)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72001 AND state=0 AND revision=7 AND natural_revision=2)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE character_guid=72002 AND state=2)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_occurrence WHERE state=1)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72001)=0"));
    std::puts("PASS exact pending attempt invalidation and terminal generation closure, unresolved refusal and rollback, shared history retained; synthetic only");

    auto after=read();
    assert(after && after->rows!=before->rows && after->evidence.characters.size()==2);
    assert(after->evidence.characters[0].scope.state==0 &&
        after->evidence.characters[0].generations[0].state==2 &&
        after->evidence.characters[0].attempts[0].state==3 &&
        after->evidence.characters[0].attempts[0].creditProof==beforeA.attempts[0].creditProof);
    assert(after->evidence.characters[1].heads[0].natural.revoked &&
        after->evidence.characters[1].heads[0].events.size()==2 &&
        after->evidence.characters[1].legacy->revision==9);
    auto exactAfter=A::Build(72001,42,1,1,*after);
    assert(exactAfter && Predicate(*exactAfter) && !Predicate(*exactBefore));
    std::puts("PASS exact forward snapshot predicate, binary proof mutation, duplicate refusal and stale gate/history refusal");
    std::puts("PASS real six-table ResultSet, independent binary evidence, shared occurrence, retained revoked history, stale snapshot and missing gate refusal");
    std::fflush(stdout);
    // Commission an exact clean baseline, while keeping the character
    // scope suspended. The old generation and invalidated credit remain.
    namespace C=IndividualProgressionForwardCommission;
    auto closedA=suspendedA; closedA.naturalRevision=2;
    T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
    T::ScopeSnapshot acct{1,1,42,42,5,0,89,std::nullopt,"fixture-account","synthetic"};
    C::Baseline baseline{72001,42,1000,1,1,60,{},"0 0 0 1 0 0 0 0 "};
    C::Commission commission{realm,acct,closedA,baseline,113,"fixture-new-start"};
    auto malformed=commission; malformed.baseline.receipt="0 0 0 1 0 0 0 0";
    assert(!C::BuildCommission(malformed));
    auto staleCommission=commission; staleCommission.baseline.money=1001;
    auto scp=C::BuildCommission(staleCommission);
    assert(scp && SubmitSettlement(*scp)==R::PreconditionRejected && SubmitSettlement(*scp,true)==R::Uncertain);
    auto wrongRewards=commission; wrongRewards.baseline.rewards[0]=2;
    auto wrp=C::BuildCommission(wrongRewards);
    assert(wrp && SubmitSettlement(*wrp)==R::PreconditionRejected);
    auto cp=C::BuildCommission(commission);
    assert(cp);
    // Refuse a pre-existing tracked active objective row without clearing it.
    T::Step objective{"NOT EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72001 AND quest=8743)",
        "INSERT INTO character_queststatus(guid,quest,status,mobcount1) VALUES (72001,8743,3,1)",
        "EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72001 AND quest=8743 AND mobcount1=1)"};
    assert(Submit(objective)==R::VerifiedCommit);
    assert(SubmitSettlement(*cp)==R::PreconditionRejected && Predicate(objective.committedProof));
    // Fixture cleanup only, never part of commissioning.
    T::Step cleanup{objective.committedProof,
        "DELETE FROM character_queststatus WHERE guid=72001 AND quest=8743 AND mobcount1=1",
        objective.precondition};
    assert(Submit(cleanup)==R::VerifiedCommit);
    assert(SubmitSettlement(*cp,false,true)==R::Uncertain && Predicate(cl->committedProof));
    auto outcome=SubmitSettlement(*cp);
    if (outcome!=R::VerifiedCommit)
    {
        std::fprintf(stderr,"Commission synthetic outcome=%d pre=%d post=%d oldClosure=%d\\n",
            static_cast<int>(outcome),Predicate(cp->precondition),Predicate(cp->committedProof),Predicate(cl->committedProof));
    }
    assert(outcome==R::VerifiedCommit && SubmitSettlement(*cp)==R::PreconditionRejected);
    assert(Predicate(cp->committedProof));
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trust_generation WHERE character_guid=72001 AND state=1 AND baseline_version=1)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_generation WHERE generation=101 AND state=2)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72001 AND state=0 AND revision=7 AND natural_revision=3)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72001)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_legacy_authorization WHERE character_guid=72002 AND revision=9 AND revoked=0)=1"));
    auto fresh=read();
    assert(fresh && fresh->evidence.characters[0].generations.size()==2 &&
        fresh->evidence.characters[0].scope.state==0 && fresh->evidence.characters[0].heads.empty());
    assert(fresh->evidence.characters[0].generations.back().baseline==*C::Encode(baseline));
    namespace B=IndividualProgressionForwardBaseline;
    static_assert(C::TrackedRewards==B::TrackedRewards);
    auto const& stored=fresh->evidence.characters[0].generations.back().baseline;
    auto decoded=B::Decode(stored,1,72001,42);
    assert(decoded && decoded->guid==baseline.guid && decoded->account==baseline.account &&
        decoded->money==baseline.money && decoded->race==baseline.race &&
        decoded->playerClass==baseline.playerClass && decoded->level==baseline.level &&
        decoded->rewards==baseline.rewards && decoded->receipt==baseline.receipt);
    assert(B::NoPriorTrackedReward(*decoded,108744) && !B::Decode(stored,1,72002,42));
    auto historical=baseline;
    historical.money=0xFFFFFFFFu; historical.level=59;
    historical.rewards[18]=1; historical.rewards[20]=2;
    historical.receipt="1 0 1 1 12345 123 0 0 ";
    auto encoded=C::Encode(historical);
    assert(encoded);
    auto parsed=B::Decode(*encoded,1,historical.guid,historical.account);
    assert(parsed && parsed->money==historical.money && parsed->level==historical.level &&
        parsed->rewards==historical.rewards && parsed->receipt==historical.receipt &&
        !B::NoPriorTrackedReward(*parsed,8743) && !B::NoPriorTrackedReward(*parsed,108744));
    std::puts("PASS actual IPB1 writer and reader byte compatibility, historical preimage and prior reward refusal; no authority grant");
    auto exactFresh=A::Build(72001,42,1,1,*fresh);
    assert(exactFresh && Predicate(*exactFresh) && !Predicate(*exactAfter));
    std::puts("PASS exact clean-start commissioning, stale/active objective refusal, rollback and replay refusal, scope remains suspended; synthetic only");
}

static void TestForwardPayment()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace E=IndividualProgressionEarnedAuthority::EvidencePredicate;
    namespace S=IndividualProgressionEarnedAuthority::Forward::Sql;
    namespace Protected=IndividualProgressionProtectedPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    using PR=decltype(CharacterDatabase)::PurchaseStepResult;
    auto plan=[](uint32 g)
    {
        uint32 account=g;
        P::Quote q{uint64(g)+100000,g,account,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
        P::Snapshot before{g,account,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
        auto after=P::ExpectedAfter(q,before,1800000010);
        assert(after);
        return X::Plan{q,before,*after,1800000010};
    };
    auto bind=[](X::Plan const& p)
    {
        auto const& q=p.quote;
        auto snap=S::Read([](std::string const& sql){return CharacterDatabase.Query(sql);},
            q.buyerGuid,q.account,1,1);
        return snap?E::BindForward(q.operationId,q.buyerGuid,q.account,1,1,*snap,true):
            std::optional<E::BoundAssertion>{};
    };
    auto changeScope=[](uint32 guid)
    {
        // Synthetic change of a captured gate only; independent legacy
        // eligibility remains exactly the same. No authority is granted.
        auto id=std::to_string(guid);
        T::Step change{
            "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id="+id+" AND revision=1)",
            "UPDATE ip_alt_trust_scope SET revision=2 WHERE scope_kind=2 AND scope_id="+id+" AND revision=1",
            "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id="+id+" AND revision=2)"};
        assert(Submit(change)==R::VerifiedCommit);
    };

    auto staleHold=plan(72101);
    auto evidence1=bind(staleHold);
    assert(evidence1 && Predicate(X::BuildOfflineHold(staleHold,nullptr,&*evidence1).precondition));
    changeScope(72101);
    auto hold=X::BuildOfflineHold(staleHold,nullptr,&*evidence1);
    assert(X::SubmitExclusiveOfflineStep(hold)==R::PreconditionRejected);
    // Deliberately bypass only the outer guard in this disposable test.
    assert(CharacterDatabase.TryExclusiveIdleTransactionOnce("1",hold.transaction,hold.proof)==R::Uncertain);
    assert(Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_operation WHERE operation_id=172101)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_managed_assertion WHERE operation_id=172101)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=72101)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=72101 AND money=40000000)"));

    auto staleDebit=plan(72102);
    auto evidence2=bind(staleDebit);
    assert(evidence2 && X::ExactEarnedEvidence(staleDebit,&*evidence1)==" AND 0");
    assert(X::SubmitExclusiveOfflineStep(X::BuildOfflineHold(staleDebit,nullptr,&*evidence2))==R::VerifiedCommit);
    changeScope(72102);
    auto debit=X::BuildOfflineDebit(staleDebit,nullptr,X::TerminalSlot::Released,&*evidence2);
    assert(X::SubmitExclusiveOfflineStep(debit)==R::PreconditionRejected);
    assert(CharacterDatabase.TryExclusiveIdleTransactionOnce("1",debit.transaction,debit.proof)==R::Uncertain);
    assert(Predicate(X::ReservedBefore(staleDebit)) &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=72102 AND money=40000000)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id=172102)"));
    assert(X::SubmitExclusiveOfflineStep(X::BuildOfflineCancel(staleDebit))==R::VerifiedCommit &&
        Predicate(X::CancelledBeforeDebit(staleDebit)));

    auto current=plan(72103);
    auto evidence3=bind(current);
    assert(evidence3);
    auto owner=CharacterDatabase.AdmitCharacterLoad(72103);
    assert(owner.Allowed() && CharacterDatabase.ReleaseCharacterLoad(owner.token)==F::ReleaseResult::Released);
    auto delivered=Protected::Deliver(current,nullptr,&*evidence3);
    if (delivered!=X::OfflineDelivery::Settled)
        std::fprintf(stderr,"Forward payment delivery=%d fresh=%d retained=%d\n",
            static_cast<int>(delivered),Predicate(X::Fresh(current)),Predicate(X::ReservedTerminalProof(current,X::TerminalSlot::Retained)));
    assert(delivered==X::OfflineDelivery::Settled &&
        Predicate(X::ReservedTerminalProof(current,X::TerminalSlot::Retained)));
    F::Admission successor{F::AdmitResult::Invalid,{}};
    assert(Protected::AdmitRetainedSuccessor(72103,72103,successor)==PR::VerifiedCommit && successor.Allowed());
    assert(Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=72103 AND money=15000000)"
        " AND EXISTS (SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid=72103 AND revision=1 AND revoked=0)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=72103)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid IN (72101,72102,72103))"));
    assert(CharacterDatabase.ReleaseCharacterLoad(successor.token)==F::ReleaseResult::Released);
    std::puts("PASS forward evidence real phase59/60 stale rollback, unpaid cancellation, protected legacy TBC debit once and successor release; synthetic only");
}

// Same approved legacy-only eligibility and tariffs as the previously
// verified combined protected runtime suite; forward evidence is an
// additional exact preimage, not a grant. Each confirmation captures
// a new snapshot only after the previous operation has settled.
static void TestForwardAllServices()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace E=IndividualProgressionEarnedAuthority::EvidencePredicate;
    namespace S=IndividualProgressionEarnedAuthority::Forward::Sql;
    namespace Protected=IndividualProgressionProtectedPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    using PR=decltype(CharacterDatabase)::PurchaseStepResult;
    auto deliver=[](P::Quote const& quote,P::Snapshot& before)
    {
        auto after=P::ExpectedAfter(quote,before,1800000010);
        assert(after);
        X::Plan plan{quote,before,*after,1800000010};
        assert(X::Valid(plan));
        bool const single=quote.service==P::Service::Tbc || quote.service==P::Service::Wrath;
        auto snap=S::Read([](std::string const& sql){return CharacterDatabase.Query(sql);},
            quote.buyerGuid,quote.account,1,1);
        assert(snap && snap->evidence.characters.size()==3);
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        auto evidence=IndividualProgressionForwardOffer::CaptureBound(query,
            quote.operationId,quote.buyerGuid,quote.account,1,1,single);
        assert(evidence && IndividualProgressionForwardOffer::Matches(query,*evidence,
            quote.operationId,quote.buyerGuid,quote.account,single));
        std::optional<X::ReferenceSelectionGuard> guard;
        if (!single)
        {
            guard=X::CaptureReferenceSelection(plan,1,0);
            assert(guard);
            if (quote.service==P::Service::Travel)
            {
                auto overstated=plan; overstated.quote.ceiling=13;
                assert(!X::CaptureReferenceSelection(overstated,1,0));
            }
        }
        auto const* selection=guard?&*guard:nullptr;
        assert(Predicate(X::BuildOfflineHold(plan,selection,&*evidence).precondition));
        auto owner=CharacterDatabase.AdmitCharacterLoad(quote.buyerGuid);
        assert(owner.Allowed());
        assert(Protected::Deliver(plan,selection,&*evidence)==X::OfflineDelivery::Retained);
        assert(CharacterDatabase.ReleaseCharacterLoad(owner.token)==F::ReleaseResult::Released);
        auto outcome=Protected::Deliver(plan,selection,&*evidence);
        if (outcome!=X::OfflineDelivery::Settled)
            std::fprintf(stderr,"Forward service=%u outcome=%d fresh=%d retained=%d\n",
                static_cast<unsigned>(quote.service),static_cast<int>(outcome),
                Predicate(X::Fresh(plan)),Predicate(X::ReservedTerminalProof(plan,X::TerminalSlot::Retained)));
        assert(outcome==X::OfflineDelivery::Settled &&
            Predicate(X::ReservedTerminalProof(plan,X::TerminalSlot::Retained)));
        assert(Protected::Deliver(plan,selection,&*evidence)==X::OfflineDelivery::Retained);
        F::Admission successor{F::AdmitResult::Invalid,{}};
        assert(Protected::AdmitRetainedSuccessor(quote.buyerGuid,quote.account+1,successor)!=PR::VerifiedCommit &&
            !successor.Allowed());
        assert(Protected::AdmitRetainedSuccessor(quote.buyerGuid,quote.account,successor)==PR::VerifiedCommit &&
            successor.Allowed() && Predicate(X::BuildRetainedRelease(plan,X::RetainedOutcome::Paid).proof));
        assert(CharacterDatabase.ReleaseCharacterLoad(successor.token)==F::ReleaseResult::Released);
        before=*after;
        std::printf("PASS forward protected service %u debit and successor once\n",static_cast<unsigned>(quote.service));
    };
    P::Snapshot alt{72104,72104,70000000,0,0,0,true,"0 0 0 1 0 0 0 0 "};
    deliver({173001,72104,72104,9999,P::Service::NextTier,0,1,7,72106,1,1,1,1500000},alt);
    deliver({173002,72104,72104,9999,P::Service::Travel,1,1,12,72106,1,2,1,500000},alt);
    deliver({173003,72104,72104,9999,P::Service::Complete,1,7,7,72106,1,3,1,34500000},alt);
    assert(X::HasSettledPurchasedVanillaFinal(72104,72104));
    deliver({173004,72104,72104,9999,P::Service::Tbc,7,7,0,0,0,4,1,25000000},alt);
    P::Snapshot wrath{72105,72104,100000000,P::StageBit(13),0,0,true,
        "1 0 0 1 25000000 1799999999 0 0 "};
    deliver({173005,72105,72104,9999,P::Service::Wrath,13,13,0,0,0,1,1,75000000},wrath);
    assert(alt.money==8500000 && alt.rewardedMarkers==127 && alt.purchasedMarkers==127 &&
        X::ReadSettledTravelOperation(72104,72104)==173002 && wrath.money==25000000);
    assert(Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=72104 AND money=8500000)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=72105 AND money=25000000)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=72106 AND money=100000000)"
        " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72104 AND quest IN (66008,10259))"
        " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72105 AND quest=66014)"
        " AND (SELECT COUNT(*) FROM ip_alt_purchased_milestone WHERE buyer_guid=72104)=7"
        " AND (SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id BETWEEN 173001 AND 173005 AND outcome=1)=5"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid IN (72104,72105))"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid IN (72104,72105,72106))"));
    std::puts("PASS all five forward-bound paid services and exact sequential entitlements; synthetic only");
}

// Run after all-service settlement: no new purchase or authority is created.
// Each mutation affects only disposable rows and must invalidate the prior
// captured supplementary predicate. Restore the exact old value between cases.
static void TestSupplementalOfferInputs()
{
    namespace O=IndividualProgressionForwardOffer;
    namespace E=IndividualProgressionEarnedAuthority::EvidencePredicate;
    namespace S=IndividualProgressionEarnedAuthority::Forward::Sql;
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    auto inputs=O::Inputs::Capture(query,72104,72104);
    assert(inputs && !O::Inputs::Capture(query,72104,72105));
    auto exact=inputs->Exact(72104,72104);
    assert(exact && Predicate(*exact) && !inputs->Exact(72105,72104));
    auto snapshot=S::Read(query,72104,72104,1,1);
    assert(snapshot);
    // Capture through the actual candidate helper; inject a change between
    // the two SELECTs. It must refuse rather than replace either snapshot.
    auto displayed=O::Display::Capture(query,72104,72104,1,1,false);
    assert(displayed && displayed->Current(query,72104,72104,false));
    assert(!displayed->Bind(query,0,72104,72104,false) &&
        !displayed->Bind(query,174005,72105,72104,false) &&
        !displayed->Bind(query,174005,72104,72104,true));
    auto displayBound=displayed->Bind(query,174005,72104,72104,false);
    assert(displayBound && O::Matches(query,*displayBound,174005,72104,72104,false));
    auto original=O::CaptureBound(query,174002,72104,72104,1,1,false);
    assert(original && O::Matches(query,*original,174002,72104,72104,false));
    assert(!O::Matches(query,*original,174003,72104,72104,false));
    unsigned reads=0;
    auto raceQuery=[&](std::string const& sql)
    {
        if (++reads==2)
        {
            T::Step drift{
                "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72106 AND revision=1)",
                "UPDATE ip_alt_trust_scope SET revision=2 WHERE scope_kind=2 AND scope_id=72106 AND revision=1",
                "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72106 AND revision=2)"};
            assert(Submit(drift)==R::VerifiedCommit);
        }
        return query(sql);
    };
    assert(!O::CaptureBound(raceQuery,174004,72104,72104,1,1,false) && reads==3);
    assert(!O::Matches(query,*original,174002,72104,72104,false));
    assert(!displayed->Current(query,72104,72104,false) &&
        !displayed->Bind(query,174006,72104,72104,false));
    assert(!O::Matches(query,*displayBound,174005,72104,72104,false));
    T::Step restore{
        "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72106 AND revision=2)",
        "UPDATE ip_alt_trust_scope SET revision=1 WHERE scope_kind=2 AND scope_id=72106 AND revision=2",
        "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72106 AND revision=1)"};
    assert(Submit(restore)==R::VerifiedCommit && O::Matches(query,*original,174002,72104,72104,false));
    std::puts("PASS combined confirmation capture refuses inter-read drift, no replacement snapshot; synthetic only");
    assert(displayed->Current(query,72104,72104,false));
    std::puts("PASS immutable displayed evidence binds only matching confirmation and refuses stale display; synthetic only");
    auto bound=E::BindForwardOffer(174001,72104,72104,1,1,*snapshot,*inputs,false);
    assert(bound && Predicate("1"+bound->For(174001,72104,72104,false)) &&
        !E::BindForwardOffer(174001,72105,72104,1,1,*snapshot,*inputs,false));
    auto check=[&](T::Step const& mutate,T::Step const& restore)
    {
        assert(Submit(mutate)==R::VerifiedCommit && !Predicate(*exact) &&
            !Predicate("1"+bound->For(174001,72104,72104,false)));
        assert(!displayed->Bind(query,174006,72104,72104,false));
        assert(Submit(restore)==R::VerifiedCommit && Predicate(*exact));
    };
    auto oldPreference="EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid=72104 AND revision=1)";
    auto newPreference="EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid=72104 AND revision=2)";
    check({oldPreference,"UPDATE ip_alt_reference SET revision=2 WHERE buyer_guid=72104 AND revision=1",newPreference},
        {newPreference,"UPDATE ip_alt_reference SET revision=1 WHERE buyer_guid=72104 AND revision=2",oldPreference});
    auto oldReceipt="EXISTS (SELECT 1 FROM character_settings WHERE guid=72106 AND BINARY data=BINARY '1 0 0 1 25000000 1799999999 0 0 ')";
    auto newReceipt="EXISTS (SELECT 1 FROM character_settings WHERE guid=72106 AND BINARY data=BINARY '1 0 0 1 25000000 1799999998 0 0 ')";
    check({oldReceipt,"UPDATE character_settings SET data='1 0 0 1 25000000 1799999998 0 0 ' WHERE guid=72106 AND source='ip_paid_expansion'",newReceipt},
        {newReceipt,"UPDATE character_settings SET data='1 0 0 1 25000000 1799999999 0 0 ' WHERE guid=72106 AND source='ip_paid_expansion'",oldReceipt});
    auto oldLevel="EXISTS (SELECT 1 FROM characters WHERE guid=72106 AND level=70)";
    auto newLevel="EXISTS (SELECT 1 FROM characters WHERE guid=72106 AND level=69)";
    check({oldLevel,"UPDATE characters SET level=69 WHERE guid=72106 AND level=70",newLevel},
        {newLevel,"UPDATE characters SET level=70 WHERE guid=72106 AND level=69",oldLevel});
    auto noObjective="NOT EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72104 AND quest=108744)";
    auto objective="EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72104 AND quest=108744 AND mobcount1=1)";
    check({noObjective,"INSERT INTO character_queststatus(guid,quest,status,mobcount1) VALUES (72104,108744,3,1)",objective},
        {objective,"DELETE FROM character_queststatus WHERE guid=72104 AND quest=108744 AND mobcount1=1",noObjective});
    // Inactive reward history is absent from the active-only forward reader.
    // Prove it independently invalidates the original supplemental input set.
    T::Step inactive{
        "NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72106 AND quest=108744)",
        "INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (72106,108744,0)",
        "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72106 AND quest=108744 AND active=0)"};
    assert(Submit(inactive)==R::VerifiedCommit && !Predicate(*exact));
    auto forwardOnly=IndividualProgressionForwardAssertion::Build(72104,72104,1,1,*snapshot);
    assert(forwardOnly && Predicate(*forwardOnly) && !Predicate("1"+bound->For(174001,72104,72104,false)));
    std::puts("PASS supplemental offer receipt/preference/level/objective/inactive reward drift refusal; synthetic only");
}

// Synthetic stopped-realm recovery after all payment tests. The existing
// completed shared occurrence and revoked natural history must survive.
static void TestNormalOccurrenceAbort()
{
    T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
    T::ScopeSnapshot character{2,1,72002,42,7,4,89,std::nullopt,"fixture-b","synthetic"};
    T::OccurrenceStart start{91,4,190,1,15727,78,6,0,"fixture-normal-abort","fixture-normal-start"};
    auto allocation=T::BuildOccurrenceAllocation(start);
    assert(allocation && Submit(*allocation)==R::VerifiedCommit);
    auto id=Lookup(start); assert(id);
    T::RecipientStart recipient{start,id,102,1,90,190,5,7,190,72002,42,1,
        std::string("\0base\xFF",6),"fixture-b","fixture-normal-recipient"};
    namespace F=Acore::CharacterWriteOrdering::Fence;
    auto retired=CharacterDatabase.AdmitCharacterLoad(recipient.guid);
    assert(retired.Allowed());
    assert(CharacterDatabase.ReleaseCharacterLoad(retired.token)==F::ReleaseResult::Released);
    auto owner=CharacterDatabase.AdmitCharacterLoad(recipient.guid);
    assert(owner.Allowed() && owner.token.epoch!=retired.token.epoch);
    recipient.epoch=owner.token.epoch;
    using I=T::RegistrationInspection;
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    auto inspect=[&](T::RecipientStart const& request){return T::InspectRecipientRegistration(query,request);};
    assert(inspect(recipient).state==I::Missing);
    auto absentQuery=[](std::string const& sql)->decltype(CharacterDatabase.Query(sql)){return {};};
    assert(T::InspectRecipientRegistration(absentQuery,recipient).state==I::Unavailable);
    auto staleRecipient=recipient; staleRecipient.epoch=retired.token.epoch;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(retired.token,staleRecipient)==R::Unavailable);
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(retired.token,recipient)==R::Unavailable);
    auto foreign=recipient; foreign.guid=72001;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,foreign)==R::Unavailable);
    assert(!RecipientId(recipient));
    // Existing purchase guard also protects against unrelated raw DML;
    // this candidate must not bypass that exclusion.
    auto unrelated=CharacterDatabase.AdmitCharacterLoad(72999);
    assert(unrelated.Allowed() && CharacterDatabase.ReleaseCharacterLoad(unrelated.token)==F::ReleaseResult::Released);
    assert(CharacterDatabase.BeginCharacterPurchaseProtection(72999,176001)==F::BeginResult::Protected);
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::Unavailable);
    assert(!RecipientId(recipient));
    assert(CharacterDatabase.EndCharacterPurchaseProtection(72999,176001)==F::EndResult::Ended);
    auto successor=CharacterDatabase.AdmitCharacterLoad(72999);
    assert(successor.Allowed() && CharacterDatabase.ReleaseCharacterLoad(successor.token)==F::ReleaseResult::Released);
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::VerifiedCommit);
    auto attempt=RecipientId(recipient); assert(attempt);
    auto recorded=inspect(recipient);
    assert(recorded.state==I::ExactPending && recorded.attempt==attempt);
    auto inconsistent=recipient; inconsistent.freshStart+="different";
    assert(inspect(inconsistent).state==I::Conflicting);
    inconsistent=recipient; inconsistent.baseline+="different";
    assert(inspect(inconsistent).state==I::Conflicting);
    inconsistent=recipient; inconsistent.account=43;
    assert(inspect(inconsistent).state==I::Conflicting);
    inconsistent=recipient; inconsistent.epoch=0;
    assert(inspect(inconsistent).state==I::Unavailable);
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::PreconditionRejected);
    assert(RecipientId(recipient)==attempt);
    assert(CharacterDatabase.ReleaseCharacterLoad(owner.token)==F::ReleaseResult::Released);
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::Unavailable);
    std::puts("PASS attached original load epoch registration, stale and foreign token refusal, purchase exclusion and replay; synthetic only");
    // A second original recipient in another account shares the same
    // occurrence. Neither registration nor reset can grant authority.
    T::ScopeSnapshot otherAccount{1,1,43,43,5,0,89,std::nullopt,"fixture-c-account","synthetic"};
    T::ScopeSnapshot otherCharacter{2,1,72003,43,8,0,89,std::nullopt,"fixture-c","synthetic"};
    T::RecipientStart other{start,id,103,1,90,190,5,8,190,72003,43,1,
        std::string("\0base\xFF",6),"fixture-c","fixture-normal-second"};
    auto otherOwner=CharacterDatabase.AdmitCharacterLoad(other.guid);
    assert(otherOwner.Allowed());
    other.epoch=otherOwner.token.epoch;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(otherOwner.token,other)==R::VerifiedCommit);
    auto otherAttempt=RecipientId(other);
    assert(otherAttempt && otherAttempt!=attempt);
    assert(CharacterDatabase.ReleaseCharacterLoad(otherOwner.token)==F::ReleaseResult::Released);
    T::NormalOccurrenceAbort abort{start,id,191,"fixture-native-reset",{{recipient,attempt},{other,otherAttempt}}};
    auto duplicate=abort; duplicate.recipients.push_back(duplicate.recipients.front());
    assert(!T::BuildNormalOccurrenceAbort(duplicate));
    auto missing=abort; missing.recipients.pop_back();
    auto incomplete=T::BuildNormalOccurrenceAbort(missing);
    assert(incomplete && SubmitSettlement(*incomplete)==R::PreconditionRejected &&
        SubmitSettlement(*incomplete,true)==R::Uncertain);
    auto stale=abort; ++stale.recipients[1].start.epoch;
    auto wrong=T::BuildNormalOccurrenceAbort(stale);
    assert(wrong && SubmitSettlement(*wrong)==R::PreconditionRejected &&
        SubmitSettlement(*wrong,true)==R::Uncertain);
    // The forced inner failures above must roll back the FIRST
    // recipient's valid update when the SECOND is absent or stale.
    assert(inspect(recipient).state==I::ExactPending &&
        inspect(other).state==I::ExactPending);
    auto plan=T::BuildNormalOccurrenceAbort(abort);
    assert(plan && Predicate(plan->precondition));
    assert(SubmitSettlement(*plan,false,true)==R::Uncertain && Predicate(plan->precondition));
    assert(inspect(recipient).state==I::ExactPending &&
        inspect(other).state==I::ExactPending);
    {
        assert(CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(missing)==R::PreconditionRejected);
        assert(CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(stale)==R::PreconditionRejected);
        auto protectedPlan=T::BuildNormalOccurrenceAbort(abort,true);
        assert(protectedPlan && Predicate(protectedPlan->precondition));
        auto resetExcludedOwner=CharacterDatabase.AdmitCharacterLoad(72996);
        assert(resetExcludedOwner.Allowed() && CharacterDatabase.ReleaseCharacterLoad(resetExcludedOwner.token)==F::ReleaseResult::Released);
        assert(CharacterDatabase.BeginCharacterPurchaseProtection(72996,176004)==F::BeginResult::Protected);
        assert(CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(abort)==R::Unavailable &&
            Predicate(protectedPlan->precondition));
        assert(CharacterDatabase.EndCharacterPurchaseProtection(72996,176004)==F::EndResult::Ended);
        auto resetExcludedSuccessor=CharacterDatabase.AdmitCharacterLoad(72996);
        assert(resetExcludedSuccessor.Allowed() &&
            CharacterDatabase.ReleaseCharacterLoad(resetExcludedSuccessor.token)==F::ReleaseResult::Released);
        assert(CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(abort)==R::VerifiedCommit &&
            Predicate(protectedPlan->committedProof) &&
            CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(abort)==R::PreconditionRejected);
        std::puts("PASS typed shared boss abort through protected gate, purchase exclusion and replay");
    }
    auto terminal=inspect(recipient);
    assert(terminal.state==I::ExactNonCurrent && terminal.attempt==attempt);
    auto otherTerminal=inspect(other);
    assert(otherTerminal.state==I::ExactNonCurrent && otherTerminal.attempt==otherAttempt);
    assert(Predicate(T::ScopeExists(otherAccount)) && Predicate(T::ScopeExists(otherCharacter)) &&
        Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=72003)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=72003)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=72003 AND account=43 AND money=2000)"));
    std::puts("PASS multi-recipient ordinary abort exact cross-account rollback and atomic terminal disposition; no authority or scope mutation");
    assert(inspect(recipient).attempt==attempt && Predicate(plan->committedProof));
    std::puts("PASS original registration read-only inspection distinguishes missing/conflict/exact pending/noncurrent/unavailable; no retry or grant");
    auto finish=T::BuildOccurrenceCompletion({start,id,192,"must-not-complete"});
    assert(finish && Submit(*finish)==R::PreconditionRejected && Submit(*finish,true)==R::Uncertain);
    assert(Predicate(T::ScopeExists(realm)) && Predicate(T::ScopeExists(character)) &&
        Predicate("(SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72002 AND revision=4 AND revoked=1)=1"
            " AND (SELECT COUNT(*) FROM ip_alt_legacy_authorization WHERE character_guid=72002 AND revision=9 AND revoked=0)=1"));
    std::puts("PASS ordinary occurrence abort atomic exact recipient invalidation without realm suspension or authority mutation; synthetic only");
}

static void TestNokhorRouteRead(bool retainPending=false,bool effectPending=false)
{
    namespace N=IndividualProgressionNokhorRouteRead;
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    auto p=N::Capture(query,72003,43,103);
    assert(p && !N::Capture(query,72003,42,103) && !N::Capture(query,72003,43,102));
    for (auto const& q:p->quests) assert(q.reward==0 && !q.objective);
    auto original=N::Exact(*p); assert(original && Predicate(*original));
    T::Step reward{
        "NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72003 AND quest=108745)",
        "INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (72003,108745,0)",
        "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72003 AND quest=108745 AND active=0)"};
    assert(Submit(reward)==R::VerifiedCommit && !Predicate(*original));
    auto inactive=N::Capture(query,72003,43,103);
    assert(inactive && inactive->quests[3].reward==1 && !inactive->quests[3].objective);
    auto exactInactive=N::Exact(*inactive); assert(exactInactive && Predicate(*exactInactive));
    T::Step active{reward.committedProof,
        "UPDATE character_queststatus_rewarded SET active=1 WHERE guid=72003 AND quest=108745 AND active=0",
        "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72003 AND quest=108745 AND active=1)"};
    assert(Submit(active)==R::VerifiedCommit && !Predicate(*exactInactive));
    auto current=N::Capture(query,72003,43,103);
    assert(current && current->quests[3].reward==2);
    auto exactActive=N::Exact(*current); assert(exactActive && Predicate(*exactActive));
    T::Step objective{
        "NOT EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72003 AND quest=108850)",
        "INSERT INTO character_queststatus(guid,quest,status,explored,timer,mobcount1,itemcount6,playercount) VALUES (72003,108850,3,1,123,2,65535,7)",
        "EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72003 AND quest=108850 AND status=3 AND explored=1 AND timer=123 AND mobcount1=2 AND itemcount6=65535 AND playercount=7)"};
    assert(Submit(objective)==R::VerifiedCommit && !Predicate(*exactActive));
    auto present=N::Capture(query,72003,43,103);
    assert(present && present->quests[6].objective);
    auto const& counts=*present->quests[6].objective;
    assert(counts[0]==3 && counts[1]==1 && counts[2]==123 && counts[3]==2 &&
        counts[12]==65535 && counts[13]==7);
    auto exactPresent=N::Exact(*present); assert(exactPresent && Predicate(*exactPresent));
    T::Step drift{objective.committedProof,
        "UPDATE character_queststatus SET itemcount6=65534 WHERE guid=72003 AND quest=108850 AND itemcount6=65535",
        "EXISTS (SELECT 1 FROM character_queststatus WHERE guid=72003 AND quest=108850 AND itemcount6=65534)"};
    assert(Submit(drift)==R::VerifiedCommit && !Predicate(*exactPresent));
    T::Step cleanup{drift.committedProof,"DELETE FROM character_queststatus WHERE guid=72003 AND quest=108850",objective.precondition};
    assert(Submit(cleanup)==R::VerifiedCommit && Predicate(*exactActive));
    assert(Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=72003) AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=72003)"));
    std::puts("PASS exact eight-quest Nokhor prerequisite input capture and reward/objective drift refusal; no certification");

    assert(!N::ReadyForFreshAcceptance(*current) && !N::Encode(*current));
    T::Step prerequisites{
        "NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72003 AND quest IN (8743,108746,108747))",
        "INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (72003,8743,1),(72003,108746,1),(72003,108747,1)",
        "(SELECT COUNT(*) FROM character_queststatus_rewarded WHERE guid=72003 AND quest IN (8743,108746,108747) AND active=1)=3"};
    assert(Submit(prerequisites)==R::VerifiedCommit);
    auto route=N::Capture(query,72003,43,103);
    assert(route && N::ReadyForFreshAcceptance(*route));
    auto encoded=N::Encode(*route);
    assert(encoded);
    auto originalCommission=N::CapturePreAccept(query,72003,43,987);
    assert(originalCommission && originalCommission->epoch==987 &&
        originalCommission->domain==91 && originalCommission->realmRevision==4 &&
        originalCommission->accountRevision==5 && originalCommission->characterRevision==8 &&
        originalCommission->route.generation==103 && originalCommission->generationRevision==1 &&
        originalCommission->commissionedAt==90 && originalCommission->policy==1 &&
        originalCommission->baselineVersion==1 && originalCommission->commissionAudit=="fixture-c" &&
        N::Encode(originalCommission->route)==encoded);
    assert(!N::CapturePreAccept(query,72003,42,987) && !N::CapturePreAccept(query,72003,43,0));
    // This fixture intentionally has a non-IPB1 baseline. The read
    // does not certify it or manufacture eligibility from raw bytes.
    assert(!IndividualProgressionForwardBaseline::Decode(originalCommission->baseline,
        originalCommission->baselineVersion,72003,43));
    std::puts("PASS native pre-accept raw commission/route capture; wrong owner refused; malformed baseline not certified");
    T::OccurrenceStart start{91,4,195,1,108744,77,5,1,"fixture-nokhor-bound","fixture-nokhor-native-shape"};
    T::RecipientStart recipient{start,0,103,1,90,0,5,8,195,72003,43,1,
        std::string("\0base\xFF",6),"fixture-c",*encoded};
    namespace F=Acore::CharacterWriteOrdering::Fence;
    auto owner=CharacterDatabase.AdmitCharacterLoad(recipient.guid);
    assert(owner.Allowed());recipient.epoch=owner.token.epoch;
    assert(!T::BuildQuestAllocation(recipient));
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(owner.token,recipient)==R::Unavailable);
    auto altered=recipient; altered.freshStart+="x";
    assert(!T::BuildQuestAllocation(altered,&*route));
    auto cursor=T::CaptureNokhorRetryCursor(query,91,103,72003,43);
    assert(cursor && !cursor->count && !cursor->lastSequence);
    auto exactCursor=T::ExactNokhorRetryCursor(*cursor);
    assert(exactCursor && Predicate(*exactCursor));
    assert(!T::MatchesNokhorPreAcceptCursor(*originalCommission));
    originalCommission->retryCursor=cursor;
    assert(T::MatchesNokhorPreAcceptCursor(*originalCommission));
    auto wrongCommission=*originalCommission;
    ++wrongCommission.retryCursor->generation;
    assert(!T::MatchesNokhorPreAcceptCursor(wrongCommission));
    assert(T::BindNokhorRetryIdentity(recipient,*cursor));
    start=recipient.occurrence;
    auto retimed=recipient; ++retimed.epoch; ++retimed.startedAt; ++retimed.occurrence.startedAt;
    assert(T::BindNokhorRetryIdentity(retimed,*cursor) &&
        retimed.occurrence.requestKey==start.requestKey && retimed.occurrence.canonicalStart==start.canonicalStart);
    auto wrongCursor=*cursor; wrongCursor.account=42;
    assert(!T::BuildQuestAllocation(recipient,&*route,false,&wrongCursor));
    assert(!T::BuildQuestAllocation(recipient,&*route));
    auto plan=T::BuildQuestAllocation(recipient,&*route,false,&*cursor);
    assert(plan && Predicate(plan->precondition));
    assert(Submit(objective)==R::VerifiedCommit);
    T::QuestAllocationIdentity allocated{999,999};
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(owner.token,recipient,&*route,&allocated,&*cursor)==R::PreconditionRejected &&
        !allocated.sequence && !allocated.attempt && !Lookup(start));
    // Even if the outer check were bypassed by a fixture, the second
    // statement repeats the exact route and rolls the allocation back.
    assert(SubmitSettlement(*plan,true,false)==R::Uncertain && !Lookup(start));
    T::Step removeObjective{objective.committedProof,
        "DELETE FROM character_queststatus WHERE guid=72003 AND quest=108850",objective.precondition};
    assert(Submit(removeObjective)==R::VerifiedCommit);
    auto durable=T::BuildDurableNokhorAllocation(recipient,*route,&*cursor);
    assert(durable && Predicate(durable->prepare.precondition));
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(owner.token,recipient,&*route,&allocated,&*cursor)==R::VerifiedCommit);
    assert(!Predicate(*exactCursor) && !T::CaptureNokhorRetryCursor(query,91,103,72003,43));
    assert(Predicate(durable->finish.committedProof));
    assert(Predicate("EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE allocation_domain=91 AND state=1 AND BINARY request_key="+
        T::Binary(start.requestKey)+" AND occurrence_sequence="+T::Number(allocated.sequence)+" AND attempt_id="+T::Number(allocated.attempt)+")"));
    recipient.sequence=allocated.sequence;
    auto attempt=allocated.attempt;
    assert(recipient.sequence && attempt && recipient.sequence==Lookup(start) && attempt==RecipientId(recipient));
    auto replayRequest=recipient;replayRequest.sequence=0;
    T::QuestAllocationIdentity replay{999,999};
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(owner.token,replayRequest,&*route,&replay,&*cursor)==R::PreconditionRejected &&
        !replay.sequence && !replay.attempt);
    std::puts("PASS original protected allocation returns exact occurrence and attempt IDs under gate; rejected replay returns no identity");
    T::NormalOccurrenceAbort abort{start,recipient.sequence,196,"fixture-nokhor-cleanup",{{recipient,attempt}}};
    auto abandon=T::BuildNormalOccurrenceAbort(abort);
    assert(abandon && SubmitSettlement(*abandon)==R::VerifiedCommit);
    auto nextCursor=T::CaptureNokhorRetryCursor(query,91,103,72003,43);
    assert(nextCursor && nextCursor->count==1 && nextCursor->lastSequence==recipient.sequence &&
        !T::CaptureNokhorRetryCursor(query,92,103,72003,43) &&
        !T::CaptureNokhorRetryCursor(query,91,103,72003,42));
    auto nextRequest=replayRequest;
    assert(nextCursor->lastTerminal==196 && !T::BindNokhorRetryIdentity(nextRequest,*nextCursor));
    nextRequest.startedAt=nextRequest.occurrence.startedAt=197;
    assert(T::BindNokhorRetryIdentity(nextRequest,*nextCursor) &&
        nextRequest.occurrence.requestKey!=start.requestKey &&
        nextRequest.occurrence.canonicalStart!=start.canonicalStart);
    assert(!Predicate(*exactCursor) && Predicate(*T::ExactNokhorRetryCursor(*nextCursor)));
    assert(!T::BuildQuestAllocation(nextRequest,&*route,false,&*cursor));
    std::puts("PASS durable Nokhor retry identity stable within predecessor, advanced only after exact uncredited abort");
    assert(CharacterDatabase.ReleaseCharacterLoad(owner.token)==F::ReleaseResult::Released);
    assert(Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=72003) AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=72003)"));
    std::puts("PASS exact typed Nokhor route allocation rejects missing and stale prerequisite binding; verified synthetic allocation and abort; no authority");
    if (!retainPending) return;
    // A retained pending intent must refuse a replacement even after
    // detaching the owner. Synthetic fixture, no runtime recovery permission.
    auto successor=CharacterDatabase.AdmitCharacterLoad(recipient.guid);
    assert(successor.Allowed());
    nextRequest.epoch=successor.token.epoch;
    // Same new key but incorrect predecessor terminal time: the in-
    // transaction guard must rollback even when outer predicate is bypassed.
    auto staleCursor=*nextCursor;
    ++staleCursor.lastTerminal;
    auto stalePlan=T::BuildQuestAllocation(nextRequest,&*route,false,&staleCursor);
    assert(stalePlan && !Predicate(stalePlan->precondition));
    assert(SubmitSettlement(*stalePlan,true,false)==R::Uncertain && !Lookup(nextRequest.occurrence));
    T::QuestAllocationIdentity retryIds{};
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(successor.token,nextRequest,&*route,&retryIds,&*nextCursor)==R::VerifiedCommit &&
        retryIds.sequence>recipient.sequence && retryIds.attempt!=attempt);
    assert(!T::CaptureNokhorRetryCursor(query,91,103,72003,43));
    nextRequest.sequence=retryIds.sequence;
    auto retryAbort=T::BuildNormalOccurrenceAbort({nextRequest.occurrence,retryIds.sequence,198,
        "fixture-nokhor-retry-abort",{{nextRequest,retryIds.attempt}}});
    assert(retryAbort && SubmitSettlement(*retryAbort)==R::VerifiedCommit);
    auto thirdCursor=T::CaptureNokhorRetryCursor(query,91,103,72003,43);
    assert(thirdCursor && thirdCursor->count==2 && thirdCursor->lastSequence==retryIds.sequence &&
        thirdCursor->lastTerminal==198);
    std::puts("PASS verified new durable allocation after uncredited abort; stale cursor forced rollback");
    auto pendingRequest=nextRequest; pendingRequest.sequence=0;
    pendingRequest.startedAt=pendingRequest.occurrence.startedAt=199;
    assert(T::BindNokhorRetryIdentity(pendingRequest,*thirdCursor));
    auto pending=T::BuildDurableNokhorAllocation(pendingRequest,*route,&*thirdCursor);
    auto guarded=T::BuildQuestAllocation(pendingRequest,&*route,true,&*thirdCursor);
    auto payload=T::NokhorIntentPayload(pendingRequest);
    assert(payload);
    auto decoded=T::DecodeAllocationIntent(*payload);
    assert(decoded && T::NokhorIntentPayload(*decoded)==payload && !decoded->sequence);
    for (std::size_t n=0;n<payload->size();++n)
        assert(!T::DecodeAllocationIntent(std::string_view(*payload).substr(0,n)));
    assert(!T::DecodeAllocationIntent(*payload+"x"));
    auto noncanonical=*payload; noncanonical.insert(5,"0");
    assert(!T::DecodeAllocationIntent(noncanonical));
    auto empty=T::InspectPendingAllocations(query);
    assert(empty.available && empty.rows.empty() && !empty.exceedsLimit);
    assert(pending && guarded && !Predicate(guarded->precondition));
    assert(SubmitSettlement(*guarded,true,false)==R::Uncertain && !Lookup(pendingRequest.occurrence));
    // The raw allocation fixture deliberately started with natural_revision=0.
    // The forward read contract requires a positive revision for any
    // commissioned generation. Correct only this disposable consumer fixture.
    T::Step commissionRevision{
        "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72003 AND natural_revision=0)",
        "UPDATE ip_alt_trust_scope SET natural_revision=1 WHERE scope_kind=2 AND scope_id=72003 AND natural_revision=0",
        "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72003 AND natural_revision=1)"};
    assert(Submit(commissionRevision)==R::VerifiedCommit);
    namespace S=IndividualProgressionEarnedAuthority::Forward::Sql;
    auto originalSnapshot=S::Read(query,72003,43,1,1);
    assert(originalSnapshot);
    auto originalAssertion=IndividualProgressionForwardAssertion::Build(72003,43,1,1,*originalSnapshot);
    assert(originalAssertion && Predicate(*originalAssertion));
    assert(Submit(pending->prepare)==R::VerifiedCommit && Predicate(pending->prepare.committedProof));
    auto retained=T::InspectPendingAllocations(query);
    assert(retained.available && retained.rows.size()==1 &&
        retained.rows.front().guid==72003 && retained.rows.front().account==43 &&
        retained.rows.front().observation==T::PendingAllocationObservation::NoMatchingOccurrence);
    assert(Predicate(guarded->precondition) && !Predicate(*originalAssertion));
    if (effectPending)
    {
        // Disposable fault scenario: prepare and commit the guarded effect
        // but do not submit finalization. Not an actual lost acknowledgement.
        assert(SubmitSettlement(*guarded)==R::VerifiedCommit);
        auto found=T::InspectPendingAllocations(query);
        assert(found.available && found.rows.size()==1);
        auto const& row=found.rows.front();
        assert(row.observation==T::PendingAllocationObservation::ExactStartedPair &&
            row.sequence==Lookup(pendingRequest.occurrence) && row.sequence && row.attempt);
        auto allocatedRequest=pendingRequest;allocatedRequest.sequence=row.sequence;
        assert(row.attempt==RecipientId(allocatedRequest));
        assert(Predicate(pending->prepare.committedProof) &&
            !Predicate(pending->finish.committedProof) && !Predicate(*originalAssertion));
        assert(CharacterDatabase.ReleaseCharacterLoad(successor.token)==F::ReleaseResult::Released);
        T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
        auto pause=T::BuildScopeSuspension({realm,201,"fixture-allocation-effect-pause","synthetic"});
        assert(pause && Submit(*pause)==R::VerifiedCommit);
        return;
    }
    assert(S::Read(query,72003,43,1,1)); // evidence not revoked
    auto replacement=pendingRequest;
    // Valid original retry cursor must still be blocked by durable pending
    // intent, even if the request itself is otherwise well-formed.
    T::QuestAllocationIdentity refused{999,999};
    assert(CharacterDatabase.TryAllocateTrustedQuestOnce(successor.token,replacement,&*route,&refused,&*thirdCursor)==R::Unavailable &&
        !refused.sequence && !refused.attempt && !Lookup(replacement.occurrence));
    assert(CharacterDatabase.ReleaseCharacterLoad(successor.token)==F::ReleaseResult::Released);
    assert(Predicate(pending->prepare.committedProof) && !Lookup(pendingRequest.occurrence));
    std::puts("PASS retained Nokhor allocation intent and exact original IDs; pending replacement refused; no authority");
    std::puts("PASS actual transaction refuses absent pending intent; pending original account blocks exact purchase assertion");
    namespace O=IndividualProgressionForwardOffer;
    auto independent=O::Display::Capture(query,72104,72104,1,1,false);
    assert(independent && independent->Bind(query,176001,72104,72104,false));
    // Simulated account transfer: a retained row names an old account,
    // while the affected character belongs to a different current account.
    T::Step transferred{
        "NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE BINARY request_key='fixture-transferred')",
        "INSERT INTO ip_alt_allocation_intent(allocation_domain,request_key,canonical_start,character_guid,account_id,preparation_epoch,intent_payload,state) VALUES (91,'fixture-transferred','fixture-transferred-start',72106,42,987,'fixture-transfer',0)",
        "EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE BINARY request_key='fixture-transferred' AND state=0)"};
    assert(Submit(transferred)==R::VerifiedCommit);
    assert(!independent->Current(query,72104,72104,false) &&
        !independent->Bind(query,176001,72104,72104,false) &&
        !O::CaptureBound(query,176002,72104,72104,1,1,false));
    assert(T::InspectStartupRecovery(query).pendingAllocationIntents==2);
    T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
    auto pause=T::BuildScopeSuspension({realm,201,"fixture-allocation-pause","synthetic"});
    assert(pause && Submit(*pause)==R::VerifiedCommit);
    std::puts("PASS pending allocation blocks original and current account evidence, no authority or auto-clear");
}

static void TestAbandonedOccurrenceRecovery()
{
    T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
    T::ScopeSnapshot character{2,1,72002,42,7,4,89,std::nullopt,"fixture-b","synthetic"};
    T::OccurrenceStart start{91,4,200,1,351019,77,7,0,"fixture-abandoned","fixture-abandoned-start"};
    auto allocation=T::BuildOccurrenceAllocation(start);
    assert(allocation && Submit(*allocation)==R::VerifiedCommit);
    auto id=Lookup(start); assert(id);
    T::RecipientStart recipient{start,id,102,1,90,201,5,7,200,72002,42,1,
        std::string("\0base\xFF",6),"fixture-b","fixture-abandoned-recipient"};
    namespace F=Acore::CharacterWriteOrdering::Fence;
    auto owner=CharacterDatabase.AdmitCharacterLoad(recipient.guid);
    assert(owner.Allowed());
    recipient.epoch=owner.token.epoch;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::VerifiedCommit);
    auto attempt=RecipientId(recipient); assert(attempt);
    // Disposable DB BEFORE INSERT trigger refuses this one exact fixture
    // recipient. The outer predicate really passes and the protected lane
    // submits once; absence after execution is NOT retry permission.
    T::RecipientStart failing{start,id,103,1,90,201,5,8,200,72003,43,1,
        std::string("\0base\xFF",6),"fixture-c","fixture-injected-registration-failure"};
    auto other=CharacterDatabase.AdmitCharacterLoad(failing.guid);
    assert(other.Allowed());
    failing.epoch=other.token.epoch;
    auto candidate=T::BuildRecipientAllocation(failing,true);
    assert(candidate && Predicate(candidate->precondition));
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(other.token,failing)==R::Uncertain);
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    assert(T::InspectRecipientRegistration(query,failing).state==T::RegistrationInspection::Missing);
    // Change the rejected payload to one the trigger would accept. The
    // entire original occurrence remains held, not merely its payload.
    auto replacement=failing; replacement.freshStart="fixture-replacement-refused";
    auto replacementPlan=T::BuildRecipientAllocation(replacement,true);
    assert(replacementPlan && Predicate(replacementPlan->precondition));
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(other.token,replacement)==R::Unavailable);
    assert(CharacterDatabase.ReleaseCharacterLoad(other.token)==F::ReleaseResult::Released);
    auto next=CharacterDatabase.AdmitCharacterLoad(failing.guid);
    assert(next.Allowed() && next.token.epoch!=other.token.epoch);
    replacement.epoch=next.token.epoch;
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(next.token,replacement)==R::Unavailable);
    assert(CharacterDatabase.ReleaseCharacterLoad(next.token)==F::ReleaseResult::Released);
    // Another already-registered recipient cannot proceed through the
    // held occurrence either. A normally rejected replay becomes held.
    assert(CharacterDatabase.TryRegisterTrustedRecipientOnce(owner.token,recipient)==R::Unavailable);
    {
        T::RecipientCredit heldCredit{recipient,{start,id,201,"fixture-held-completion"},attempt,202,"fixture-held-credit"};
        assert(T::BuildRecipientCredit(heldCredit,true));
        T::RegisteredOccurrenceCompletion heldCompletion{heldCredit.completed,{{recipient,attempt}}};
        auto heldPlan=T::BuildRegisteredOccurrenceCompletion(heldCompletion);
        assert(heldPlan && Predicate(heldPlan->precondition));
        assert(CharacterDatabase.TryCompleteTrustedOccurrenceOnce(heldCompletion)==R::Unavailable);
        T::NormalOccurrenceAbort heldAbort{start,id,202,"fixture-held-reset",{{recipient,attempt}}};
        auto heldAbortPlan=T::BuildNormalOccurrenceAbort(heldAbort,true);
        assert(heldAbortPlan && Predicate(heldAbortPlan->precondition));
        assert(CharacterDatabase.TryAbortTrustedBossOccurrenceOnce(heldAbort)==R::Unavailable);
        T::CompletedNoncreditDisposition heldNoncredit{heldCredit.completed,202,"fixture-held-noncredit",
            {{recipient,attempt,T::TerminalRecipientDisposition::NotCredited,0,0,{}}}};
        assert(T::BuildCompletedNoncreditDisposition(heldNoncredit));
        assert(CharacterDatabase.TryDisposeTrustedBossNoncreditOnce(heldNoncredit)==R::Unavailable);


        // The held occurrence is refused at authorization, before even
        // checking the not-yet-completed durable occurrence predicate.
        assert(CharacterDatabase.TryCreditTrustedRecipientOnce(owner.token,heldCredit)==R::Unavailable);
    }
    assert(RecipientId(recipient)==attempt && !RecipientId(replacement));
    assert(CharacterDatabase.ReleaseCharacterLoad(owner.token)==F::ReleaseResult::Released);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE allocation_domain=91 AND occurrence_sequence="+
        T::Number(id)+")=1"));
    std::puts("PASS actual rejected registration submission records sticky occurrence hold; replacement and new owner refused; readback does not clear");
    using Recovery=T::StartupRecoveryState;
    auto restartView=T::InspectStartupRecovery(query);
    assert(restartView.state==Recovery::ActiveRealmRequiresSuspension &&
        restartView.domain==91 && restartView.realmRevision==4 &&
        restartView.startedOccurrences==1 && restartView.startedAttempts==1 &&
        restartView.creditedAttempts==0 && restartView.activePurchases==0);
    auto missingRecoveryQuery=[](std::string const& sql)->decltype(CharacterDatabase.Query(sql)){return {};};
    assert(T::InspectStartupRecovery(missingRecoveryQuery).state==Recovery::Unavailable);
    // Existing synthetic stopped-realm administrative recovery below
    // disposes the durable start and its original registered attempt.
    // This does not clear the in-process hold or enable startup recovery.
    T::OccurrenceInvalidation abandon{realm,start,id,203,"fixture-abandon"};
    assert(!T::BuildOccurrenceInvalidation(abandon)); // active realm is never sufficient
    auto pause=T::BuildScopeSuspension({realm,201,"fixture-restore-pause","fixture-stopped-realm"});
    assert(pause && Submit(*pause)==R::VerifiedCommit);
    realm.state=0; ++realm.revision; realm.changedAt=201;
    realm.audit="fixture-restore-pause"; realm.reason="fixture-stopped-realm";
    abandon.realm=realm;
    restartView=T::InspectStartupRecovery(query);
    assert(restartView.state==Recovery::SuspendedUnresolved && restartView.realmRevision==5 &&
        restartView.startedOccurrences==1 && restartView.startedAttempts==1);
    auto stale=abandon; ++stale.realm.revision;
    auto invalid=T::BuildOccurrenceInvalidation(stale);
    assert(invalid && Submit(*invalid)==R::PreconditionRejected && Submit(*invalid,true)==R::Uncertain);
    auto plan=T::BuildOccurrenceInvalidation(abandon);
    assert(plan && Submit(*plan)==R::PreconditionRejected && Submit(*plan,true)==R::Uncertain);
    auto pending="EXISTS (SELECT 1 FROM ip_alt_trusted_attempt WHERE attempt_id="+T::Number(attempt)+" AND state=0)";
    assert(Predicate(pending) && !Predicate(plan->committedProof));
    auto pauseCharacter=T::BuildScopeSuspension({character,202,"fixture-restore-char","fixture-stopped-realm"});
    assert(pauseCharacter && Submit(*pauseCharacter)==R::VerifiedCommit);
    character.state=0; ++character.revision; character.changedAt=202;
    character.audit="fixture-restore-char"; character.reason="fixture-stopped-realm";
    T::GenerationSnapshot gen{102,1,90,72002,42,1,1,1,recipient.baseline,recipient.commissionAudit,
        std::nullopt,std::nullopt};
    auto cancel=T::BuildAttemptInvalidation({character,gen,recipient,attempt,203,std::nullopt,"fixture-abandon-recipient"});
    assert(cancel && Submit(*cancel)==R::VerifiedCommit && Predicate(cancel->committedProof));
    assert(Submit(*plan)==R::VerifiedCommit && Predicate(plan->committedProof) &&
        Submit(*plan)==R::PreconditionRejected);
    auto finish=T::BuildOccurrenceCompletion({start,id,204,"must-not-complete"});
    assert(finish && Submit(*finish)==R::PreconditionRejected && Submit(*finish,true)==R::Uncertain);
    assert(Predicate(plan->committedProof) && Predicate(T::ScopeExists(realm)) &&
        Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence WHERE state=1 AND revision=2)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72002 AND revision=4 AND revoked=1)=1"
            " AND (SELECT COUNT(*) FROM ip_alt_legacy_authorization WHERE character_guid=72002 AND revision=9 AND revoked=0)=1"));
    std::puts("PASS stopped-realm abandoned occurrence invalidation after exact recipient disposition; no resume or authority grant");
    restartView=T::InspectStartupRecovery(query);
    assert(restartView.state==Recovery::SuspendedDrained && restartView.domain==91 &&
        restartView.realmRevision==5 && !restartView.startedOccurrences && !restartView.startedAttempts &&
        !restartView.creditedAttempts && !restartView.activePurchases && !restartView.onlineCharacters);
    std::puts("PASS read-only durable startup inventory distinguishes active, unresolved, drained and unavailable; no resume");

}

static void TestRestoreDomainRotation()
{
    // The external fixture has retained domain92 even though the restored
    // DB has domain91. The independently fsynced new reservation is 93.
    assert(Env("COSMIC_TEST_RESTORE_DOMAIN","93"));
    assert(Env("COSMIC_TEST_RESTORE_AUDIT","fixture-domain-93"));
    T::ScopeSnapshot realm{0,0,1,0,5,0,201,91,"fixture-restore-pause","fixture-stopped-realm"};
    T::RestoreDomainRotation rotate{realm,93,205,"fixture-domain-93","fixture-restore-domain"};
    auto old=rotate; old.reservedDomain=91;
    assert(!T::BuildRestoreDomainRotation(old));
    old=rotate; old.realm.state=1;
    assert(!T::BuildRestoreDomainRotation(old));
    old=rotate; old.realm.revision=std::numeric_limits<uint64>::max();
    assert(!T::BuildRestoreDomainRotation(old));
    namespace O=IndividualProgressionForwardOffer;
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    auto display=O::Display::Capture(query,72104,72104,1,1,false);
    assert(display && display->Current(query,72104,72104,false));
    auto stale=rotate; --stale.realm.revision;
    auto bad=T::BuildRestoreDomainRotation(stale);
    assert(bad && Submit(*bad)==R::PreconditionRejected && Submit(*bad,true)==R::Uncertain);
    auto plan=T::BuildRestoreDomainRotation(rotate);
    assert(plan && Predicate(plan->precondition));
    T::Step online{"EXISTS (SELECT 1 FROM characters WHERE guid=72104 AND online=0)",
        "UPDATE characters SET online=1 WHERE guid=72104 AND online=0",
        "EXISTS (SELECT 1 FROM characters WHERE guid=72104 AND online=1)"};
    assert(Submit(online)==R::VerifiedCommit && Submit(*plan)==R::PreconditionRejected &&
        Submit(*plan,true)==R::Uncertain);
    T::Step offline{online.committedProof,"UPDATE characters SET online=0 WHERE guid=72104 AND online=1",online.precondition};
    assert(Submit(offline)==R::VerifiedCommit);
    // Force rollback of the exact candidate, then one verified transition.
    T::SettlementPlan failure{plan->precondition,plan->committedProof,{plan->statement}};
    assert(SubmitSettlement(failure,false,true)==R::Uncertain && Predicate(T::ScopeExists(realm)));
    assert(Submit(*plan)==R::VerifiedCommit && Predicate(plan->committedProof) &&
        Submit(*plan)==R::PreconditionRejected);
    assert(!display->Current(query,72104,72104,false) &&
        !display->Bind(query,175001,72104,72104,false));
    T::OccurrenceStart oldStart{91,4,206,1,351019,77,7,0,"old-domain","old-domain-start"};
    auto oldAllocation=T::BuildOccurrenceAllocation(oldStart);
    assert(oldAllocation && Submit(*oldAllocation)==R::PreconditionRejected);
    oldStart.domain=93; oldStart.realmRevision=6;
    auto newAllocation=T::BuildOccurrenceAllocation(oldStart);
    assert(newAllocation && Submit(*newAllocation)==R::PreconditionRejected); // still suspended
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence WHERE allocation_domain=91)=5"
        " AND (SELECT COUNT(*) FROM ip_alt_trusted_occurrence WHERE allocation_domain=93)=0"
        " AND (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
        " AND (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72002 AND revision=4 AND revoked=1)=1"));
    std::puts("PASS audited restore domain rotation, stale quote rejection, rollback and no automatic resume; synthetic only");
}

// Dedicated disposable scenario. Keep every injected uncertain intent
// intact; the CI owner discards the whole fresh database between cases.
// No DELETE grant, fabricated finalization, or recovery clearance path.
static void TestLifecyclePending(bool settlement)
{
    namespace C=IndividualProgressionForwardCommission;
    namespace W=Acore::CharacterWriteOrdering;
    // Test the actual read-only transfer guard on fresh GUIDs, not existing
    // characters already denied by unrelated legacy or generation history.
    auto fixtureWrite=[](std::string const& sql,std::string const& proof)
    {
        assert(Submit(T::Step{"1",sql,proof})==R::VerifiedCommit);
    };
    fixtureWrite("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online) VALUES"
        " (72201,72201,'TransferA',1,1,0,60,1000,'',0,0),"
        " (72202,72202,'TransferB',1,1,0,60,1000,'',0,0),"
        " (72203,72203,'TransferC',1,1,0,60,1000,'',0,0),"
        " (72204,72204,'TransferD',1,1,0,60,1000,'',0,0)",
        "(SELECT COUNT(*) FROM characters WHERE guid BETWEEN 72201 AND 72204)=4");
    for (uint32 guid=72201;guid<=72204;++guid)
        assert(W::MayTransferWithoutProtectedHistory(guid,guid));
    assert(!W::MayTransferWithoutProtectedHistory(72201,72202));
    fixtureWrite("INSERT INTO character_settings(guid,source,data) VALUES (72201,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),(72202,'ip_paid_expansion',NULL)",
        "(SELECT COUNT(*) FROM character_settings WHERE guid IN (72201,72202))=2");
    assert(W::MayTransferWithoutProtectedHistory(72201,72201) && !W::MayTransferWithoutProtectedHistory(72202,72202));
    fixtureWrite("INSERT INTO ip_alt_trust_scope(scope_kind,scope_id,account_id,state,revision,natural_revision,allocation_domain,audit_id,reason,changed_at)"
        " VALUES (2,72203,72203,0,1,0,NULL,'transfer-scope','synthetic',89)",
        "EXISTS(SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id=72203)");
    assert(!W::MayTransferWithoutProtectedHistory(72203,72203));
    // Exact affected character, deliberately different historical account
    // and no matching attempt. Neither pending nor audited terminal history
    // may be interpreted as a clean character merely because no head exists.
    T::Step transferIntent=settlement?T::Step{"1",
        "INSERT INTO ip_alt_settlement_intent(allocation_domain,attempt_id,occurrence_sequence,character_guid,account_id,preparation_epoch,request_key,canonical_start,intent_payload,state)"
        " VALUES (91,999992,999992,72204,72203,987,'fixture-transfer-settlement','fixture-transfer-start','fixture-only',0)",
        "EXISTS(SELECT 1 FROM ip_alt_settlement_intent WHERE character_guid=72204 AND state=0)"
    }:T::Step{"1",
        "INSERT INTO ip_alt_allocation_intent(allocation_domain,request_key,canonical_start,character_guid,account_id,preparation_epoch,intent_payload,state)"
        " VALUES (91,'fixture-transfer-allocation','fixture-transfer-start',72204,72203,987,'fixture-only',0)",
        "EXISTS(SELECT 1 FROM ip_alt_allocation_intent WHERE character_guid=72204 AND state=0)"};
    assert(Submit(transferIntent)==R::VerifiedCommit);
    assert(!W::MayTransferWithoutProtectedHistory(72204,72204) &&
        W::MayTransferWithoutProtectedHistory(72201,72201));
    auto transferTable=settlement?"ip_alt_settlement_intent":"ip_alt_allocation_intent";
    fixtureWrite(std::string("UPDATE ")+transferTable+
        " SET state=2,recovery_at=109,recovery_audit='fixture-transfer-terminal'"+
        (settlement?"":",occurrence_sequence=999992,attempt_id=999992")+" WHERE character_guid=72204 AND state=0",
        std::string("EXISTS(SELECT 1 FROM ")+transferTable+" WHERE character_guid=72204 AND state=2)");
    assert(!W::MayTransferWithoutProtectedHistory(72204,72204) &&
        W::MayTransferWithoutProtectedHistory(72201,72201) &&
        Predicate("(SELECT COUNT(*) FROM characters WHERE guid BETWEEN 72201 AND 72204 AND account=guid AND money=1000 AND online=0)=4"));
    std::puts(settlement?"PASS transfer guard retains settlement history, null receipt and commissioned scope refusal":
        "PASS transfer guard retains allocation history, null receipt and commissioned scope refusal");
    T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
    T::ScopeSnapshot acct{1,1,42,42,5,0,89,std::nullopt,"fixture-account","synthetic"};
    T::ScopeSnapshot a{2,1,72001,42,6,1,89,std::nullopt,"fixture-a","synthetic"};
    T::ScopeSnapshot b{2,1,72002,42,7,1,89,std::nullopt,"fixture-b","synthetic"};
    auto suspend=[](T::ScopeSnapshot& s,std::string const& audit)
    {
        auto p=T::BuildScopeSuspension({s,109,audit,"fixture-intervention"});
        assert(p && Submit(*p)==R::VerifiedCommit);
        s.state=0; ++s.revision; s.changedAt=109; s.audit=audit; s.reason="fixture-intervention";
    };
    suspend(a,"fixture-lifecycle-a"); suspend(b,"fixture-lifecycle-b");
    T::GenerationSnapshot ga{101,1,90,72001,42,1,1,1,std::string("\0base\xFF",6),"fixture-a",std::nullopt,std::nullopt};
    T::GenerationSnapshot gb{102,1,90,72002,42,1,1,1,std::string("\0base\xFF",6),"fixture-b",std::nullopt,std::nullopt};
    auto closeA=T::BuildGenerationClosure({a,ga,110,"fixture-lifecycle-close-a"});
    assert(closeA && SubmitSettlement(*closeA)==R::VerifiedCommit);
    ++a.naturalRevision;
    auto closeB=T::BuildGenerationClosure({b,gb,112,"fixture-lifecycle-close-b"});
    C::Baseline baseline{72001,42,1000,1,1,60,{},"0 0 0 1 0 0 0 0 "};
    auto commission=C::BuildCommission({realm,acct,a,baseline,113,"fixture-lifecycle-commission"});
    assert(closeB && commission && Predicate(closeB->precondition) && Predicate(commission->precondition));
    // Historical account 43, current account 42, affected GUID 72002.
    // An absent linked attempt is not evidence of noncommit.
    T::Step intent=settlement?T::Step{
        "NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE allocation_domain=91 AND attempt_id=999991)",
        "INSERT INTO ip_alt_settlement_intent(allocation_domain,attempt_id,occurrence_sequence,character_guid,account_id,preparation_epoch,request_key,canonical_start,intent_payload,state)"
        " VALUES (91,999991,999991,72002,43,987,'fixture-lifecycle-settlement','fixture-lifecycle-start','fixture-only',0)",
        "EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE allocation_domain=91 AND attempt_id=999991 AND state=0)"
    }:T::Step{
        "NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE BINARY request_key='fixture-lifecycle-allocation')",
        "INSERT INTO ip_alt_allocation_intent(allocation_domain,request_key,canonical_start,character_guid,account_id,preparation_epoch,intent_payload,state)"
        " VALUES (91,'fixture-lifecycle-allocation','fixture-lifecycle-start',72002,43,987,'fixture-only',0)",
        "EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE BINARY request_key='fixture-lifecycle-allocation' AND state=0)"
    };
    assert(Submit(intent)==R::VerifiedCommit);
    assert(!Predicate(T::NoPendingTrustIntents(72001,42)) &&
        !Predicate(T::NoPendingTrustIntents(72002,42)) &&
        !Predicate(T::NoPendingTrustIntents(72003,43)) &&
        Predicate(T::NoPendingTrustIntents(72104,72104)));
    assert(SubmitSettlement(*closeB)==R::PreconditionRejected && SubmitSettlement(*closeB,true)==R::Uncertain);
    assert(SubmitSettlement(*commission)==R::PreconditionRejected && SubmitSettlement(*commission,true)==R::Uncertain);
    // The old closure postproof includes absence of pending intents;
    // a later intent intentionally invalidates that broader predicate.
    // Verify the exact terminal generation independently.
    assert(Predicate(intent.committedProof) && !Predicate(closeA->committedProof) &&
        Predicate("EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+T::GenerationIdentity(ga)+
            " AND state=2 AND revision=2 AND closed_at=110 AND BINARY close_audit='fixture-lifecycle-close-a')") &&
        Predicate(T::ScopeExists(a)) && Predicate(T::ScopeExists(b)) &&
        Predicate("EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE generation=102 AND state=1 AND revision=1)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE character_guid=72001 AND state IN (0,1))"
            " AND EXISTS (SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid=72002 AND revision=9 AND revoked=0)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_event)"));
    std::printf("PASS retained %s intent blocks generation closure and fresh commission; original/current account, forced rollback, no clearance\\n",
        settlement?"settlement":"allocation");
}

int main(int argc,char** argv)
{
    bool const inspectOnly=argc==3 && std::string_view(argv[2])=="--inspect-suspended-drained";
    bool const inspectPending=argc==3 && std::string_view(argv[2])=="--inspect-suspended-intent";
    bool const inspectCollision=argc==3 && std::string_view(argv[2])=="--inspect-rotation-collision";
    bool const failFinalization=argc==3 && std::string_view(argv[2])=="--fail-finalization";
    bool const inspectFailed=argc==3 && std::string_view(argv[2])=="--inspect-failed-finalization";
    bool const recoverSettlement=argc==3 && std::string_view(argv[2])=="--recover-committed-settlement";
    bool const failPrepare=argc==3 && std::string_view(argv[2])=="--fail-prepare";
    bool const earlierSource=argc==3 && std::string_view(argv[2])=="--earlier-source";
    bool const allocationPending=argc==3 && std::string_view(argv[2])=="--allocation-pending";
    bool const inspectAllocation=argc==3 && std::string_view(argv[2])=="--inspect-allocation-pending";
    bool const allocationEffect=argc==3 && std::string_view(argv[2])=="--allocation-effect-pending";
    bool const inspectEffect=argc==3 && std::string_view(argv[2])=="--inspect-allocation-effect-pending";
    bool const disposeEffect=argc==3 && std::string_view(argv[2])=="--dispose-allocation-effect-pending";
    bool const lifecycleAllocation=argc==3 && std::string_view(argv[2])=="--lifecycle-allocation";
    bool const lifecycleSettlement=argc==3 && std::string_view(argv[2])=="--lifecycle-settlement";
    if ((argc!=2 && !inspectOnly && !inspectPending && !inspectCollision && !failFinalization && !inspectFailed && !recoverSettlement && !failPrepare && !earlierSource && !allocationPending && !inspectAllocation && !allocationEffect && !inspectEffect && !disposeEffect && !lifecycleAllocation && !lifecycleSettlement) || !Env("RUNNER_ENVIRONMENT","github-hosted") ||
        !Env("GITHUB_REPOSITORY","CosmicCuddle/azerothcore-wotlk") ||
        !Env("GITHUB_REF","refs/heads/test/alt-progression-disposable-mysql-20261216") || !Safe(argv[1])) return 2;
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],1,1);
    if (CharacterDatabase.Open()) {MySQL::Library_End(); return 2;}
    if (lifecycleAllocation || lifecycleSettlement)
    {
        TestLifecyclePending(lifecycleSettlement);
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (disposeEffect)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        auto rows=T::InspectPendingAllocations(query);
        assert(rows.available && rows.rows.size()==1 && rows.rows.front().observation==T::PendingAllocationObservation::ExactStartedPair);
        auto const& observed=rows.rows.front();
        auto raw=query("SELECT intent_payload FROM ip_alt_allocation_intent WHERE state=0");
        assert(raw && raw->GetRowCount()==1 && !raw->Fetch()[0].IsNull());
        auto payload=raw->Fetch()[0].Get<std::string>();
        auto original=T::DecodeAllocationIntent(payload);
        assert(original && original->guid==72003 && original->account==43);
        T::ScopeSnapshot realm{0,0,1,0,5,0,201,91,"fixture-allocation-effect-pause","synthetic"};
        T::ScopeSnapshot character{2,1,72003,43,8,1,89,std::nullopt,"fixture-c","synthetic"};
        T::GenerationSnapshot generation{103,1,90,72003,43,1,1,1,original->baseline,original->commissionAudit,std::nullopt,std::nullopt};
        T::AllocationRecoveryAbort recovery{realm,character,generation,payload,observed.sequence,observed.attempt,203,"fixture-audited-allocation-abort"};
        assert(!T::BuildAllocationRecoveryAbort(recovery));
        auto suspend=T::BuildScopeSuspension({character,202,"fixture-recovery-suspend","synthetic"});
        assert(suspend && Submit(*suspend)==R::VerifiedCommit);
        character.state=0; ++character.revision; character.changedAt=202; character.audit="fixture-recovery-suspend";
        recovery.character=character;
        auto plan=T::BuildAllocationRecoveryAbort(recovery);
        assert(plan && Predicate(plan->precondition));
        auto wrong=recovery; ++wrong.attempt;
        auto invalid=T::BuildAllocationRecoveryAbort(wrong);
        assert(invalid && SubmitSettlement(*invalid)==R::PreconditionRejected);
        wrong=recovery; wrong.originalPayload+="x";
        assert(!T::BuildAllocationRecoveryAbort(wrong));
        // The exact pending pair and scope must survive a final-statement
        // failure, not be partially aborted or reclassified as acknowledged.
        assert(SubmitSettlement(*plan,false,true)==R::Uncertain && Predicate(plan->precondition));
        auto outcome=SubmitSettlement(*plan);
        assert(outcome==R::VerifiedCommit && Predicate(plan->committedProof) &&
            SubmitSettlement(*plan)==R::PreconditionRejected);
        auto inventory=T::InspectPendingAllocations(query);
        assert(inventory.available && inventory.rows.empty());
        auto startup=T::InspectStartupRecovery(query);
        assert(startup.state==T::StartupRecoveryState::SuspendedDrained && !startup.pendingAllocationIntents &&
            !startup.startedAttempts && !startup.startedOccurrences && !startup.creditedAttempts);
        assert(Predicate("EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE state=2 AND recovery_at=203"
            " AND BINARY recovery_audit='fixture-audited-allocation-abort' AND occurrence_sequence="+T::Number(observed.sequence)+
            " AND attempt_id="+T::Number(observed.attempt)+") AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_event)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority)"));
        assert(!T::CaptureNokhorRetryCursor(query,91,103,72003,43)); // not original acknowledgement
        std::puts("PASS audited uncredited allocation recovery abort; rollback, retained terminal evidence, no authority or retry");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (allocationEffect || inspectEffect)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        if (allocationEffect) TestNokhorRouteRead(true,true);
        auto inventory=T::InspectPendingAllocations(query);
        assert(inventory.available && inventory.rows.size()==1 &&
            inventory.rows.front().observation==T::PendingAllocationObservation::ExactStartedPair &&
            inventory.rows.front().sequence && inventory.rows.front().attempt);
        auto view=T::InspectStartupRecovery(query);
        assert(view.state==T::StartupRecoveryState::SuspendedUnresolved && view.pendingAllocationIntents==1 &&
            view.startedOccurrences==1 && view.startedAttempts==1 && !view.creditedAttempts &&
            !view.pendingSettlementIntents && !view.activePurchases && !view.onlineCharacters);
        assert(Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_natural_event) AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority)"));
        std::puts("PASS retained allocation exact started pair in current/fresh process; no acknowledgement, clearance or authority");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (allocationPending || inspectAllocation)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        if (allocationPending)
            TestNokhorRouteRead(true);
        auto view=T::InspectStartupRecovery(query);
        assert(view.state==T::StartupRecoveryState::SuspendedUnresolved &&
            view.domain==91 && view.realmRevision==5 && view.pendingAllocationIntents==2 &&
            !view.startedOccurrences && !view.startedAttempts && !view.creditedAttempts &&
            !view.pendingSettlementIntents && !view.activePurchases && !view.onlineCharacters);
        T::ScopeSnapshot realm{0,0,1,0,5,0,201,91,"fixture-allocation-pause","synthetic"};
        auto rotate=T::BuildRestoreDomainRotation({realm,93,205,"fixture-domain-93","synthetic"});
        assert(rotate && Predicate(T::ScopeExists(realm)) && Submit(*rotate)==R::PreconditionRejected);
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_allocation_intent WHERE state=0)=2"));
        auto inventory=T::InspectPendingAllocations(query);
        assert(inventory.available && !inventory.exceedsLimit && inventory.rows.size()==2);
        unsigned missing=0,unverified=0;
        for (auto const& row:inventory.rows)
        {
            if (row.guid==72003 && row.account==43 && row.currentAccount==43 &&
                row.observation==T::PendingAllocationObservation::NoMatchingOccurrence) ++missing;
            if (row.guid==72106 && row.account==42 && row.currentAccount==72104 &&
                row.observation==T::PendingAllocationObservation::Unverified) ++unverified;
        }
        assert(missing==1 && unverified==1);
        auto failed=T::InspectPendingAllocations([](std::string const&){return QueryResult{};});
        assert(!failed.available && !failed.exceedsLimit && failed.rows.empty());
        std::puts("PASS retained allocation inventory original payload, missing occurrence and transferred malformed record; no clearance");
        assert(!IndividualProgressionForwardOffer::CaptureBound(query,176003,72104,72104,1,1,false));
        std::puts("PASS retained allocation blocks drained startup and domain rotation in current/fresh process; no clearance");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (recoverSettlement)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        auto raw=query("SELECT intent_payload FROM ip_alt_settlement_intent WHERE state=0");
        assert(raw && raw->GetRowCount()==1 && !raw->Fetch()[0].IsNull());
        auto payload=raw->Fetch()[0].Get<std::string>();
        auto original=T::DecodeSettlementIntent(payload);
        assert(original && T::SettlementIntentPayload(*original)==payload);
        for (std::size_t n=0;n<payload.size();++n)
            assert(!T::DecodeSettlementIntent(std::string_view(payload).substr(0,n)));
        assert(!T::DecodeSettlementIntent(payload+"x"));
        auto bad=payload; bad.insert(5,"0");assert(!T::DecodeSettlementIntent(bad));
        auto const& s=original->settlement.credit.start;
        assert(s.guid==72002 && s.account==42);
        T::ScopeSnapshot realm{0,1,1,0,4,0,89,91,"fixture-domain","synthetic"};
        T::ScopeSnapshot account{1,1,42,42,5,0,89,std::nullopt,"fixture-account","synthetic"};
        T::ScopeSnapshot character{2,1,72002,42,7,3,89,std::nullopt,"fixture-b","synthetic"};
        T::GenerationSnapshot generation{102,1,90,72002,42,1,1,1,s.baseline,s.commissionAudit,std::nullopt,std::nullopt};
        T::SettlementRecoveryConfirmed recovery{realm,account,character,generation,payload,203,"fixture-confirmed-settlement"};
        assert(!T::BuildSettlementRecoveryConfirmed(recovery));
        auto suspend=[](T::ScopeSnapshot& x,T::U64 at,std::string const& audit)
        {
            auto plan=T::BuildScopeSuspension({x,at,audit,"synthetic"});
            assert(plan && Submit(*plan)==R::VerifiedCommit);
            x.state=0;++x.revision;x.changedAt=at;x.audit=audit;
        };
        suspend(realm,201,"fixture-settlement-realm-pause");
        suspend(character,202,"fixture-settlement-character-pause");
        recovery.realm=realm;recovery.character=character;
        auto plan=T::BuildSettlementRecoveryConfirmed(recovery);
        assert(plan && Predicate(plan->precondition));
        auto wrong=recovery;wrong.originalPayload+="x";assert(!T::BuildSettlementRecoveryConfirmed(wrong));
        // An exact valid payload with changed credit cannot match original.
        auto altered=*original;altered.settlement.credit.exactCredit+="x";
        wrong=recovery;wrong.originalPayload=*T::SettlementIntentPayload(altered);
        auto stale=T::BuildSettlementRecoveryConfirmed(wrong);
        assert(stale && Submit(*stale)==R::PreconditionRejected);
        // An actual changed source row prevents reconciliation. Restore
        // only this deliberately injected disposable fixture drift.
        T::Step drift{
            "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743 AND active=1)",
            "UPDATE character_queststatus_rewarded SET active=0 WHERE guid=72002 AND quest=8743 AND active=1",
            "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=72002 AND quest=8743 AND active=0)"};
        assert(Submit(drift)==R::VerifiedCommit && Submit(*plan)==R::PreconditionRejected);
        assert(Submit({drift.committedProof,"UPDATE character_queststatus_rewarded SET active=1 WHERE guid=72002 AND quest=8743 AND active=0",drift.precondition})==R::VerifiedCommit);
        assert(Predicate(plan->precondition));
        assert(Submit(*plan)==R::VerifiedCommit && Predicate(plan->committedProof) &&
            Submit(*plan)==R::PreconditionRejected);
        auto inventory=T::InspectPendingSettlements(query);
        assert(inventory.available && inventory.rows.empty());
        auto view=T::InspectStartupRecovery(query);
        // A separate credited attempt on A may still need resolution.
        assert(view.state==T::StartupRecoveryState::SuspendedUnresolved &&
            !view.pendingSettlementIntents && view.creditedAttempts==1);
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state=2 AND recovery_at=203"
            " AND BINARY recovery_audit='fixture-confirmed-settlement')=1"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_authority WHERE character_guid=72002 AND revision=3 AND revoked=0)=1"
            " AND (SELECT COUNT(*) FROM character_queststatus_rewarded WHERE guid=72002 AND quest IN (8743,66004) AND active=1)=2"
            " AND (SELECT COUNT(*) FROM characters WHERE money=1000)=2"));
        std::puts("PASS audited already committed settlement recovery; exact effect, drift refusal, no replay or original acknowledgement");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (inspectFailed)
    {
        auto inventory=T::InspectPendingSettlements([](std::string const& sql){return CharacterDatabase.Query(sql);});
        assert(inventory.available && !inventory.exceedsLimit && inventory.rows.size()==1);
        auto const& retained=inventory.rows.front();
        assert(retained.domain==91 && retained.guid==72002 && retained.account==42 &&
            retained.observation==T::PendingObservation::SettledWithEvent);
        assert(Predicate("EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE state=0 AND attempt_id="+
            T::Number(retained.attempt)+" AND occurrence_sequence="+T::Number(retained.sequence)+
            " AND preparation_epoch="+T::Number(retained.epoch)+")"));
        std::puts("PASS read-only recovery inventory identifies retained settled/event rows without acknowledging or clearing intent");
        auto view=T::InspectStartupRecovery([](std::string const& sql){return CharacterDatabase.Query(sql);});
        assert(view.state==T::StartupRecoveryState::ActiveRealmRequiresSuspension &&
            view.domain==91 && view.realmRevision==4 && view.pendingSettlementIntents==1 &&
            !view.startedOccurrences && !view.startedAttempts && !view.activePurchases && !view.onlineCharacters);
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state=0 AND character_guid=72002)=1"
            " AND (SELECT COUNT(*) FROM ip_alt_natural_event WHERE character_guid=72002)=2"
            " AND (SELECT COUNT(*) FROM character_queststatus_rewarded WHERE guid=72002 AND quest IN (8743,66004) AND active=1)=2"));
        namespace O=IndividualProgressionForwardOffer;
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        assert(!O::CaptureBound(query,174103,72001,42,1,1,false) &&
            !O::Display::Capture(query,72002,42,1,1,true));
        auto independent=O::Display::Capture(query,72104,72104,1,1,false);
        assert(independent && independent->Bind(query,174104,72104,72104,false));
        std::puts("PASS fresh process pending settlement blocks affected purchase evidence without revoking unrelated evidence");
        std::puts("PASS new process observes actual failed finalization with committed effect and unresolved durable intent; no reconstructed owner or clearance");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (inspectCollision)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        auto view=T::InspectStartupRecovery(query);
        assert(view.state==T::StartupRecoveryState::SuspendedDrained &&
            view.domain==93 && view.realmRevision==6 && !view.pendingSettlementIntents);
        T::ScopeSnapshot realm{0,0,1,0,6,0,205,93,"fixture-domain-93","fixture-restore-domain"};
        // This synthetic orphaned terminal intent has no occurrence FK.
        // A drained inventory is NOT proof a proposed domain was never used.
        assert(Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE allocation_domain=94 AND state=2 AND recovery_at=206 AND BINARY recovery_audit='fixture-terminal-domain-collision')=1"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_trusted_occurrence WHERE allocation_domain=94)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE allocation_domain=94)"));
        auto rotate=T::BuildRestoreDomainRotation({realm,94,207,"fixture-domain-94","fixture-restore-domain"});
        assert(rotate && Predicate(T::ScopeExists(realm)) && !Predicate(rotate->precondition));
        assert(Submit(*rotate)==R::PreconditionRejected && Submit(*rotate,true)==R::Uncertain);
        assert(Predicate(T::ScopeExists(realm)+" AND (SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE allocation_domain=94 AND state=2)=1"));
        auto unused=T::BuildRestoreDomainRotation({realm,95,207,"fixture-domain-95","fixture-restore-domain"});
        assert(unused && Predicate(unused->precondition)); // no reservation or mutation
        std::puts("PASS terminal settlement orphan blocks reuse of proposed domain; exact retained record and scope unchanged");
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    if (inspectOnly || inspectPending)
    {
        // A separate executable invocation has no previous in-process hold
        // or load epoch. Inspect retained state, never authorize activation.
        auto view=T::InspectStartupRecovery([](std::string const& sql){return CharacterDatabase.Query(sql);});
        assert(view.domain==93 && view.realmRevision==6 && !view.startedOccurrences &&
            !view.startedAttempts && !view.creditedAttempts && !view.activePurchases && !view.onlineCharacters);
        if (inspectPending)
        {
            assert(view.state==T::StartupRecoveryState::SuspendedUnresolved && view.pendingSettlementIntents==1);
            auto inventory=T::InspectPendingSettlements([](std::string const& sql){return CharacterDatabase.Query(sql);});
            assert(inventory.available && inventory.rows.size()==1 && inventory.rows.front().domain==91 &&
                inventory.rows.front().observation==T::PendingObservation::SettledWithEvent);
            T::ScopeSnapshot realm{0,0,1,0,6,0,205,93,"fixture-domain-93","fixture-restore-domain"};
            auto rotate=T::BuildRestoreDomainRotation({realm,94,206,"fixture-domain-94","fixture-restore-domain"});
            assert(rotate && Predicate(T::ScopeExists(realm)) && !Predicate(rotate->precondition));
            assert(Submit(*rotate)==R::PreconditionRejected);
            assert(Predicate("(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state=0)=1"));
            std::puts("PASS fresh process simulated retained terminal settlement intent blocks drained status and domain rotation; no auto-clear");
        }
        else
        {
            assert(view.state==T::StartupRecoveryState::SuspendedDrained && !view.pendingSettlementIntents);
            // Singleton anchor distinguishes a verified empty inventory
            // from a failed or unavailable query in the same read.
            auto inventory=T::InspectPendingSettlements([](std::string const& sql){return CharacterDatabase.Query(sql);});
            assert(inventory.available && !inventory.exceedsLimit && inventory.rows.empty());
            auto failed=T::InspectPendingSettlements([](std::string const&){return QueryResult{};});
            assert(!failed.available && !failed.exceedsLimit && failed.rows.empty());
            std::puts("PASS verified empty recovery inventory distinguished from unavailable query; no activation");
            std::puts("PASS fresh process durable suspended recovery inventory; no reconstructed owner or automatic activation");
        }
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    Test(failFinalization,failPrepare,earlierSource);
    if (failFinalization || failPrepare || earlierSource)
    {
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    TestForwardPayment();
    TestForwardAllServices();
    TestSupplementalOfferInputs();
    TestNormalOccurrenceAbort();
    TestNokhorRouteRead();
    TestAbandonedOccurrenceRecovery();
    TestRestoreDomainRotation();
    CharacterDatabase.Close(); MySQL::Library_End(); return 0;
}
