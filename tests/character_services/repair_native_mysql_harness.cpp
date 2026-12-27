#include "RepairProducerPreimageSql.h"
// CosmicCuddle: isolated real connector + coordinator proof. No Player or NPC.
// Never run against production. Original owner and Challenge holds are
// intentionally retained when the disposable process exits.
#include "ManagedCharacterCoordinator.h"
#include "SharedServiceAdmissionFixtureSql.h"
#include "RepairIntentFixtureInspection.h"
#include "GeneratedRepairReservationFixtureSql.h"
#include "FrozenRepairQuoteFixtureSql.h"
#include "SharedCharacterAdmissionFixture.h"
#include "IndividualProgressionManagedPurchaseSql.h"
#include "MySQLThreading.h"
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <string_view>
#include <thread>

using namespace Acore::CharacterWriteOrdering;
using C=ManagedCharacterCoordinator;
using S=ManagedRepairFixtureSql;

// Access only in this disposable connector executable. No public production
// gate or arbitrary caller-controlled read-only exemption is introduced.
struct RepairReleasePoolFixtureAccess
{
    static std::unique_lock<std::mutex> Acquire(uint64 stamp,bool& changed)
    { return CharacterDatabase.TryAcquireRepairReleasePoolGate(stamp,changed); }
};

static bool Env(char const* key,std::string_view expected)
{
    auto* value=std::getenv(key);
    return value && std::string_view(value)==expected;
}
static bool Safe(std::string_view conn)
{
    constexpr std::string_view prefix="127.0.0.1;",suffix=";repairnative;repairnative;cosmic_repair_native_proof";
    if (!conn.starts_with(prefix) || !conn.ends_with(suffix) || conn.size()<=prefix.size()+suffix.size()) return false;
    auto port=conn.substr(prefix.size(),conn.size()-prefix.size()-suffix.size());
    unsigned n=0; auto parsed=std::from_chars(port.data(),port.data()+port.size(),n);
    return parsed.ec==std::errc{} && parsed.ptr==port.data()+port.size() && n && n<=65535;
}
static bool Predicate(std::string const& sql)
{
    auto row=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
}
static C::Holder Holder(uint32 guid)
{
    auto holder=std::make_shared<CharacterDatabaseQueryHolder>();
    holder->SetSize(1);
    auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    stmt->SetData(0,guid);
    assert(holder->SetPreparedQuery(0,stmt));
    return holder;
}
static uint64 WaitPoolIdleObservation()
{
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    do
    {
        if (auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle()) return *stamp;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now()<end);
    std::abort();
}
static void PoolPublicationCases()
{
    auto initial=WaitPoolIdleObservation();
    bool done=false,verified=false;
    auto proof=CharacterDatabase.AsyncQuery("SELECT 1");
    proof.WithCallback([&](QueryResult row)
    {
        verified=ManagedCharacterSaveSql::DecodeProof(std::move(row));
        done=true;
    });
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (!done && std::chrono::steady_clock::now()<end)
    {
        proof.InvokeIfReady();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(done && verified);
    auto afterProof=WaitPoolIdleObservation();
    assert(afterProof==initial+1);
    // Only reviewed exact prepared SELECTs and internal pings are exempt.
    auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
    stmt->SetData(0,uint32(86));
    (void)CharacterDatabase.Query(stmt);
    assert(WaitPoolIdleObservation()==afterProof);
    stmt=CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
    stmt->SetData(0,uint32(86));
    done=false;
    auto read=CharacterDatabase.AsyncQuery(stmt);
    read.WithPreparedCallback([&](PreparedQueryResult){done=true;});
    end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (!done && std::chrono::steady_clock::now()<end)
    {
        read.InvokeIfReady();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(done && WaitPoolIdleObservation()==afterProof);
    CharacterDatabase.KeepAlive();
    assert(WaitPoolIdleObservation()==afterProof);
    bool changed=true;
    auto gate=RepairReleasePoolFixtureAccess::Acquire(initial,changed);
    assert(gate.owns_lock() && !changed);
    // Contention is not a changed stamp and cannot grant release. Call
    // from a distinct thread, never recursively try_lock the same mutex.
    std::thread contender([&]
    {
        bool intervened=true;
        auto other=RepairReleasePoolFixtureAccess::Acquire(initial,intervened);
        assert(!other.owns_lock() && !intervened);
    });
    contender.join();
    gate.unlock();
    assert(Predicate("1=1"));
    auto afterDirect=WaitPoolIdleObservation();
    assert(afterDirect==afterProof+1);
    auto stale=RepairReleasePoolFixtureAccess::Acquire(initial,changed);
    assert(!stale.owns_lock() && changed);
    auto tx=CharacterDatabase.BeginTransaction();
    // Deliberately no rows modified; raw publication itself must be seen.
    tx->Append("UPDATE characters SET money=money WHERE guid=0");
    assert(CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get());
    auto const afterRaw=WaitPoolIdleObservation();
    assert(afterRaw==afterDirect+1);
    auto blocked=CharacterDatabase.BeginTransaction();
    blocked->Append("UPDATE characters SET money=money+1 WHERE guid=86");
    assert(!CharacterDatabase.AsyncCommitTransactionOnce(std::move(blocked),afterDirect).m_future.get());
    assert(WaitPoolIdleObservation()==afterRaw); // no task was published
    assert(Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=86 AND money=1000)"));
    auto exact=WaitPoolIdleObservation();
    auto allowed=CharacterDatabase.BeginTransaction();
    allowed->Append("UPDATE characters SET money=money WHERE guid=0");
    assert(CharacterDatabase.AsyncCommitTransactionOnce(std::move(allowed),exact).m_future.get());
    assert(WaitPoolIdleObservation()==exact+1);
    std::puts("PASS atomic observed publication refuses stale stamp without enqueue or mutation, exact idle stamp admits");
    std::puts("PASS real pool gate exact stamp, reviewed prepared reads and pings drain, contention busy, unknown activity blocks");
}
static void Wait(C& c,uint32 guid,C::State target)
{
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(20);
    while (std::chrono::steady_clock::now()<end)
    {
        assert(c.Pump());
        auto state=c.Status(guid);
        if (state==target) return;
        if (state==C::State::Blocked)
        {
            std::fprintf(stderr,"unexpected blocked state for fixture %u target %d\n",guid,int(target));
            std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::fprintf(stderr,"timeout for fixture %u target %d\n",guid,int(target));
    std::abort();
}
static void Test(C& c,uint32 guid,uint32 account,uint32 item,uint64 attempt,
                 char const* token,bool commit,bool wrongPreimage)
{
    DurableClaimKey key{guid,account,token};
    ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
    ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
    auto attached=initial; ++attached.generation;
    assert(c.BeginAdmission(key,attempt+1000,Holder(guid),true,initial));
    Wait(c,guid,C::State::Ready);
    assert(!c.TakeReadySnapshot(key,other));
    auto snapshot=c.TakeReadySnapshot(key,initial);
    assert(snapshot);
    auto foreign=Holder(guid);
    auto wrongKey=key; ++wrongKey.account;
    assert(c.MatchesTakenAdmissionSnapshot(key,*snapshot,initial));
    assert(!c.MatchesTakenAdmissionSnapshot(key,*snapshot,other));
    assert(!c.MatchesTakenAdmissionSnapshot(key,*snapshot,attached));
    assert(!c.MatchesTakenAdmissionSnapshot(wrongKey,*snapshot,initial));
    assert(!c.MatchesTakenAdmissionSnapshot(key,*foreign,initial));
    assert(!c.ConfirmAttachment(key,true,true,initial));
    assert(c.ConfirmAttachment(key,true,true,attached));
    assert(!c.MatchesTakenAdmissionSnapshot(key,*snapshot,initial));
    auto attachedFence=c.ReadAttachedFence(guid,account,attached);
    assert(attachedFence);
    assert(!c.BeginRetirement(key,attempt+4000,true)); // native owner cannot retire on a bool
    assert(!c.BeginFinalFullSave(*attachedFence,attempt+5000,other,true));
    assert(!c.BeginFinalFullSave(*attachedFence,attempt+5000,attached,false));
    assert(c.MatchesAttachedFence(*attachedFence));
    assert(!c.BeginRepairFixture(key,attempt,other,true));
    assert(!c.BeginRepairFixture(key,attempt,attached,false));
    auto f=c.BeginRepairFixture(key,attempt,attached,true);
    assert(f && f->revision==1);
    ManagedRepairFixture p{*f,attempt,999,20,item,1234,1000,250,
        static_cast<uint16>(wrongPreimage?1:0),100,15};
    auto mismatched=p; ++mismatched.attempt;
    assert(!c.SubmitRepairFixture(mismatched,attached));
    assert(!c.SubmitRepairFixture(p,other));
    assert(!c.BeginMoneySave(key,attempt+2000) && !c.BeginPurchase(key,attempt+3000));
    assert(!c.BeginRetirement(key,attempt+4000,true));
    assert(!Predicate(S::Proof(p)));
    assert(c.SubmitRepairFixture(p,attached));
    Wait(c,guid,commit?C::State::RepairFixtureHeld:C::State::Blocked);
    if (commit)
    {
        assert(Predicate(S::Proof(p)));
        assert(c.MatchesHeldRepairFixture(p,attached));
        assert(!c.MatchesHeldRepairFixture(p,other));
        mismatched=p; ++mismatched.cost;
        assert(!c.MatchesHeldRepairFixture(mismatched,attached));
        std::puts("PASS native original attachment, positive async ack, independent exact receipt and held delivery");
        assert(!c.ClaimRepairFixtureReconciliation(p,other));
        assert(!c.ClaimRepairFixtureReconciliation(mismatched,attached));
        assert(c.ClaimRepairFixtureReconciliation(p,attached));
        assert(c.Status(guid)==C::State::RepairFixtureReconciling);
        assert(!c.ClaimRepairFixtureReconciliation(p,attached));
        assert(!c.MatchesHeldRepairFixture(p,attached));
        assert(!c.FinishRepairFixtureReconciliationHeld(p,other,true));
        assert(!c.FinishRepairFixtureReconciliationHeld(mismatched,attached,true));
        assert(c.MatchesRepairFixtureReconciliation(p,attached));
        assert(!c.BeginMoneySave(key,attempt+9000) && !c.BeginPurchase(key,attempt+10000));
        // This synthetic bool checks the coordinator's one-shot state
        // machine only; no actual Player field or stat has been changed.
        assert(c.FinishRepairFixtureReconciliationHeld(p,attached,true));
        assert(c.Status(guid)==C::State::RepairFixtureReconciledHeld);
        assert(!c.ClaimRepairFixtureReconciliation(p,attached));
        assert(!c.FinishRepairFixtureReconciliationHeld(p,attached,true));
        assert(Predicate(S::Proof(p)));
        std::puts("PASS synthetic one-shot reconciliation claim and retained hold, not actual Player reconciliation");
    }
    else
    {
        assert(!Predicate(S::Proof(p)));
        auto actual=p; actual.durability=0;
        assert(Predicate(ManagedCharacterAdmissionSql::Current(*f)+" AND "+S::ExactImage(actual,false)+
            " AND "+S::OpenAttempt(actual)+Acore::StringFormat(" AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",attempt)));
        assert(!c.MatchesHeldRepairFixture(p,attached));
        std::puts(wrongPreimage?"PASS native stale preimage blocked with exact unchanged effect":
            "PASS native injected late item failure rolled back debit, revision and receipt; hold retained");
    }
    // Never retry an ambiguous effect, never release without reconciliation.
    assert(!c.SubmitRepairFixture(p,attached));
    assert(!c.BeginRepairFixture(key,attempt+5000,attached,true));
    assert(!c.BeginMoneySave(key,attempt+6000) && !c.BeginPurchase(key,attempt+7000));
    assert(!c.BeginRetirement(key,attempt+8000,true));
    assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
}
// Test actual reservation builders in an exclusive disposable fixture.
// Not a runtime admission route or real player; no service effects.
static void CrossAdmission(uint32 guid,uint32 account,uint32 item,uint64 attempt,int order)
{
    namespace M=IndividualProgressionManagedPurchase;
    namespace P=IndividualProgressionAltPurchase;
    using A=SharedServiceAdmissionFixtureSql;
    DurableClaimKey key{guid,account,guid==45?"44444444444444444444444444444444":
        guid==46?"55555555555555555555555555555555":"66666666666666666666666666666666"};
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    assert(commit(ManagedCharacterAdmissionSql::BuildClaim(key)));
    auto row=CharacterDatabase.Query("SELECT epoch FROM cosmic_character_owner_active WHERE guid={}",guid);
    assert(row && row->GetRowCount()==1);
    DurableCharacterFence f{key,row->Fetch()[0].Get<uint64>(),1};
    ManagedRepairFixture repair{f,attempt,999,20,item,1234,1000000,250,0,100,15};
    M::Plan purchase{f,{attempt+1000,guid,account,f.epoch,P::Service::Travel,0,0,0,42,1,1,1,
        IndividualProgressionAltTravel::CostCopper},{guid,account,1000000,0,0,0,false,""},1800000000};
    assert(S::Valid(repair) && M::Valid(purchase));
    assert(Predicate(ManagedCharacterAdmissionSql::Current(f)+" AND "+A::ClearChallenge(guid)+" AND "+S::ClearPurchase(repair)));
    bool r=false,p=false;
    if (order==0)
    {
        r=commit(A::ReserveRepair(repair));
        assert(r);
        p=commit(M::ReserveSharedAdmissionFixture(purchase));
        assert(!p);
    }
    else if (order==1)
    {
        p=commit(M::ReserveSharedAdmissionFixture(purchase));
        assert(p);
        auto updated=repair; ++updated.fence.revision; // exact new fence, not merely stale revision rejection
        r=commit(A::ReserveRepair(updated));
        assert(!r);
    }
    else
    {
        auto first=CharacterDatabase.AsyncCommitTransactionOnce(A::ReserveRepair(repair));
        auto second=CharacterDatabase.AsyncCommitTransactionOnce(M::ReserveSharedAdmissionFixture(purchase));
        r=first.m_future.get(); p=second.m_future.get();
        assert(r!=p);
    }
    if (r)
        assert(Predicate(A::ReservedRepair(repair)));
    else
        assert(Predicate(M::Reserved(purchase)+" AND "+A::ClearChallenge(guid)));
    assert(Predicate(S::ExactImage(repair,false)));
    assert(Predicate(Acore::StringFormat(
        "(SELECT COUNT(*) FROM repair_fixture_receipt WHERE attempt_id={})=0",attempt)));
    std::printf("PASS cross-service reservation order %d: Challenge=%d IP=%d; exact exclusive hold, unchanged money/item\n",order,int(r),int(p));
}

static void InspectRestartAdmission()
{
    using O=SharedAdmissionObservation;
    assert(Predicate("(SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 42 AND 47)=6"
        " AND (SELECT COUNT(*) FROM repair_fixture_receipt)=1"));
    for (uint32 guid=42;guid<=47;++guid)
    {
        assert(InspectSharedAdmissionFixture(guid,guid-35)==O::MultipleHolds);
        assert(!MayLoadWithoutSharedHoldFixture(guid,guid-35));
    }
    assert(InspectSharedAdmissionFixture(48,13)==O::Clear);
    assert(MayLoadWithoutSharedHoldFixture(48,13));
    assert(InspectSharedAdmissionFixture(48,99)==O::Unverified);
    assert(!MayLoadWithoutSharedHoldFixture(48,99));
    assert(InspectSharedAdmissionFixture(0,13)==O::Unverified);
    assert(InspectSharedAdmissionFixture(49,14)==O::RetainedChallenge);
    assert(InspectSharedAdmissionFixture(50,15)==O::RetainedOwner);
    assert(!MayLoadWithoutSharedHoldFixture(49,14));
    assert(!MayLoadWithoutSharedHoldFixture(50,15));
    assert(InspectSharedAdmissionFixture(51,16)==O::RetainedPurchase);
    assert(!MayLoadWithoutSharedHoldFixture(51,16));
    assert(InspectSharedAdmissionFixture(52,17)==O::Clear);
    assert(MayLoadWithoutSharedHoldFixture(52,17));
    // The actual common legacy-login predicate refuses retained durable
    // ownership even with no live coordinator in this fresh process.
    assert(!MayLoadWithoutRetainedSharedOwner(0));
    assert(!MayLoadWithoutRetainedSharedOwner(49));
    assert(!MayLoadWithoutRetainedSharedOwner(50));
    assert(MayLoadWithoutRetainedSharedOwner(51)); // IP checked separately
    assert(MayLoadWithoutRetainedSharedOwner(52));
    assert(!MayLoadWithoutPendingPurchase(51,true));
    std::puts("PASS fresh process durable admission observation, exact account, no inherited ownership or automatic clearance");
}

static void SharedClaimFixture(bool missing)
{
    C c(97502);
    auto exercise=[&](uint32 guid,uint32 account,char const* token,uint64 op,bool ready)
    {
        DurableClaimKey key{guid,account,token};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,op,Holder(guid),true,initial,true));
        Wait(c,guid,ready?C::State::Ready:C::State::Blocked);
        assert(c.BlocksLegacyAdmission(account,guid));
        if (ready)
        {
            auto snapshot=c.TakeReadySnapshot(key,initial);
            assert(snapshot);
            assert(!c.MatchesTakenAdmissionSnapshot(key,*snapshot,initial));
            assert(!c.ConfirmAttachment(key,true,true,attached));
            assert(!c.ReadAttachedFence(guid,account,attached));
            assert(Predicate(Acore::StringFormat(
                "EXISTS (SELECT 1 FROM cosmic_character_owner_active a JOIN cosmic_character_owner_epoch e ON a.epoch=e.epoch"
                " WHERE a.guid={} AND a.account_id={} AND a.revision=1 AND e.claim_token=UNHEX('{}'))",guid,account,token)));
        }
        else
        {
            assert(!c.TakeReadySnapshot(key,initial));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch WHERE claim_token=UNHEX('{}'))",token)));
        }
    };
    if (missing)
    {
        exercise(52,17,"A1111111111111111111111111111111",801,false);
        std::puts("PASS missing shared schema claim refused without new epoch");
    }
    else
    {
        exercise(49,14,"A2222222222222222222222222222222",802,false);
        exercise(50,15,"A3333333333333333333333333333333",803,false);
        exercise(51,16,"A4444444444444444444444444444444",804,false);
        exercise(52,99,"A5555555555555555555555555555555",805,false);
        exercise(48,13,"A6666666666666666666666666666666",806,true);
        std::puts("PASS atomic shared claim refusal and exact snapshot delivery; no attachment or release");
    }
}

// Separate disposable owners; no real Player or released writer.
// The second executable invocation has no original in-memory plan.
static void RepairIntentCases()
{
    using A=SharedServiceAdmissionFixtureSql;
    using O=RepairIntentObservation;
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    for (uint32 guid=53;guid<=55;++guid)
    {
        uint32 account=guid-35;
        uint64 attempt=guid+200;
        DurableClaimKey key{guid,account,guid==53?"B1111111111111111111111111111111":
            guid==54?"B2222222222222222222222222222222":"B3333333333333333333333333333333"};
        assert(commit(ManagedCharacterAdmissionSql::BuildClaim(key,true)));
        auto row=CharacterDatabase.Query("SELECT epoch FROM cosmic_character_owner_active WHERE guid={}",guid);
        assert(row && row->GetRowCount()==1);
        DurableCharacterFence f{key,row->Fetch()[0].Get<uint64>(),1};
        ManagedRepairFixture p{f,attempt,999,20,guid+860,1234,1000,250,0,100,15};
        assert(S::Valid(p));
        assert(InspectRepairIntentFixture(attempt,guid,account)==O::Unverified);
        assert(!commit(S::Build(p,true)));
        assert(commit(A::ReserveRepairWithIntent(p)));
        assert(Predicate(S::Intent(p)+" AND "+A::ReservedRepair(p)));
        assert(!commit(A::ReserveRepairWithIntent(p)));
        assert(InspectRepairIntentFixture(attempt,guid,account)==O::ReservedPreimage);
        assert(InspectRepairIntentFixture(attempt,guid,account+99)==O::Unverified);
        auto mismatch=p; ++mismatch.maximum; // same quote and original image, different typed intent
        assert(!commit(S::Build(mismatch,true)));
        assert(InspectRepairIntentFixture(attempt,guid,account)==O::ReservedPreimage);
        if (guid==53)
        {
            assert(commit(S::Build(p,true)));
            assert(InspectRepairIntentFixture(attempt,guid,account)==O::CommittedPostimage);
            assert(!commit(S::Build(p,true)));
            assert(Predicate(S::Intent(p)+" AND "+S::Proof(p)));
        }
        else if (guid==55)
        {
            // Original typed evidence retained, but independent preimage
            // changed by a synthetic competing writer. Not recoverable.
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append("UPDATE item_instance SET durability=1 WHERE guid=915 AND owner_guid=55 AND durability=0");
            assert(commit(std::move(tx)));
            assert(!commit(S::Build(p,true)));
            assert(InspectRepairIntentFixture(attempt,guid,account)==O::Unverified);
            assert(Predicate(S::Intent(p)+" AND "+S::OpenAttempt(p)+
                " AND "+ManagedCharacterAdmissionSql::Current(f)));
        }
    }
    std::puts("PASS native durable repair intent, mismatched/replayed effect refusal, original hold retained");
}

static void ObserveRepairIntentRestart()
{
    using O=RepairIntentObservation;
    assert(InspectRepairIntentFixture(253,53,18)==O::CommittedPostimage);
    assert(InspectRepairIntentFixture(254,54,19)==O::ReservedPreimage);
    assert(InspectRepairIntentFixture(255,55,20)==O::Unverified);
    assert(InspectRepairIntentFixture(253,53,19)==O::Unverified);
    assert(InspectRepairIntentFixture(999,53,18)==O::Unverified);
    std::puts("PASS fresh process reconstructs exact stored intent and distinguishes committed/reserved/changed image without release");
}

static void RepairIntentCoordinatorCases()
{
    using O=RepairIntentObservation;
    C c(97503);
    for (uint32 guid=56;guid<=57;++guid)
    {
        uint32 account=guid-35;
        uint64 attempt=guid+200;
        DurableClaimKey key{guid,account,guid==56?"C1111111111111111111111111111111":"C2222222222222222222222222222222"};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,attempt+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached)); // synthetic owner only
        auto f=c.BeginRepairFixture(key,attempt,attached,true,true);
        assert(f && f->revision==1);
        ManagedRepairFixture p{*f,attempt,999,20,guid+860,1234,1000,250,0,100,15};
        assert(c.MatchesRepairFixturePreparation(p));
        assert(!c.DecideReservedRepairFixture(p,attached,true));
        assert(!c.SubmitRepairFixture(p,other));
        assert(c.SubmitRepairFixture(p,attached));
        Wait(c,guid,C::State::RepairIntentReserved);
        assert(InspectRepairIntentFixture(attempt,guid,account)==O::ReservedPreimage);
        auto changed=p; ++changed.maximum;
        assert(!c.MatchesReservedRepairFixture(changed,attached));
        assert(!c.DecideReservedRepairFixture(changed,attached,true));
        assert(!c.DecideReservedRepairFixture(p,other,true));
        assert(!c.SubmitRepairFixture(p,attached));
        assert(!c.BeginMoneySave(key,attempt+2000) && !c.BeginPurchase(key,attempt+3000));
        assert(!c.BeginRetirement(key,attempt+4000,true));
        if (guid==56)
        {
            assert(c.DecideReservedRepairFixture(p,attached,true)); // synthetic coverage/preimage decision
            assert(!c.DecideReservedRepairFixture(p,attached,true));
            Wait(c,guid,C::State::RepairFixtureHeld);
            assert(InspectRepairIntentFixture(attempt,guid,account)==O::CommittedPostimage);
            assert(c.ClaimRepairFixtureReconciliation(p,attached));
            assert(c.FinishRepairFixtureReconciliationHeld(p,attached,true));
            assert(c.Status(guid)==C::State::RepairFixtureReconciledHeld);
            assert(!c.ClaimRepairFixtureReconciliation(p,attached));
        }
        else
        {
            assert(!c.DecideReservedRepairFixture(p,attached,false));
            assert(c.Status(guid)==C::State::Blocked);
            assert(InspectRepairIntentFixture(attempt,guid,account)==O::ReservedPreimage);
            assert(!c.DecideReservedRepairFixture(p,attached,true));
        }
        assert(!c.BeginMoneySave(key,attempt+5000) && !c.BeginPurchase(key,attempt+6000));
        assert(!c.BeginRetirement(key,attempt+7000,true));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
    }
    std::puts("PASS same coordinator lane durable reservation, exact owner decision, held committed effect and negative decision without debit or release");
}

// Exercise existing native money/full-save routes, not a replacement
// serializer. All participants are disposable and no lane is released.
static void SharedOrdinarySaveCases()
{
    using M=ManagedCharacterSaveSql;
    using F=ManagedFullSaveSql;
    using A=SharedServiceAdmissionFixtureSql;
    C c(97504);
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    for (uint32 guid=58;guid<=61;++guid)
    {
        uint32 account=guid-35;
        uint64 attempt=guid+200,saveId=guid+5000;
        DurableClaimKey key{guid,account,guid==58?"D1111111111111111111111111111111":
            guid==59?"D2222222222222222222222222222222":
            guid==60?"D3333333333333333333333333333333":"D4444444444444444444444444444444"};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,attempt+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        auto f=c.ReadAttachedFence(guid,account,attached);
        assert(f && f->revision==1);
        ManagedRepairFixture p{*f,attempt,999,20,guid+860,1234,1000,250,0,100,15};
        bool const full=guid<=59,challengeFirst=(guid==58 || guid==60);
        if (challengeFirst)
            assert(commit(A::ReserveRepairWithIntent(p)));
        if (full)
        {
            auto held=c.BeginFullSave(key,saveId,true);
            assert(held && held->revision==1);
            ManagedFullSave save{*held,saveId,1000,1000};
            // Real native prepared full-row item update: change only
            // durability in this exact fixture, all other values match.
            assert(c.SubmitFullSave(save,[&](CharacterDatabaseTransaction const& tx)
            {
                auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UPD_ITEM_INSTANCE);
                stmt->SetData(0,uint32(1234)); stmt->SetData(1,guid);
                stmt->SetData(2,uint32(17)); stmt->SetData(3,uint32(0));
                stmt->SetData(4,uint32(1)); stmt->SetData(5,uint32(0));
                stmt->SetData(6,std::string("0 0 0 0 0")); stmt->SetData(7,uint32(8));
                stmt->SetData(8,std::string("1 2 3")); stmt->SetData(9,int16(0));
                stmt->SetData(10,uint16(1)); stmt->SetData(11,uint32(99));
                stmt->SetData(12,std::string("ordinary save")); stmt->SetData(13,p.item);
                tx->Append(stmt);
                return true;
            }));
            Wait(c,guid,challengeFirst?C::State::Blocked:C::State::FullSaveReady);
            assert(!c.ConfirmFullSave(*f,saveId,1000,true));
            assert(Predicate(Acore::StringFormat(
                "EXISTS (SELECT 1 FROM item_instance WHERE guid={} AND owner_guid={} AND durability={})",
                p.item,guid,challengeFirst?0:1)));
            if (!challengeFirst) assert(Predicate(F::Proof(save,true)));
        }
        else
        {
            auto held=c.BeginMoneySave(key,saveId,true);
            assert(held && held->revision==1);
            ManagedMoneySave save{*held,saveId,1000,900};
            assert(c.SubmitMoneySave(save));
            Wait(c,guid,challengeFirst?C::State::Blocked:C::State::SaveReady);
            assert(!c.ConfirmMoneySave(key,true));
            if (!challengeFirst) assert(Predicate(M::Proof(save,MutationOutcome::VerifiedCommit,true)));
        }
        if (challengeFirst)
        {
            assert(Predicate(S::Intent(p)+" AND "+A::ReservedRepair(p)));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE save_id={}) AND NOT EXISTS (SELECT 1 FROM cosmic_character_money_save WHERE save_id={})",saveId,saveId)));
        }
        else
        {
            // Save won the original revision, so the old repair plan
            // cannot acquire the hold. Do not release or rebase here.
            assert(!commit(A::ReserveRepairWithIntent(p)));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE attempt_id={})",attempt)));
        }
        assert(!c.BeginRepairFixture(key,attempt+3000,attached,true,true));
        assert(!c.BeginMoneySave(key,saveId+1000,true) && !c.BeginRetirement(key,saveId+2000,true));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
    }
    std::puts("PASS shared ordinary full-row item and money saves refuse retained Challenge holds; save-first stale repair refused; all lanes held");
}

static void GeneratedRepairAttemptCases()
{
    using G=GeneratedRepairReservationFixtureSql;
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    std::vector<ManagedRepairFixture> plans;
    for (uint32 guid=62;guid<=67;++guid)
    {
        uint32 account=guid-35;
        DurableClaimKey key{guid,account,guid==62?"E1111111111111111111111111111111":
            guid==63?"E2222222222222222222222222222222":
            guid==64?"E3333333333333333333333333333333":
            guid==65?"E4444444444444444444444444444444":
            guid==66?"E5555555555555555555555555555555":"E6666666666666666666666666666666"};
        assert(commit(ManagedCharacterAdmissionSql::BuildClaim(key,true)));
        auto row=CharacterDatabase.Query("SELECT epoch FROM cosmic_character_owner_active WHERE guid={}",guid);
        assert(row && row->GetRowCount()==1);
        DurableCharacterFence f{key,row->Fetch()[0].Get<uint64>(),1};
        plans.push_back({f,0,999,20,guid+860,1234,1000,250,0,100,15});
        assert(G::Valid(plans.back()) && !S::Valid(plans.back()));
        assert(!G::ReadBoundAttempt(plans.back(),true));
    }
    // Establish two independent positive allocations without contention.
    // The concurrent phase below has a separate safety oracle and checks
    // both acknowledgements, even if the first is negative.
    assert(commit(G::Build(plans[0])));
    assert(commit(G::Build(plans[1])));
    auto first=G::ReadBoundAttempt(plans[0],true);
    auto second=G::ReadBoundAttempt(plans[1],true);
    assert(first && second && *first!=*second);
    for (unsigned i=0;i<2;++i)
    {
        auto const& p=plans[i];
        auto id=i?*second:*first;
        assert(!G::ReadBoundAttempt(p,false));
        auto mismatch=p; ++mismatch.maximum;
        assert(!G::ReadBoundAttempt(mismatch,true));
        assert(!commit(G::Build(p)));
        assert(G::ReadBoundAttempt(p,true)==id);
        // Legacy synthetic offer=item effect MUST NOT authorize a canonical
        // zero-offer reservation, even with exact typed intent and key.
        auto legacy=p; legacy.attempt=id;
        assert(!commit(S::Build(legacy,true)));
        assert(G::ReadBoundAttempt(p,true)==id);
    }
    // Owner 64 has a stale item image; owner65 has a synthetic intent
    // insertion failure AFTER original AUTO_INCREMENT allocation.
    for (unsigned i=2;i<4;++i)
    {
        auto const& p=plans[i];
        assert(!commit(G::Build(p)));
        assert(!G::ReadBoundAttempt(p,true));
        assert(Predicate(Acore::StringFormat(
            "NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})"
            " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={})"
            " AND {}",p.fence.key.guid,p.fence.key.guid,ManagedCharacterAdmissionSql::Current(p.fence))));
    }
    std::puts("PASS original database-generated repair attempts bound atomically to exact zero-offer intent; duplicate/mismatch/legacy effect refused; failed second insert rolled back");

    // Separate concurrent owners. InnoDB may deadlock on absence/gap
    // predicates even with distinct character keys. Do not automatically
    // retry, relax the guards, or infer success from absent rows.
    auto a=CharacterDatabase.AsyncCommitTransactionOnce(G::Build(plans[4]));
    auto b=CharacterDatabase.AsyncCommitTransactionOnce(G::Build(plans[5]));
    bool const ackA=a.m_future.get();
    bool const ackB=b.m_future.get();
    std::printf("GENERATED_CONCURRENT_ACK 66=%d 67=%d\n",int(ackA),int(ackB));
    assert(ackA || ackB);
    auto idA=G::ReadBoundAttempt(plans[4],ackA);
    auto idB=G::ReadBoundAttempt(plans[5],ackB);
    assert(bool(idA)==ackA && bool(idB)==ackB);
    if (idA) assert(*idA!=*first && *idA!=*second);
    if (idB) assert(*idB!=*first && *idB!=*second);
    if (idA && idB) assert(*idA!=*idB);
    for (unsigned i=4;i<6;++i)
    {
        auto const& p=plans[i];
        assert(!G::ReadBoundAttempt(p,false));
        if (i==4?ackA:ackB) continue;
        assert(!G::ReadBoundAttempt(p,true));
        assert(Predicate(Acore::StringFormat(
            "NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})"
            " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={})"
            " AND {}",p.fence.key.guid,p.fence.key.guid,ManagedCharacterAdmissionSql::Current(p.fence))));
    }
    std::puts("PASS concurrent generated reservation exact per-owner effects or unchanged rollback; no retries; external deadlock diagnosis required for negative ack");
}

static void GeneratedRepairCoordinatorCases()
{
    using G=GeneratedRepairReservationFixtureSql;
    C c(97505);
    for (uint32 guid=68;guid<=69;++guid)
    {
        uint32 account=guid-35;
        uint64 operation=guid+6000;
        DurableClaimKey key{guid,account,guid==68?"F1111111111111111111111111111111":"F2222222222222222222222222222222"};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        auto f=c.BeginGeneratedRepairFixture(key,operation,attached,true);
        assert(f && f->revision==1);
        ManagedRepairFixture p{*f,0,999,20,guid+860,1234,1000,250,0,100,15};
        assert(G::Valid(p));
        assert(!c.ReadGeneratedRepairAttemptHeld(p,operation,attached));
        assert(!c.SubmitGeneratedRepairFixture(p,operation+1,attached));
        assert(!c.SubmitGeneratedRepairFixture(p,operation,other));
        auto legacy=p; legacy.attempt=operation;
        assert(!c.SubmitRepairFixture(legacy,attached));
        assert(!c.SubmitGeneratedRepairFixture(legacy,operation,attached));
        assert(c.SubmitGeneratedRepairFixture(p,operation,attached));
        Wait(c,guid,guid==68?C::State::GeneratedRepairReservedHeld:C::State::Blocked);
        auto id=c.ReadGeneratedRepairAttemptHeld(p,operation,attached);
        if (guid==68)
        {
            assert(id && *id!=operation);
            assert(G::ReadBoundAttempt(p,true)==id); // independently observe durable binding
            assert(!c.ReadGeneratedRepairAttemptHeld(p,operation+1,attached));
            assert(!c.ReadGeneratedRepairAttemptHeld(p,operation,other));
            auto mismatch=p; ++mismatch.maximum;
            assert(!c.ReadGeneratedRepairAttemptHeld(mismatch,operation,attached));
            legacy.attempt=*id;
            assert(!c.DecideReservedRepairFixture(legacy,attached,true));
            assert(!c.ClaimRepairFixtureReconciliation(legacy,attached));
        }
        else
        {
            assert(!id && !G::ReadBoundAttempt(p,true));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={}) AND {}",
                guid,guid,ManagedCharacterAdmissionSql::Current(*f))));
        }
        assert(!c.SubmitGeneratedRepairFixture(p,operation,attached));
        assert(!c.BeginMoneySave(key,operation+2000,true));
        assert(!c.BeginPurchase(key,operation+3000));
        assert(!c.BeginRetirement(key,operation+4000,true));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
    }
    std::puts("PASS original coordinator operation binds generated durable attempt after async ack and exact readback; negative ack held; no effect or release");
}

static void FrozenRepairQuoteCases()
{
    using Q=FrozenRepairQuoteFixtureSql;
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    for (uint32 guid=70;guid<=73;++guid)
    {
        uint32 account=guid-35;
        DurableClaimKey key{guid,account,guid==70?"A1111111111111111111111111111112":
            guid==71?"A2222222222222222222222222222223":
            guid==72?"A3333333333333333333333333333334":"A4444444444444444444444444444445"};
        assert(commit(ManagedCharacterAdmissionSql::BuildClaim(key,true)));
        auto row=CharacterDatabase.Query("SELECT epoch FROM cosmic_character_owner_active WHERE guid={}",guid);
        assert(row && row->GetRowCount()==1);
        DurableCharacterFence f{key,row->Fetch()[0].Get<uint64>(),1};
        FrozenRepairQuoteFixture q{{f,0,999,20,guid+860,1234,1000,250,0,100,15},
            guid+7000,2,1,123,0,0,guid%2?3u:2u,1,guid%2?7u:0u,
            {4,5,6,7,8,9,10},{}};
        if (guid%2)
            q.overrides={{1,123,456,2,"Reviewed trainer"},{2,124,457,4,"Reviewed vendor"}};
        assert(Q::Valid(q));
        auto invalid=q; invalid.schema=1;
        assert(!Q::Valid(invalid));
        invalid=q; invalid.quarters[0]=21;
        assert(!Q::Valid(invalid));
        if (guid%2)
        {
            invalid=q; invalid.overrides[0].reason="unsafe'quote";
            assert(!Q::Valid(invalid));
            invalid=q; std::swap(invalid.overrides[0],invalid.overrides[1]);
            assert(!Q::Valid(invalid));
            invalid=q; invalid.overrides.push_back(invalid.overrides.back());
            assert(!Q::Valid(invalid));
        }
        assert(!Q::ReadBound(q,true));
        assert(!Q::ReadHistoricalOpenAttempt(q));
        bool const ack=commit(Q::Build(q));
        assert(ack==(guid<72));
        if (ack)
        {
            auto id=Q::ReadBound(q,ack);
            assert(id && !Q::ReadBound(q,false));
            assert(Q::ReadHistoricalOpenAttempt(q)==id);
            auto observed=Q::DecodeReservationObservation(CharacterDatabase.Query(Q::ReservationObservationQuery(q)));
            assert(observed && observed->historicalAttempt==*id && observed->liveQuoteVerified);
            assert(!commit(Q::Build(q)));
            assert(Q::ReadBound(q,true)==id);
            auto wrong=q; ++wrong.request;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.attachmentGeneration;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.npcEntry;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.map;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.instance;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.activatedAt;
            assert(!Q::ReadBound(wrong,true));
            wrong=q; ++wrong.quarters[0];
            assert(!Q::ReadBound(wrong,true));
            if (guid==71)
            {
                wrong=q; ++wrong.classificationRevision;
                assert(!Q::ReadBound(wrong,true));
                wrong=q; wrong.overrides[0].reason="Different trainer";
                assert(!Q::ReadBound(wrong,true));
                wrong=q; wrong.overrides.pop_back();
                assert(!Q::ReadBound(wrong,true));
            }
            // Simulate an external profile mutation on disposable data.
            // Same acknowledged attempt is no longer a valid quote.
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(Acore::StringFormat("UPDATE naxx_challenge_cost_profile SET repair_quarters=11 WHERE guid={}",guid));
            assert(commit(std::move(tx)));
            assert(!Q::ReadBound(q,true));
            assert(Q::ReadHistoricalOpenAttempt(q)==id); // historical identity survives live profile change
            observed=Q::DecodeReservationObservation(CharacterDatabase.Query(Q::ReservationObservationQuery(q)));
            assert(observed && observed->historicalAttempt==*id && !observed->liveQuoteVerified);
            wrong=q; ++wrong.request;
            assert(!Q::ReadHistoricalOpenAttempt(wrong));
            assert(!Q::DecodeReservationObservation(CharacterDatabase.Query(Q::ReservationObservationQuery(wrong))));
            wrong=q; ++wrong.attachmentGeneration;
            assert(!Q::ReadHistoricalOpenAttempt(wrong));
            wrong=q; ++wrong.preimage.fence.revision;
            assert(!Q::ReadHistoricalOpenAttempt(wrong));
            wrong=q; wrong.quarters[6]=11;
            assert(!Q::ReadBound(wrong,true)); // new live profile differs from frozen bytes
            assert(!Q::ReadHistoricalOpenAttempt(wrong));
            assert(Predicate(Acore::StringFormat(
                "EXISTS (SELECT 1 FROM repair_fixture_quote WHERE attempt_id={}) AND EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE attempt_id={} AND resolution=0)",*id,*id)));
        }
        else
        {
            assert(!Q::ReadBound(q,true));
            assert(!Q::ReadHistoricalOpenAttempt(q));
            assert(!Q::DecodeReservationObservation(CharacterDatabase.Query(Q::ReservationObservationQuery(q))));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={}) AND {}",
                guid,guid,ManagedCharacterAdmissionSql::Current(f))));
        }
    }
    std::puts("PASS historical open attempt identity survives stale profile without authorizing a live quote");
    std::puts("PASS frozen exact schema2/schema3 pricing and request binding, stale profile rollback and changed live profile refusal; original holds retained");
}

static void FrozenRepairCoordinatorCases()
{
    using Q=FrozenRepairQuoteFixtureSql;
    C c(97506);
    for (uint32 guid=74;guid<=76;++guid)
    {
        uint32 account=guid-35;
        uint64 operation=guid+8000;
        DurableClaimKey key{guid,account,guid==74?"B1111111111111111111111111111112":
            guid==75?"B2222222222222222222222222222223":"B3333333333333333333333333333334"};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        auto f=c.BeginFrozenRepairFixture(key,operation,attached,true);
        assert(f && f->revision==1);
        FrozenRepairQuoteFixture q{{*f,0,999,20,guid+860,1234,1000,250,0,100,15},
            operation+100,attached.generation,1,123,0,0,guid==74?2u:3u,1,guid==74?0u:7u,
            {4,5,6,7,8,9,10},{}};
        if (guid!=74)
            q.overrides={{1,123,456,2,"Reviewed trainer"},{2,124,457,4,"Reviewed vendor"}};
        assert(Q::Valid(q));
        assert(!c.ReadFrozenRepairAttemptHeld(q,operation,attached));
        assert(!c.SubmitGeneratedRepairFixture(q.preimage,operation,attached));
        assert(!c.SubmitFrozenRepairFixture(q,operation+1,attached));
        assert(!c.SubmitFrozenRepairFixture(q,operation,other));
        auto wrong=q; ++wrong.attachmentGeneration;
        assert(!c.SubmitFrozenRepairFixture(wrong,operation,attached));
        assert(c.SubmitFrozenRepairFixture(q,operation,attached));
        Wait(c,guid,guid==76?C::State::Blocked:C::State::FrozenRepairReservedHeld);
        auto id=c.ReadFrozenRepairAttemptHeld(q,operation,attached);
        if (guid!=76)
        {
            assert(id && *id!=operation && Q::ReadBound(q,true)==id);
            assert(!c.ReadGeneratedRepairAttemptHeld(q.preimage,operation,attached));
            assert(!c.ReadFrozenRepairAttemptHeld(q,operation+1,attached));
            assert(!c.ReadFrozenRepairAttemptHeld(q,operation,other));
            wrong=q; ++wrong.request;
            assert(!c.ReadFrozenRepairAttemptHeld(wrong,operation,attached));
            wrong=q; ++wrong.quarters[0];
            assert(!c.ReadFrozenRepairAttemptHeld(wrong,operation,attached));
            wrong=q; ++wrong.map;
            assert(!c.ReadFrozenRepairAttemptHeld(wrong,operation,attached));
            if (guid==75)
            {
                wrong=q; wrong.overrides[0].reason="Different trainer";
                assert(!c.ReadFrozenRepairAttemptHeld(wrong,operation,attached));
            }
            auto legacy=q.preimage; legacy.attempt=*id;
            assert(!c.DecideReservedRepairFixture(legacy,attached,true));
            assert(!c.ClaimRepairFixtureReconciliation(legacy,attached));
            if (guid==74)
            {
                // Existing runner invokes --frozen-coordinator. Keep the
                // original reservation and all external snapshot expectations.
                assert(!c.InterruptFrozenRepairFixture(*f,operation+1,attached));
                assert(!c.InterruptFrozenRepairFixture(*f,operation,other));
                assert(c.InterruptFrozenRepairFixture(*f,operation,attached)==
                    RepairPublicationInterruption::Boundary::AfterReservationClaim);
                auto idle=WaitPoolIdleObservation();
                assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
                assert(c.Status(guid)==C::State::Blocked);
                assert(WaitPoolIdleObservation()==idle);
                assert(Q::ReadBound(q,true)==id);
                assert(c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation,attached)==id);
                assert(!c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation,other));
                assert(!c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation+1,attached));
                auto wrongObservation=q; ++wrongObservation.request;
                assert(!c.ReadObservedBlockedFrozenRepairAttemptFixture(wrongObservation,operation,attached));
                assert(!c.ReadFrozenRepairAttemptHeld(q,operation,attached));
                assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
                assert(Predicate(S::ExactImage(legacy,false)+" AND "+
                    ManagedCharacterAdmissionSql::Current(*f)+Acore::StringFormat(
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",*id)));
                std::puts("PASS interrupted original debit claim refused before publication with exact held reservation");
            }
        }
        else
        {
            assert(!id && !Q::ReadBound(q,true));
            assert(!c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation,attached));
            assert(Predicate(Acore::StringFormat(
                "NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={}) AND {}",
                guid,guid,ManagedCharacterAdmissionSql::Current(*f))));
        }
        assert(!c.SubmitFrozenRepairFixture(q,operation,attached));
        assert(!c.BeginMoneySave(key,operation+2000,true));
        assert(!c.BeginPurchase(key,operation+3000));
        assert(!c.BeginRetirement(key,operation+4000,true));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
    }
    std::puts("PASS same coordinator lane exact frozen quote and generated identity, downgrade/mismatch refused, stale profile held, no effect or release");
}

// Hosted-only deterministic contention: the sole synchronous connection
// owns a named gate; the first async worker owns the journal row and waits
// in the fixture trigger; the second worker must demonstrably wait on it.
static void WaitJournalLockPredicate(std::string const& sql)
{
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(4);
    do
    {
        if (Predicate(sql)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now()<end);
    std::fprintf(stderr,"expected journal row-lock observation did not arrive\n");
    std::abort();
}
static void ArmJournalRaceGate()
{
    assert(Predicate("GET_LOCK('cosmic_fixture_terminal_race_gate',0)=1"));
}
static void ReleaseJournalRaceGate()
{
    assert(Predicate("RELEASE_LOCK('cosmic_fixture_terminal_race_gate')=1"));
}
static void WaitJournalExclusiveLock(uint64 id)
{
    WaitJournalLockPredicate(Acore::StringFormat(
        "EXISTS (SELECT 1 FROM performance_schema.data_locks l"
        " WHERE l.OBJECT_SCHEMA='cosmic_repair_native_proof'"
        " AND l.OBJECT_NAME='naxx_challenge_payment_attempt' AND l.INDEX_NAME='PRIMARY'"
        " AND l.LOCK_TYPE='RECORD' AND l.LOCK_STATUS='GRANTED'"
        " AND l.LOCK_MODE LIKE 'X%' AND l.LOCK_DATA='{}')",id));
}
static void WaitJournalContender(uint64 id)
{
    WaitJournalLockPredicate(Acore::StringFormat(
        "EXISTS (SELECT 1 FROM performance_schema.data_lock_waits w"
        " JOIN performance_schema.data_locks b ON b.ENGINE=w.ENGINE"
        " AND b.ENGINE_LOCK_ID=w.BLOCKING_ENGINE_LOCK_ID"
        " JOIN performance_schema.data_locks r ON r.ENGINE=w.ENGINE"
        " AND r.ENGINE_LOCK_ID=w.REQUESTING_ENGINE_LOCK_ID"
        " WHERE b.OBJECT_SCHEMA='cosmic_repair_native_proof'"
        " AND b.OBJECT_NAME='naxx_challenge_payment_attempt' AND b.INDEX_NAME='PRIMARY'"
        " AND b.LOCK_DATA='{}' AND b.LOCK_STATUS='GRANTED' AND b.LOCK_MODE LIKE 'X%'"
        " AND r.LOCK_STATUS='WAITING' AND r.THREAD_ID<>b.THREAD_ID)",id));
}

static void FrozenRepairEffectCases(bool evidenceFailure=false,bool terminal=false,bool gmOrdering=false,bool race=false)
{
    using Q=FrozenRepairQuoteFixtureSql;
    C c(97507);
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    // Synthetic reviewed outcome only: Challenge has no released GM mutation
    // command. This exercises the proposed exact open-journal CAS boundary.
    auto humanTransaction=[&](FrozenRepairQuoteFixture const& q,uint64 id)
    {
        auto const& p=q.preimage;
        auto tx=CharacterDatabase.BeginTransaction();
        tx->Append(Acore::StringFormat(
            "UPDATE naxx_challenge_payment_attempt SET resolution=2,resolved_at={},reviewer_guid=9999,review_note='fixture reviewed applied'"
            " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={} AND offer_id=0 AND quantity=1"
            " AND copper={} AND balance_before={} AND prepared_at={} AND resolution=0 AND open_guid={}"
            " AND resolved_at IS NULL AND reviewer_guid IS NULL AND review_note IS NULL",
            p.prepared+2,id,p.fence.key.guid,p.npc,p.cost,p.beforeMoney,p.prepared,p.fence.key.guid));
        return tx;
    };
    auto humanResolve=[&](FrozenRepairQuoteFixture const& q,uint64 id)
    { return commit(humanTransaction(q,id)); };
    uint64 firstId=0;
    for (uint32 guid=77;guid<=81;++guid)
    {
        uint32 account=guid-35;
        uint64 operation=guid+9000;
        DurableClaimKey key{guid,account,guid==77?"C1111111111111111111111111111112":
            guid==78?"C2222222222222222222222222222223":
            guid==79?"C3333333333333333333333333333334":guid==80?"C4444444444444444444444444444445":"C5555555555555555555555555555556"};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        if (gmOrdering && guid==77)
        {
            uint64 const cancelOperation=operation+10000;
            auto original=c.BeginFrozenRepairFixture(key,cancelOperation,attached,true);
            assert(original && original->revision==1);
            FrozenRepairQuoteFixture cancelled{{*original,0,999,20,guid+860,1234,1000,250,0,100,15},
                cancelOperation+100,attached.generation,1,123,0,0,2,1,0,{4,5,6,7,8,9,10},{}};
            assert(!c.MatchesUnpublishedFrozenRepairCancellationReady(cancelled,cancelOperation,attached));
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,attached,true));
            assert(!c.BeginUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation+1,attached));
            assert(!c.BeginUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,other));
            assert(!c.InterruptFrozenRepairFixture(*original,cancelOperation+1,attached));
            assert(!c.InterruptFrozenRepairFixture(*original,cancelOperation,other));
            assert(c.InterruptFrozenRepairFixture(*original,cancelOperation,attached)==
                RepairPublicationInterruption::Boundary::BeforeReservationClaim);
            auto idle=WaitPoolIdleObservation();
            assert(c.BeginUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,attached));
            assert(!c.SubmitFrozenRepairFixture(cancelled,cancelOperation,attached));
            assert(!c.BeginUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,attached));
            assert(!c.BeginMoneySave(key,cancelOperation+1,true));
            Wait(c,guid,C::State::FrozenRepairUnpublishedReady);
            assert(WaitPoolIdleObservation()==idle+1);
            auto wrong=cancelled; ++wrong.request;
            assert(c.MatchesUnpublishedFrozenRepairCancellationReady(cancelled,cancelOperation,attached));
            assert(!c.MatchesUnpublishedFrozenRepairCancellationReady(wrong,cancelOperation,attached));
            assert(!c.MatchesUnpublishedFrozenRepairCancellationReady(cancelled,cancelOperation,other));
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(wrong,cancelOperation,attached,true));
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,other,true));
            assert(c.ConfirmUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,attached,true));
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(cancelled,cancelOperation,attached,true));
            assert(!c.SubmitFrozenRepairFixture(cancelled,cancelOperation,attached));
            auto unchanged=c.ReadAttachedFence(guid,account,attached);
            assert(unchanged && unchanged->epoch==original->epoch && unchanged->revision==original->revision);
            assert(Predicate(S::ExactImage(cancelled.preimage,false)+" AND "+
                ManagedCharacterAdmissionSql::Current(*original)+" AND "+
                ManagedCharacterAdmissionSql::ClearSharedChallengeHold(guid)));
            std::puts("PASS never-submitted repair preparation cancellation after fresh proof; unchanged revision, no debit, successor admitted");
        }
        auto f=c.BeginFrozenRepairFixture(key,operation,attached,true);
        assert(f && f->revision==1);
        FrozenRepairQuoteFixture q{{*f,0,999,20,guid+860,1234,1000,250,0,100,15},
            operation+100,attached.generation,1,123,0,0,2,1,0,
            {4,5,6,7,8,9,10},{}};
        assert(!c.DecideFrozenRepairFixture(q,operation,operation,attached,true));
        if (gmOrdering && guid==77)
        {
            auto idle=WaitPoolIdleObservation();
            assert(c.SubmitFrozenRepairFixture(q,operation,attached,idle));
            Wait(c,guid,C::State::FrozenRepairReservedHeld);
            assert(WaitPoolIdleObservation()==idle+2);
            std::puts("PASS guarded reservation publication and generated identity proof use exactly two publications");
        }
        else
        {
            assert(c.SubmitFrozenRepairFixture(q,operation,attached));
            Wait(c,guid,C::State::FrozenRepairReservedHeld);
        }
        auto id=c.ReadFrozenRepairAttemptHeld(q,operation,attached);
        assert(id && *id!=operation && Q::ReadBound(q,true)==id);
        assert(!c.BeginUnpublishedFrozenRepairCancellationFixture(q,operation,attached));
        assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(q,operation,attached,true));
        assert(!c.DecideFrozenRepairFixture(q,operation+1,*id,attached,true));
        assert(!c.DecideFrozenRepairFixture(q,operation,operation,attached,true));
        assert(!c.DecideFrozenRepairFixture(q,operation,*id,other,true));
        auto wrong=q; ++wrong.request;
        assert(!c.DecideFrozenRepairFixture(wrong,operation,*id,attached,true));
        wrong=q; ++wrong.quarters[0];
        assert(!c.DecideFrozenRepairFixture(wrong,operation,*id,attached,true));
        if (firstId) assert(!c.DecideFrozenRepairFixture(q,operation,firstId,attached,true));
        auto legacy=q.preimage; legacy.attempt=*id;
        assert(!c.DecideReservedRepairFixture(legacy,attached,true));
        assert(!c.MatchesFrozenRepairEffectHeld(q,operation,*id,attached));
        if (guid==78)
        {
            if (gmOrdering)
            {
                auto idle=WaitPoolIdleObservation();
                assert(Predicate("1=1")); // deliberately invalidates prior observation
                auto after=WaitPoolIdleObservation();
                assert(after==idle+1);
                assert(c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
                Wait(c,guid,C::State::Blocked);
                assert(WaitPoolIdleObservation()==after);
                assert(Predicate(S::ExactImage(legacy,false)+" AND "+
                    ManagedCharacterAdmissionSql::Current(*f)+Acore::StringFormat(
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",*id)));
                std::puts("PASS stale guarded debit refused before publication, exact original reservation and preimage retained");
            }
            else if (terminal)
            {
                assert(!c.InterruptFrozenRepairFixture(*f,operation,other));
                assert(!c.InterruptFrozenRepairFixture(*f,operation+1,attached));
                assert(c.InterruptFrozenRepairFixture(*f,operation,attached)==
                    RepairPublicationInterruption::Boundary::AfterReservationClaim);
                auto idle=WaitPoolIdleObservation();
                assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
                assert(WaitPoolIdleObservation()==idle);
                assert(Predicate(S::ExactImage(legacy,false)+" AND "+
                    ManagedCharacterAdmissionSql::Current(*f)+Acore::StringFormat(
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",*id)));
                std::puts("PASS interrupted original debit claim refused without queue publication or receipt");
            }
            else
                assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,false));
            assert(c.Status(guid)==C::State::Blocked);
            assert(Q::ReadBound(q,true)==id);
            assert(c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation,attached)==id);
        }
        else
        {
            if (guid==79)
            {
                auto tx=CharacterDatabase.BeginTransaction();
                tx->Append("UPDATE naxx_challenge_cost_profile SET repair_quarters=11 WHERE guid=79");
                assert(commit(std::move(tx)));
                assert(!Q::ReadBound(q,true));
            }
            if (gmOrdering && guid==77)
            {
                auto idle=WaitPoolIdleObservation();
                assert(c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
                Wait(c,guid,C::State::FrozenRepairEffectHeld);
                assert(WaitPoolIdleObservation()==idle+2);
                std::puts("PASS guarded debit publication and independent effect proof use exactly two publications");
            }
            else
                assert(c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
            assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
            Wait(c,guid,(guid==77 || guid==81)?C::State::FrozenRepairEffectHeld:C::State::Blocked);
            if (guid==77)
            {
                firstId=*id;
                assert(c.MatchesFrozenRepairEffectHeld(q,operation,*id,attached));
                assert(!c.BlockFrozenRepairEffectHeld(q,operation,*id,other));
                assert(!c.BlockFrozenRepairEffectHeld(q,operation+1,*id,attached));
                assert(Predicate(Q::EffectProof(q,*id)));
                assert(!Q::ReadBound(q,true));
                assert(Q::ReadHistoricalOpenAttempt(q)==id); // open does not mean unpaid
                auto observed=Q::DecodeReservationObservation(CharacterDatabase.Query(Q::ReservationObservationQuery(q)));
                assert(observed && observed->historicalAttempt==*id && !observed->liveQuoteVerified);
                assert(!c.MatchesFrozenRepairEffectHeld(q,operation,*id,other));
                assert(!c.MatchesFrozenRepairEffectHeld(q,operation+1,*id,attached));
                assert(!commit(Q::BuildEffect(q,*id)));
                assert(Predicate(Q::EffectProof(q,*id)));
                assert(!c.ClaimFrozenRepairReconciliation(q,operation,*id,other));
                assert(!c.ClaimFrozenRepairReconciliation(q,*id,*id,attached));
                assert(c.ClaimFrozenRepairReconciliation(q,operation,*id,attached));
                assert(!c.ClaimFrozenRepairReconciliation(q,operation,*id,attached));
                assert(c.MatchesFrozenRepairReconciliation(q,operation,*id,attached));
                assert(!c.FinishFrozenRepairReconciliationHeld(q,operation,*id,other,true));
                assert(c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                assert(c.Status(guid)==C::State::FrozenRepairReconciledHeld);
                assert(!c.ClaimFrozenRepairReconciliation(q,operation,*id,attached));
                assert(!c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                assert(Predicate(Q::EffectProof(q,*id)));
                std::puts("PASS canonical single-use reconciliation authority; original local operation and durable hold retained");
                assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,other));
                assert(!c.SubmitRepairEvidenceFixture(q,operation+1,*id,attached));
                assert(!c.SubmitRepairEvidenceFixture(q,operation,*id+1,attached));
                if (gmOrdering)
                {
                    auto idle=WaitPoolIdleObservation();
                    assert(!c.BlockFrozenRepairReconciledHeld(q,operation,*id,other));
                    assert(!c.BlockFrozenRepairReconciledHeld(q,operation+1,*id,attached));
                    assert(c.SubmitRepairEvidenceFixture(q,operation,*id,attached,idle));
                    assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,attached,idle));
                    Wait(c,guid,C::State::RepairEvidenceHeld);
                    assert(WaitPoolIdleObservation()==idle+2);
                    std::puts("PASS guarded reconciliation evidence publication and independent proof use exactly two publications");
                }
                else
                {
                    assert(c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    Wait(c,guid,C::State::RepairEvidenceHeld);
                }
                assert(Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                std::puts("PASS synthetic reconciliation evidence acknowledged and independently verified; retained hold");
                assert(c.MatchesRepairEvidenceHeld(q,operation,*id,attached));
                assert(!c.MatchesRepairEvidenceHeld(q,operation+1,*id,attached));
                assert(!c.MatchesRepairEvidenceHeld(q,operation,*id,other));
                assert(!c.BlockRepairEvidenceHeld(q,operation,*id,other));
                assert(!c.ReadRepairTerminalHeld(q,operation,*id,attached));
                if (terminal)
                {
                    uint64 const resolvedAt=q.preimage.prepared+1;
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id,other,resolvedAt));
                    assert(!c.SubmitRepairTerminalFixture(q,operation+1,*id,attached,resolvedAt));
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id+1,attached,resolvedAt));
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,0));
                    if (race)
                    {
                        ArmJournalRaceGate();
                        auto idle=WaitPoolIdleObservation();
                        assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt,idle));
                        WaitJournalExclusiveLock(*id);
                        auto human=CharacterDatabase.AsyncCommitTransactionOnce(humanTransaction(q,*id));
                        WaitJournalContender(*id);
                        ReleaseJournalRaceGate();
                        assert(human.m_future.get());
                        Wait(c,guid,C::State::RepairTerminalHeld);
                        std::puts("PASS machine-first simultaneous journal contention: observed exclusive row and distinct waiting worker, human CAS cannot replace machine");
                    }
                    else if (gmOrdering)
                    {
                        auto idle=WaitPoolIdleObservation();
                        assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt,idle));
                        assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt,idle));
                        Wait(c,guid,C::State::RepairTerminalHeld);
                        assert(WaitPoolIdleObservation()==idle+2);
                        std::puts("PASS guarded terminal settlement publication and independent proof use exactly two publications");
                    }
                    else
                    {
                        assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                        assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                        Wait(c,guid,C::State::RepairTerminalHeld);
                    }
                    assert(c.ReadRepairTerminalHeld(q,operation,*id,attached)==resolvedAt);
                    assert(!Q::ReadHistoricalOpenAttempt(q)); // terminal no longer open
                    assert(!c.ReadRepairTerminalHeld(q,operation+1,*id,attached));
                    assert(!c.ReadRepairTerminalHeld(q,operation,*id+1,attached));
                    assert(!c.ReadRepairTerminalHeld(q,operation,*id,other));
                    auto changedQuote=q; ++changedQuote.request;
                    assert(!c.ReadRepairTerminalHeld(changedQuote,operation,*id,attached));
                    assert(!c.MatchesRepairEvidenceHeld(q,operation,*id,attached));
                    assert(!c.BlockRepairEvidenceHeld(q,operation,*id,attached));
                    assert(!Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    assert(Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,resolvedAt)));
                    assert(!Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,resolvedAt+1)));
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                    std::puts("PASS terminal settlement exact readback and duplicate refusal; hold retained");
                    if (gmOrdering)
                    {
                        // The later human CAS executes successfully but cannot
                        // replace a committed machine outcome or its evidence.
                        assert(humanResolve(q,*id));
                        assert(Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,resolvedAt)));
                        std::puts("PASS machine-first outcome refuses later human CAS without changing terminal proof");
                    }
                }
            }
            else if (guid==81)
            {
                assert(Predicate(Q::EffectProof(q,*id)));
                assert(c.ClaimFrozenRepairReconciliation(q,operation,*id,attached));
                if (gmOrdering)
                {
                    assert(c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                    assert(c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    Wait(c,guid,C::State::RepairEvidenceHeld);
                    assert(Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    // Race branch keeps the human transaction uncommitted
                    // while the real coordinator's machine worker waits.
                    if (race)
                    {
                        ArmJournalRaceGate();
                        auto human=CharacterDatabase.AsyncCommitTransactionOnce(humanTransaction(q,*id));
                        WaitJournalExclusiveLock(*id);
                        assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,q.preimage.prepared+1));
                        WaitJournalContender(*id);
                        ReleaseJournalRaceGate();
                        assert(human.m_future.get());
                        Wait(c,guid,C::State::Blocked);
                        std::puts("PASS human-first simultaneous journal contention: observed exclusive row and distinct waiting worker, machine held without terminal reference");
                    }
                    else
                        assert(humanResolve(q,*id));
                    auto humanProof=Acore::StringFormat(
                        "EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt p"
                        " JOIN repair_fixture_reconciliation e ON e.attempt_id=p.attempt_id"
                        " JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id"
                        " JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision"
                        " WHERE p.attempt_id={} AND p.guid=81 AND p.resolution=2 AND p.open_guid IS NULL"
                        " AND p.resolved_at={} AND p.reviewer_guid=9999 AND p.review_note='fixture reviewed applied'"
                        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_terminal t WHERE t.attempt_id=p.attempt_id))",
                        *id,q.preimage.prepared+2);
                    assert(Predicate(humanProof));
                    assert(!Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    uint64 const resolvedAt=q.preimage.prepared+1;
                    if (!race)
                    {
                        assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                        Wait(c,guid,C::State::Blocked);
                    }
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                    assert(Predicate(humanProof));
                    assert(!Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,resolvedAt)));
                    std::puts("PASS human-first outcome retained; machine write refused, original evidence and owner hold retained");
                }
                else if (terminal)
                {
                    // This fixture deliberately fails the journal UPDATE after the
                    // terminal evidence INSERT. Preserve the original paid effect,
                    // independently verified reconciliation, and open journal.
                    assert(c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                    assert(c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    Wait(c,guid,C::State::RepairEvidenceHeld);
                    assert(Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    uint64 const resolvedAt=q.preimage.prepared+1;
                    assert(c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                    Wait(c,guid,C::State::Blocked);
                    assert(!c.SubmitRepairTerminalFixture(q,operation,*id,attached,resolvedAt));
                    assert(Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    assert(!Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,resolvedAt)));
                    assert(Predicate(Acore::StringFormat(
                        "NOT EXISTS (SELECT 1 FROM repair_fixture_terminal WHERE attempt_id={})",*id)));
                    std::puts("PASS injected terminal journal failure rolls back terminal reference, retains effect/evidence/open journal and refuses retry");
                }
                else if (evidenceFailure)
                {
                    assert(c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                    assert(c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    Wait(c,guid,C::State::Blocked);
                    assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                    assert(Predicate(Q::EffectProof(q,*id)));
                    assert(!Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                    std::puts("PASS injected evidence failure retains original effect and blocks repeat");
                }
                else
                {
                assert(!c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,false));
                assert(c.Status(guid)==C::State::Blocked);
                assert(!c.ClaimFrozenRepairReconciliation(q,operation,*id,attached));
                assert(!c.FinishFrozenRepairReconciliationHeld(q,operation,*id,attached,true));
                assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
                assert(Predicate(Q::EffectProof(q,*id)));
                std::puts("PASS failed local reconciliation retains committed effect and blocks repeat");
                assert(!c.SubmitRepairEvidenceFixture(q,operation,*id,attached));
                assert(!Predicate(RepairReconciliationEvidenceFixtureSql::Proof(q,*id)));
                }
            }
            else
            {
                assert(!c.MatchesFrozenRepairEffectHeld(q,operation,*id,attached));
                assert(Predicate(S::Intent(legacy)+" AND "+S::ExactImage(legacy,false)+" AND "+
                    ManagedCharacterAdmissionSql::Current(*f)+Acore::StringFormat(
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",*id)));
                if (guid==80) assert(Q::ReadBound(q,true)==id);
            }
        }
        assert(!c.ClaimRepairFixtureReconciliation(legacy,attached));
        assert(!c.BeginMoneySave(key,operation+2000,true));
        assert(!c.BeginPurchase(key,operation+3000));
        assert(!c.BeginRetirement(key,operation+4000,true));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
        if (gmOrdering && guid==77)
        {
            auto const& p=q.preimage;
            RepairProducerPreimageSql::Image local{p.fence,p.item,p.entry,p.maximum,p.slot};
            assert(!c.ConfirmRepairTerminalReleaseFixture(q,operation,*id,attached,local,750,true));
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation,*id,other));
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation+1,*id,attached));
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation,*id+1,attached));
            assert(c.BeginRepairTerminalReleaseFixture(q,operation,*id,attached));
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation,*id,attached));
            assert(!c.ConfirmRepairTerminalReleaseFixture(q,operation,*id,attached,local,750,true));
            Wait(c,guid,C::State::RepairTerminalReleaseReady);
            assert(!c.ConfirmRepairTerminalReleaseFixture(q,operation,*id,other,local,750,true));
            assert(!c.ConfirmRepairTerminalReleaseFixture(q,operation+1,*id,attached,local,750,true));
            assert(!c.BeginMoneySave(key,operation+5000,true));
            assert(c.ConfirmRepairTerminalReleaseFixture(q,operation,*id,attached,local,750,true));
            assert(!c.ConfirmRepairTerminalReleaseFixture(q,operation,*id,attached,local,750,true));
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation,*id,attached));
            assert(!c.MatchesAttachedFence(*f));
            auto next=c.ReadAttachedFence(guid,account,attached);
            assert(next && next->epoch==f->epoch && next->revision==f->revision+1);
            assert(Predicate(RepairTerminalSettlementFixtureSql::Proof(q,*id,p.prepared+1)));
            auto admitted=c.BeginMoneySave(key,operation+5000,true);
            assert(admitted && admitted->revision==next->revision);
            std::puts("PASS exact repair terminal release once, stale revision refused, next managed save admitted");
        }
        else if (gmOrdering && guid==81)
        {
            // Human resolution is not machine terminal evidence.
            assert(!c.BeginRepairTerminalReleaseFixture(q,operation,*id,attached));
            std::puts("PASS human settlement cannot release machine repair lane");
        }
    }
    std::puts("PASS canonical frozen effect same lane exact debit/durability/receipt, negative decision, stale profile and late failure rollback");
}

// Hosted-only negative recovery cases on three independent synthetic owners.
static void UnpublishedCancellationNegativeCases()
{
    C c(97510);
    for (uint32 guid=90;guid<=92;++guid)
    {
        uint32 const account=guid-35;
        uint64 const operation=guid+19000;
        DurableClaimKey key{guid,account,guid==90?"E1111111111111111111111111111112":
            guid==91?"E2222222222222222222222222222223":"E3333333333333333333333333333334"};
        ManagedSessionAttachment session{std::make_shared<ManagedSessionToken const>(),1};
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,session));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,session));
        ++session.generation;
        assert(c.ConfirmAttachment(key,true,true,session));
        auto fence=c.BeginFrozenRepairFixture(key,operation,session,true);
        assert(fence && fence->revision==1);
        FrozenRepairQuoteFixture q{{*fence,0,999,20,guid+861,1234,1000,250,30,100,15},
            operation+100,session.generation,1,123,0,0,2,1,0,{4,5,6,7,8,9,10},{}};
        auto drift=[&]()
        {
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(Acore::StringFormat("UPDATE item_instance SET durability=29 WHERE guid={} AND owner_guid={} AND durability=30",q.preimage.item,guid));
            assert(CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get());
        };
        if (guid==90) drift(); // before the independent readback
        auto idle=WaitPoolIdleObservation();
        assert(c.BeginUnpublishedFrozenRepairCancellationFixture(q,operation,session));
        if (guid==90)
        {
            Wait(c,guid,C::State::Blocked);
            assert(!c.MatchesUnpublishedFrozenRepairCancellationReady(q,operation,session));
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(q,operation,session,true));
            std::puts("PASS unpublished cancellation changed durable preimage refuses independent proof");
        }
        else
        {
            Wait(c,guid,C::State::FrozenRepairUnpublishedReady);
            assert(WaitPoolIdleObservation()==idle+1);
            bool changed=false;
            if (guid==92) drift(); // after successful readback, before final gate
            auto drained=WaitPoolIdleObservation();
            assert(drained==idle+(guid==92?2:1));
            auto gate=RepairReleasePoolFixtureAccess::Acquire(idle,changed);
            if (guid==92)
                assert(!gate.owns_lock() && changed);
            else
                assert(gate.owns_lock() && !changed);
            // Negative attestation even with valid SQL for owner91;
            // changed publication gate for owner92. Never release either.
            assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(q,operation,session,false));
            if (gate.owns_lock()) gate.unlock();
            assert(c.Status(guid)==C::State::Blocked);
            std::puts(guid==91?"PASS unpublished cancellation negative owner attestation retains hold":
                "PASS unpublished cancellation post-proof drift changes publication gate and retains hold");
        }
        assert(c.BlocksLegacyAdmission(account,guid));
        assert(!c.ReadAttachedFence(guid,account,session));
        assert(!c.BeginMoneySave(key,operation+1,true));
        assert(!c.BeginFrozenRepairFixture(key,operation+1,session,true));
        assert(!c.SubmitFrozenRepairFixture(q,operation,session));
        assert(!c.ConfirmUnpublishedFrozenRepairCancellationFixture(q,operation,session,true));
        assert(Predicate(ManagedCharacterAdmissionSql::Current(*fence)+Acore::StringFormat(
            " AND EXISTS (SELECT 1 FROM characters WHERE guid={} AND money=1000)"
            " AND EXISTS (SELECT 1 FROM item_instance WHERE guid={} AND durability={})"
            " AND NOT EXISTS (SELECT 1 FROM repair_fixture_intent WHERE guid={})"
            " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE guid={})"
            " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={})",
            guid,q.preimage.item,guid==91?30:29,guid,guid,guid)));
    }
    std::puts("PASS all negative unpublished cancellation cases retain original owner revision and no payment");
}

static void ProducerOwnerCases()
{
    namespace A=RepairAttribution;
    C c(97508);
    DurableClaimKey a{82,47,"D1111111111111111111111111111112"};
    DurableClaimKey b{83,48,"D2222222222222222222222222222223"};
    ManagedSessionAttachment sa{std::make_shared<ManagedSessionToken const>(),1};
    ManagedSessionAttachment sb{std::make_shared<ManagedSessionToken const>(),1};
    assert(c.BeginAdmission(a,1082,Holder(82),true,sa));
    Wait(c,82,C::State::Ready);
    assert(c.TakeReadySnapshot(a,sa));
    ++sa.generation;
    assert(c.ConfirmAttachment(a,true,true,sa));
    assert(c.BeginAdmission(b,1083,Holder(83),true,sb));
    Wait(c,83,C::State::Ready);
    assert(c.TakeReadySnapshot(b,sb));
    ++sb.generation;
    assert(c.ConfirmAttachment(b,true,true,sb));
    auto fa=c.ReadAttachedFence(82,47,sa), fb=c.ReadAttachedFence(83,48,sb);
    assert(fa && fb);
    using P=RepairProducerPreimageSql;
    P::Image image{*fa,942,1234,30,15};
    assert(Predicate(P::Predicate(image)));
    auto wrongImage=image; wrongImage.owner=*fb;
    assert(!Predicate(P::Predicate(wrongImage)));
    wrongImage=image; ++wrongImage.slot;
    assert(!Predicate(P::Predicate(wrongImage)));
    wrongImage=image; ++wrongImage.durability;
    assert(!Predicate(P::Predicate(wrongImage)));
    wrongImage=image; ++wrongImage.entry;
    assert(!Predicate(P::Predicate(wrongImage)));
    wrongImage=image; ++wrongImage.owner.revision;
    assert(!Predicate(P::Predicate(wrongImage)));
    wrongImage=image; wrongImage.owner.key.token=b.token;
    assert(!Predicate(P::Predicate(wrongImage)));
    std::puts("PASS equipped producer preimage exact durable owner, item, slot and durability");
    // Each negative fixture differs from a valid equipped image only by
    // an independently seeded conflicting membership record.
    for (uint32 item=943;item<=945;++item)
    {
        P::Image conflict{*fa,item,1234,30,static_cast<uint8>(item-931)};
        assert(Predicate(ManagedCharacterAdmissionSql::Current(*fa)));
        assert(Predicate(Acore::StringFormat(
            "EXISTS (SELECT 1 FROM item_instance i JOIN character_inventory v ON v.item=i.guid WHERE i.guid={} AND i.itemEntry=1234 AND i.owner_guid=82 AND i.durability=30 AND v.guid=82 AND v.bag=0 AND v.slot={})",
            item,static_cast<unsigned>(conflict.slot))));
        assert(!Predicate(P::Predicate(conflict)));
    }
    assert(Predicate(P::Predicate(image)));
    std::puts("PASS conflicting mail, auction and guild membership refused; clean equipped item remains valid");
    A::Owner oa{82,47,fa->epoch,fa->revision}, ob{83,48,fb->epoch,fb->revision};
    A::Mutation transfer{A::Kind::TransferOwned,{942},oa,ob};
    A::Mutation update{A::Kind::UpdateOwned,{942},oa,oa};
    assert(c.MatchesRepairProducerOwners({transfer},{{*fa,sa},{*fb,sb}}));
    assert(!c.MatchesRepairProducerOwners({transfer},{{*fa,sa}}));
    assert(!c.MatchesRepairProducerOwners({transfer},{{*fa,sb},{*fb,sb}}));
    auto stale=*fb; ++stale.revision;
    assert(!c.MatchesRepairProducerOwners({transfer},{{*fa,sa},{stale,sb}}));
    auto wrong=*fb; wrong.key.token=a.token;
    assert(!c.MatchesRepairProducerOwners({transfer},{{*fa,sa},{wrong,sb}}));
    assert(!c.BeginRepairProducerPreparationFixture({transfer},{{*fa,sa}},9084,true));
    assert(!c.BeginRepairProducerPreparationFixture({transfer},{{*fa,sa},{*fb,sb}},9084,false));
    assert(!c.BeginRepairProducerPreparationFixture({update},{{*fa,sa},{*fb,sb}},9084,true));
    assert(c.BeginFrozenRepairFixture(b,9083,sb,true));
    assert(!c.BeginRepairProducerPreparationFixture({transfer},{{*fa,sa},{*fb,sb}},9084,true));
    assert(c.MatchesAttachedFence(*fa)); // failed group never partially holds A
    assert(!c.MatchesRepairProducerOwners({transfer},{{*fa,sa},{*fb,sb}}));
    assert(c.MatchesRepairProducerOwners({update},{{*fa,sa}}));
    assert(c.BeginFrozenRepairFixture(a,9082,sa,true));
    assert(!c.MatchesRepairProducerOwners({update},{{*fa,sa}}));
    assert(c.BlocksLegacyAdmission(47,82) && c.BlocksLegacyAdmission(48,83));
    std::puts("PASS attached producer owner observation; missing/stale/wrong-session/held owners refused; no publication");
    DurableClaimKey d{84,49,"D3333333333333333333333333333334"};
    DurableClaimKey e{85,50,"D4444444444444444444444444444445"};
    ManagedSessionAttachment sd{std::make_shared<ManagedSessionToken const>(),1};
    ManagedSessionAttachment se{std::make_shared<ManagedSessionToken const>(),1};
    assert(c.BeginAdmission(d,1084,Holder(84),true,sd));
    Wait(c,84,C::State::Ready);
    assert(c.TakeReadySnapshot(d,sd)); ++sd.generation;
    assert(c.ConfirmAttachment(d,true,true,sd));
    assert(c.BeginAdmission(e,1085,Holder(85),true,se));
    Wait(c,85,C::State::Ready);
    assert(c.TakeReadySnapshot(e,se)); ++se.generation;
    assert(c.ConfirmAttachment(e,true,true,se));
    auto fd=c.ReadAttachedFence(84,49,sd), fe=c.ReadAttachedFence(85,50,se);
    assert(fd && fe);
    A::Owner od{84,49,fd->epoch,fd->revision}, oe{85,50,fe->epoch,fe->revision};
    A::Mutation group{A::Kind::TransferOwned,{946},od,oe};
    assert(c.BeginRepairProducerPreparationFixture({group},{{*fe,se},{*fd,sd}},9085,true));
    assert(c.Status(84)==C::State::RepairProducerPreparing && c.Status(85)==C::State::RepairProducerPreparing);
    assert(c.Leases().HasOrdinarySaveHold({84,49,fd->epoch},fd->revision,9085));
    assert(c.Leases().HasOrdinarySaveHold({85,50,fe->epoch},fe->revision,9085));
    assert(!c.BeginMoneySave(d,9086) && !c.BeginMoneySave(e,9087));
    assert(!c.BeginFrozenRepairFixture(d,9088,sd,true) && !c.BeginFrozenRepairFixture(e,9089,se,true));
    assert(!c.BeginPurchase(d,9090) && !c.BeginPurchase(e,9091));
    assert(!c.BeginRepairProducerPreparationFixture({group},{{*fd,sd},{*fe,se}},9092,true));
    assert(c.BlocksLegacyAdmission(49,84) && c.BlocksLegacyAdmission(50,85));
    assert(c.Pump());
    assert(c.Status(84)==C::State::RepairProducerPreparing && c.Status(85)==C::State::RepairProducerPreparing);
    std::puts("PASS all-owner producer reservation blocks overlapping repair, ordinary save and purchase; no partial hold or publication");
    using U=RepairProducerUpdateFixtureSql;
    for (uint32 guid=86;guid<=89;++guid)
    {
        DurableClaimKey key{guid,guid-35,guid==86?"D5555555555555555555555555555556":guid==87?"D6666666666666666666666666666667":guid==88?"D7777777777777777777777777777778":"D8888888888888888888888888888889"};
        ManagedSessionAttachment session{std::make_shared<ManagedSessionToken const>(),1};
        assert(c.BeginAdmission(key,guid+1100,Holder(guid),true,session));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,session)); ++session.generation;
        assert(c.ConfirmAttachment(key,true,true,session));
        auto fence=c.ReadAttachedFence(guid,guid-35,session);
        assert(fence);
        RepairProducerUpdateFixture plan{{*fence,guid+861,1234,static_cast<uint16>(guid==87?31:30),15},guid+9200,20};
        auto invalid=plan; invalid.after=40;
        assert(!c.BeginRepairProducerUpdateFixture(invalid,session,true));
        assert(c.BeginRepairProducerUpdateFixture(plan,session,true));
        auto altered=plan; ++altered.after;
        assert(!c.SubmitRepairProducerUpdateFixture(altered,session));
        assert(!c.SubmitRepairProducerUpdateFixture(plan,sa));
        assert(c.SubmitRepairProducerUpdateFixture(plan,session));
        if (guid==86 || guid==89)
        {
            Wait(c,guid,C::State::RepairProducerHeld);
            assert(Predicate(U::Proof(plan)));
            auto local=plan.before; local.durability=plan.after;
            assert(!c.ConfirmRepairProducerReleaseFixture(plan,session,local,true));
            assert(!c.BeginRepairProducerReleaseFixture(altered,session));
            assert(!c.BeginRepairProducerReleaseFixture(plan,sa));
            if (guid==89)
            {
                // Independent fixture-only writer violates the assumed
                // exclusion after the original verified delivery.
                auto tx=CharacterDatabase.BeginTransaction();
                tx->Append(Acore::StringFormat("UPDATE item_instance SET durability=19 WHERE guid={} AND durability=20",plan.before.item));
                assert(CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get());
                assert(!Predicate(U::Proof(plan)));
            }
            assert(c.BeginRepairProducerReleaseFixture(plan,session));
            assert(!c.BeginRepairProducerReleaseFixture(plan,session));
            assert(!c.ConfirmRepairProducerReleaseFixture(plan,session,local,true));
            if (guid==86)
            {
                Wait(c,guid,C::State::RepairProducerReleaseReady);
                assert(!c.ConfirmRepairProducerReleaseFixture(altered,session,local,true));
                assert(!c.ConfirmRepairProducerReleaseFixture(plan,sa,local,true));
                assert(!c.BeginMoneySave(key,9399));
                assert(c.ConfirmRepairProducerReleaseFixture(plan,session,local,true));
                assert(!c.ConfirmRepairProducerReleaseFixture(plan,session,local,true));
                assert(!c.BeginRepairProducerReleaseFixture(plan,session));
                assert(!c.MatchesAttachedFence(*fence));
                auto next=c.ReadAttachedFence(guid,guid-35,session);
                assert(next && next->epoch==fence->epoch && next->revision==fence->revision+1);
                auto admitted=c.BeginMoneySave(key,9399);
                assert(admitted && admitted->revision==next->revision);
                std::puts("PASS exact producer release once, old fence refused, next managed save admitted");
                continue;
            }
            auto end=std::chrono::steady_clock::now()+std::chrono::seconds(20);
            while (c.Status(guid)!=C::State::Blocked && std::chrono::steady_clock::now()<end)
            { assert(c.Pump()); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            assert(c.Status(guid)==C::State::Blocked);
            assert(!c.ConfirmRepairProducerReleaseFixture(plan,session,local,true));
            assert(c.Leases().HasOrdinarySaveHold({guid,guid-35,fence->epoch},fence->revision,plan.operation));
            std::puts("PASS fresh producer release readback detects independent changed durability, retains hold");
        }
        else
        {
            // Stale original image or injected late durability failure.
            auto end=std::chrono::steady_clock::now()+std::chrono::seconds(20);
            while (c.Status(guid)!=C::State::Blocked && std::chrono::steady_clock::now()<end)
            { assert(c.Pump()); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            assert(c.Status(guid)==C::State::Blocked);
            assert(!Predicate(U::Proof(plan)));
            assert(Predicate(ManagedCharacterAdmissionSql::Current(*fence)));
            assert(Predicate(Acore::StringFormat("NOT EXISTS (SELECT 1 FROM repair_producer_update_fixture WHERE operation_id={})",plan.operation)));
            assert(Predicate(Acore::StringFormat("EXISTS (SELECT 1 FROM item_instance WHERE guid={} AND durability=30)",plan.before.item)));
        }
        assert(!c.SubmitRepairProducerUpdateFixture(plan,session));
        assert(!c.BeginMoneySave(key,guid+9300));
        assert(c.BlocksLegacyAdmission(guid-35,guid));
    }
    std::puts("PASS typed producer damage update exact receipt, stale preimage and late rollback, retained owner holds");
}

// Separate future disposable mode. No existing runner invokes this path.
// Requires repair_no_debit_fence_fixture.sql and dedicated seed rows.
// Private builders exposed only inside this guarded disposable executable.
// These direct competing transactions do not confer coordinator authority.
namespace Acore::CharacterWriteOrdering
{
    struct RepairNoDebitFenceFixtureAccess
    {
        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 id,uint64 op)
        { return RepairNoDebitFenceFixtureSql::Build(q,id,op); }
    };
    struct RepairNoDebitTerminalFixtureAccess
    {
        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 id,uint64 op,uint64 at)
        { return RepairNoDebitTerminalFixtureSql::Build(q,id,op,at); }
    };
}

static void RepairNoDebitFenceCases()
{
    using Q=FrozenRepairQuoteFixtureSql;
    using F=RepairNoDebitFenceFixtureSql;
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    assert(Predicate("FIND_IN_SET('STRICT_ALL_TABLES',@@global.sql_mode)>0"
        " AND (SELECT COUNT(*) FROM characters WHERE guid BETWEEN 1201 AND 1206 AND money=1000 AND online=1)=6"
        " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid BETWEEN 1201 AND 1206)"
        " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid BETWEEN 1201 AND 1206)"
        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_no_debit_fence)"));
    C c(97519);
    for (uint32 guid=1201;guid<=1206;++guid)
    {
        uint32 account=guid+100;
        uint64 operation=guid+20000;
        DurableClaimKey key{guid,account,Acore::StringFormat("A000000000000000000000000000{}",guid)};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        ManagedSessionAttachment other{std::make_shared<ManagedSessionToken const>(),2};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(!c.MatchesRepairProfileOwner(guid,account,initial));
        assert(c.TakeReadySnapshot(key,initial));
        assert(!c.MatchesRepairProfileOwner(guid,account,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        assert(c.MatchesRepairProfileOwner(guid,account,attached));
        assert(!c.MatchesRepairProfileOwner(guid,account+1,attached));
        assert(!c.MatchesRepairProfileOwner(guid,account,initial));
        assert(!c.MatchesRepairProfileOwner(guid,account,other));
        auto f=c.BeginFrozenRepairFixture(key,operation,attached,true);
        assert(f && f->revision==1);
        assert(!c.MatchesRepairProfileOwner(guid,account,attached));
        FrozenRepairQuoteFixture q{{*f,0,999,20,guid+3000,1234,1000,250,0,100,15},
            operation+100,attached.generation,1,123,0,0,2,1,0,{4,5,6,7,8,9,10},{}};
        assert(Q::Valid(q));
        assert(c.SubmitFrozenRepairFixture(q,operation,attached));
        // Drain the real reservation SQL without pumping the coordinator.
        // It cannot start its proof read until Pump. Observe the durable
        // row before changing the live profile; the subsequent diagnostic
        // can only succeed after the original positive acknowledgement.
        WaitPoolIdleObservation();
        auto id=Q::ReadHistoricalOpenAttempt(q);
        assert(id && *id!=operation);
        if (guid==1201)
        {
            assert(c.Status(guid)==C::State::FrozenRepairReserving);
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append("UPDATE naxx_challenge_cost_profile SET repair_quarters=11 WHERE guid=1201");
            assert(commit(std::move(tx)));
            assert(!Q::ReadBound(q,true));
            Wait(c,guid,C::State::Blocked);
            assert(!c.MatchesRepairProfileOwner(guid,account,attached));
            assert(c.ReadObservedBlockedFrozenRepairAttemptFixture(q,operation,attached)==id);
            assert(!c.ReadFrozenRepairAttemptHeld(q,operation,attached));
            assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
        }
        else
        {
            Wait(c,guid,C::State::FrozenRepairReservedHeld);
            assert(c.MatchesRepairProfileOwner(guid,account,attached));
            assert(!c.MatchesRepairProfileOwner(guid,account+1,attached));
            assert(!c.MatchesRepairProfileOwner(guid,account,initial));
            assert(!c.MatchesRepairProfileOwner(guid,account,other));
            assert(c.ReadFrozenRepairAttemptHeld(q,operation,attached)==id);
        }
        auto p=q.preimage; p.attempt=*id;
        assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id,other,true));
        assert(!c.SubmitRepairNoDebitFenceFixture(q,operation+1,*id,attached,true));
        assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id+1,attached,true));
        assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id,attached,false));
        auto wrong=q; ++wrong.request;
        assert(!c.SubmitRepairNoDebitFenceFixture(wrong,operation,*id,attached,true));

        if (guid==1202)
        {
            assert(c.InterruptFrozenRepairFixture(*f,operation,attached)==
                RepairPublicationInterruption::Boundary::AfterReservationClaim);
            auto idle=WaitPoolIdleObservation();
            assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
            assert(c.Status(guid)==C::State::Blocked);
            assert(WaitPoolIdleObservation()==idle);
        }
        else if (guid==1203)
        {
            assert(c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
            Wait(c,guid,C::State::FrozenRepairEffectHeld);
            assert(Predicate(Q::EffectProof(q,*id)));
            assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id,attached,true));
            assert(!Predicate(F::Proof(q,*id,operation)));
            // Test actual SQL builder, not just refusal by coordinator state.
            assert(!commit(RepairNoDebitFenceFixtureAccess::Build(q,*id,operation)));
            assert(Predicate(Q::EffectProof(q,*id)));
        }
        else if (guid==1204)
        {
            // Deliberate unrelated persisted gold change in disposable data.
            // Even a caller asserting coverage cannot override SQL preimage.
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append("UPDATE characters SET money=999 WHERE guid=1204");
            assert(commit(std::move(tx)));
        }
        else if (guid==1205)
        {
            auto idle=WaitPoolIdleObservation();
            assert(Predicate("1=1")); // stale stamp, before any effect claim
            assert(c.DecideFrozenRepairFixture(q,operation,*id,attached,true,idle));
            Wait(c,guid,C::State::Blocked);
            // Existing dispatcher conservatively calls this missing ack.
            // No continuation, retry, or inference of no-debit authority.
            assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id,attached,true));
            assert(Predicate(S::ExactImage(p,false)+" AND "+ManagedCharacterAdmissionSql::Current(*f)));
        }

        if (guid==1201 || guid==1202 || guid==1204 || guid==1206)
        {
            auto idle=WaitPoolIdleObservation();
            assert(c.SubmitRepairNoDebitFenceFixture(q,operation,*id,attached,true,idle));
            Wait(c,guid,guid==1204?C::State::Blocked:C::State::RepairNoDebitFenceHeld);
            if (guid!=1204)
            {
                assert(WaitPoolIdleObservation()==idle+2);
                assert(c.MatchesRepairNoDebitFenceHeldFixture(q,operation,*id,attached));
                assert(!c.MatchesRepairNoDebitFenceHeldFixture(q,operation,*id,other));
                assert(!c.MatchesRepairNoDebitFenceHeldFixture(q,operation+1,*id,attached));
                assert(Predicate(F::Proof(q,*id,operation)));
                assert(!Predicate(F::Proof(q,*id,operation+1)));
                assert(!commit(Q::BuildEffect(q,*id)));
                assert(Predicate(F::Proof(q,*id,operation)));
                RepairProducerPreimageSql::Image local{*f,p.item,p.entry,p.durability,p.slot};
                assert(!c.BeginRepairNoDebitReconciliationFixture(q,operation,*id,other));
                assert(!c.ConfirmRepairNoDebitReconciliationFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                WaitPoolIdleObservation();
                assert(c.BeginRepairNoDebitReconciliationFixture(q,operation,*id,attached));
                assert(!c.BeginRepairNoDebitReconciliationFixture(q,operation,*id,attached));
                Wait(c,guid,C::State::RepairNoDebitReconciliationReady);
                WaitPoolIdleObservation(); // wait until proof task has drained
                assert(!c.ConfirmRepairNoDebitReconciliationFixture(q,operation,*id,other,local,p.beforeMoney,true));
                if (guid==1201 || guid==1206)
                {
                    assert(c.ConfirmRepairNoDebitReconciliationFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                    assert(c.MatchesRepairNoDebitReconciledHeldFixture(q,operation,*id,attached));
                    assert(!c.MatchesRepairNoDebitReconciledHeldFixture(q,operation,*id,other));
                    assert(!c.ConfirmRepairNoDebitReconciliationFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                    assert(!c.Leases().HasOrdinarySaveHold({guid,account,f->epoch},f->revision+1,operation));
                    assert(!c.Leases().MayAdmitOrdinaryWork({guid,account,f->epoch},f->revision+1));
                    assert(!c.ReadAttachedFence(guid,account,attached));
                    ++local.owner.revision;
                    auto resolvedAt=p.prepared+1;
                    assert(!c.SubmitRepairNoDebitTerminalFixture(q,operation,*id,other,resolvedAt,local,p.beforeMoney,true));
                    WaitPoolIdleObservation();
                    assert(c.SubmitRepairNoDebitTerminalFixture(q,operation,*id,attached,resolvedAt,local,p.beforeMoney,true));
                    Wait(c,guid,C::State::RepairNoDebitTerminalHeld);
                    assert(c.MatchesRepairNoDebitTerminalHeldFixture(q,operation,*id,attached));
                    assert(!c.MatchesRepairNoDebitTerminalHeldFixture(q,operation,*id,other));
                    assert(!c.SubmitRepairNoDebitTerminalFixture(q,operation,*id,attached,resolvedAt,local,p.beforeMoney,true));
                    assert(Predicate(RepairNoDebitTerminalFixtureSql::Proof(q,*id,operation,resolvedAt)));
                    assert(!Predicate(RepairNoDebitTerminalFixtureSql::Proof(q,*id,operation+1,resolvedAt)));
                    assert(!Predicate(F::Proof(q,*id,operation))); // journal now terminal
                    assert(!c.ConfirmRepairNoDebitReleaseFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                    WaitPoolIdleObservation();
                    assert(c.BeginRepairNoDebitReleaseFixture(q,operation,*id,attached));
                    assert(!c.BeginRepairNoDebitReleaseFixture(q,operation,*id,attached));
                    Wait(c,guid,C::State::RepairNoDebitReleaseReady);
                    WaitPoolIdleObservation();
                    assert(!c.ConfirmRepairNoDebitReleaseFixture(q,operation,*id,other,local,p.beforeMoney,true));
                    if (guid==1201)
                    {
                        assert(c.ConfirmRepairNoDebitReleaseFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                        auto next=c.ReadAttachedFence(guid,account,attached);
                        assert(next && next->revision==f->revision+1);
                        assert(!c.ConfirmRepairNoDebitReleaseFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                        assert(!c.Leases().HasFencedRepairHold({guid,account,f->epoch},next->revision,operation));
                        assert(c.Leases().MayAdmitOrdinaryWork({guid,account,f->epoch},next->revision));
                        assert(Predicate(RepairNoDebitTerminalFixtureSql::Proof(q,*id,operation,resolvedAt)));
                        // New preparation must acquire the same original key.
                        // Keep unsubmitted so persisted snapshots remain exact.
                        auto admitted=c.BeginMoneySave(key,operation+2000,true);
                        assert(admitted && admitted->revision==next->revision);
                        assert(c.BlocksLegacyAdmission(account,guid));
                        continue;
                    }
                    assert(Predicate("1=1")); // publication after release proof
                    assert(!c.ConfirmRepairNoDebitReleaseFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                    assert(c.Status(guid)==C::State::Blocked);
                    assert(Predicate(RepairNoDebitTerminalFixtureSql::Proof(q,*id,operation,resolvedAt)));
                }
                else
                {
                    assert(Predicate("1=1")); // intervening publication invalidates fresh proof
                    assert(!c.ConfirmRepairNoDebitReconciliationFixture(q,operation,*id,attached,local,p.beforeMoney,true));
                    assert(c.Status(guid)==C::State::Blocked);
                    assert(!c.MatchesRepairNoDebitReconciledHeldFixture(q,operation,*id,attached));
                }
            }
            else
            {
                assert(!Predicate(F::Proof(q,*id,operation)));
                assert(Predicate(ManagedCharacterAdmissionSql::Current(*f)+
                    " AND EXISTS (SELECT 1 FROM characters WHERE guid=1204 AND money=999)"));
            }
        }
        assert(!c.SubmitRepairNoDebitFenceFixture(q,operation,*id,attached,true));
        assert(!c.DecideFrozenRepairFixture(q,operation,*id,attached,true));
        assert(!c.BeginMoneySave(key,operation+2000,true));
        assert(!c.BeginPurchase(key,operation+3000));
        assert(!c.BeginRetirement(key,operation+4000,true));
        if (guid==1206)
        {
            assert(c.Leases().HasFencedRepairHold({guid,account,f->epoch},f->revision+1,operation));
            assert(!c.Leases().HasOrdinarySaveHold({guid,account,f->epoch},f->revision,operation));
        }
        else
            assert(c.Leases().HasOrdinarySaveHold({guid,account,f->epoch},f->revision,operation));
        assert(c.BlocksLegacyAdmission(account,guid) && !c.Drained());
    }
    assert(Predicate("(SELECT COUNT(*) FROM repair_fixture_no_debit_fence)=3"
        " AND (SELECT COUNT(*) FROM repair_fixture_no_debit_fence WHERE guid IN (1201,1202,1206))=3"
        " AND (SELECT COUNT(*) FROM repair_fixture_receipt WHERE guid BETWEEN 1201 AND 1206)=1"
        " AND (SELECT COUNT(*) FROM repair_fixture_receipt WHERE guid=1203)=1"
        " AND (SELECT COUNT(*) FROM repair_fixture_no_debit_terminal)=2"
        " AND (SELECT COUNT(*) FROM repair_fixture_no_debit_terminal WHERE guid IN (1201,1206) AND actual_debit=0)=2"
        " AND (SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid IN (1201,1206) AND resolution=5 AND copper=250 AND open_guid IS NULL)=2"
        " AND (SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid BETWEEN 1201 AND 1206 AND resolution=0)=4"
        " AND (SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid IN (1201,1202,1203,1206) AND revision=2)=4"
        " AND (SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid IN (1204,1205) AND revision=1)=2"
        " AND (SELECT COUNT(*) FROM characters WHERE guid IN (1201,1202,1205,1206) AND money=1000)=4"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1203 AND money=750)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1204 AND money=999)"
        " AND (SELECT COUNT(*) FROM item_instance WHERE owner_guid IN (1201,1202,1204,1205,1206) AND durability=0)=5"
        " AND EXISTS (SELECT 1 FROM item_instance WHERE owner_guid=1203 AND durability=100)"));
    std::puts("PASS original held no-debit fence, stale live proof, refused effect, paid effect refusal, changed preimage and stale stamp hold; exact release and post-proof drift refusal");
}

// Guarded hosted-only extension: exact old revision, two real workers,
// observed InnoDB owner/journal contention. Never use a live database.
static void WaitNoDebitOwnerLock(uint32 guid,bool contender)
{
    auto granted=Acore::StringFormat(
        "b.OBJECT_SCHEMA='cosmic_repair_native_proof' AND b.OBJECT_NAME='cosmic_character_owner_active'"
        " AND b.INDEX_NAME='PRIMARY' AND b.LOCK_DATA='{}' AND b.LOCK_TYPE='RECORD'"
        " AND b.LOCK_STATUS='GRANTED' AND b.LOCK_MODE LIKE 'X%'",guid);
    WaitJournalLockPredicate(contender?
        "EXISTS (SELECT 1 FROM performance_schema.data_lock_waits w"
        " JOIN performance_schema.data_locks b ON b.ENGINE=w.ENGINE AND b.ENGINE_LOCK_ID=w.BLOCKING_ENGINE_LOCK_ID"
        " JOIN performance_schema.data_locks r ON r.ENGINE=w.ENGINE AND r.ENGINE_LOCK_ID=w.REQUESTING_ENGINE_LOCK_ID"
        " WHERE "+granted+" AND r.LOCK_STATUS='WAITING' AND r.THREAD_ID<>b.THREAD_ID)":
        "EXISTS (SELECT 1 FROM performance_schema.data_locks b WHERE "+granted+")");
}

static void RepairNoDebitRaceCases()
{
    using Q=FrozenRepairQuoteFixtureSql;
    using F=RepairNoDebitFenceFixtureSql;
    using T=RepairNoDebitTerminalFixtureSql;
    auto commit=[](CharacterDatabaseTransaction tx)
    { return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get(); };
    assert(Predicate("FIND_IN_SET('STRICT_ALL_TABLES',@@global.sql_mode)>0"
        " AND (SELECT COUNT(*) FROM characters WHERE guid BETWEEN 1207 AND 1212 AND money=1000 AND online=1)=6"
        " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid BETWEEN 1207 AND 1212)"
        " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid BETWEEN 1207 AND 1212)"));
    C c(97520);
    for (uint32 guid=1207;guid<=1212;++guid)
    {
        uint32 account=guid+100;
        uint64 operation=guid+20000;
        DurableClaimKey key{guid,account,Acore::StringFormat("A000000000000000000000000000{}",guid)};
        ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
        auto attached=initial; ++attached.generation;
        assert(c.BeginAdmission(key,operation+1000,Holder(guid),true,initial));
        Wait(c,guid,C::State::Ready);
        assert(c.TakeReadySnapshot(key,initial));
        assert(c.ConfirmAttachment(key,true,true,attached));
        auto f=c.BeginFrozenRepairFixture(key,operation,attached,true);
        assert(f && f->revision==1);
        FrozenRepairQuoteFixture q{{*f,0,999,20,guid+3000,1234,1000,250,0,100,15},
            operation+100,attached.generation,1,123,0,0,2,1,0,{4,5,6,7,8,9,10},{}};
        assert(c.SubmitFrozenRepairFixture(q,operation,attached));
        Wait(c,guid,C::State::FrozenRepairReservedHeld);
        auto id=c.ReadFrozenRepairAttemptHeld(q,operation,attached);
        assert(id && Q::ReadBound(q,true)==id);
        auto p=q.preimage; p.attempt=*id;
        auto fence=[&]{ return RepairNoDebitFenceFixtureAccess::Build(q,*id,operation); };
        auto terminal=[&]{ return RepairNoDebitTerminalFixtureAccess::Build(q,*id,operation,p.prepared+1); };
        auto human=[&]{
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(Acore::StringFormat(
                "UPDATE naxx_challenge_payment_attempt SET resolution=3,resolved_at={},reviewer_guid=9999,"
                "review_note='fixture reviewed no debit' WHERE attempt_id={} AND guid={} AND resolution=0"
                " AND open_guid={} AND resolved_at IS NULL AND reviewer_guid IS NULL AND review_note IS NULL",
                p.prepared+2,*id,guid,guid));
            return tx;
        };
        if (guid==1207 || guid==1208)
        {
            // AFTER UPDATE trigger gates only the first r -> r+1 write.
            // The loser must visibly wait on the same owner row.
            ArmJournalRaceGate();
            auto first=CharacterDatabase.AsyncCommitTransactionOnce(guid==1207?fence():Q::BuildEffect(q,*id));
            WaitNoDebitOwnerLock(guid,false);
            auto second=CharacterDatabase.AsyncCommitTransactionOnce(guid==1207?Q::BuildEffect(q,*id):fence());
            WaitNoDebitOwnerLock(guid,true);
            ReleaseJournalRaceGate();
            assert(first.m_future.get());
            assert(!second.m_future.get());
            assert(Predicate(guid==1207?F::Proof(q,*id,operation):Q::EffectProof(q,*id)));
            assert(!Predicate(guid==1207?Q::EffectProof(q,*id):F::Proof(q,*id,operation)));
        }
        else if (guid==1209)
        {
            auto tx=fence();
            // Late failure after original owner CAS and evidence insert.
            tx->Append(Acore::StringFormat("UPDATE repair_fixture_no_debit_fence SET fenced_revision=NULL WHERE attempt_id={}",*id));
            assert(!commit(std::move(tx)));
            assert(Q::ReadBound(q,true)==id);
            assert(!Predicate(F::Proof(q,*id,operation)));
            assert(Predicate(ManagedCharacterAdmissionSql::Current(*f)+" AND "+S::ExactImage(p,false)));
            assert(Predicate(Acore::StringFormat("NOT EXISTS (SELECT 1 FROM repair_fixture_no_debit_fence WHERE attempt_id={})",*id)));
        }
        else
        {
            assert(commit(fence()));
            assert(Predicate(F::Proof(q,*id,operation)));
            if (guid==1212)
            {
                auto tx=terminal();
                // Late failure after journal CAS: both terminal record
                // and journal transition roll back, fence stays durable.
                tx->Append(Acore::StringFormat("UPDATE repair_fixture_no_debit_terminal SET resolved_at=NULL WHERE attempt_id={}",*id));
                assert(!commit(std::move(tx)));
                assert(Predicate(F::Proof(q,*id,operation)));
                assert(Predicate(Acore::StringFormat("NOT EXISTS (SELECT 1 FROM repair_fixture_no_debit_terminal WHERE attempt_id={})",*id)));
            }
            else
            {
                ArmJournalRaceGate();
                auto first=CharacterDatabase.AsyncCommitTransactionOnce(guid==1210?terminal():human());
                WaitJournalExclusiveLock(*id);
                auto second=CharacterDatabase.AsyncCommitTransactionOnce(guid==1210?human():terminal());
                WaitJournalContender(*id);
                ReleaseJournalRaceGate();
                assert(first.m_future.get());
                auto secondAck=second.m_future.get();
                if (guid==1210)
                {
                    // A zero-row human UPDATE can acknowledge; only
                    // exact terminal state establishes the winner.
                    (void)secondAck;
                    assert(Predicate(T::Proof(q,*id,operation,p.prepared+1)));
                }
                else
                {
                    assert(!secondAck);
                    assert(!Predicate(T::Proof(q,*id,operation,p.prepared+1)));
                    assert(Predicate(Acore::StringFormat(
                        "EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE attempt_id={} AND resolution=3"
                        " AND reviewer_guid=9999 AND review_note='fixture reviewed no debit' AND resolved_at={})"
                        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_no_debit_terminal WHERE attempt_id={})",*id,p.prepared+2,*id)));
                }
            }
        }
        // Direct SQL races intentionally never authorize local recovery.
        assert(c.Leases().HasOrdinarySaveHold({guid,account,f->epoch},f->revision,operation));
        assert(c.BlocksLegacyAdmission(account,guid));
        assert(!c.BeginMoneySave(key,operation+2000,true));
        assert(!c.BeginRetirement(key,operation+3000,true));
    }
    std::puts("PASS no-debit owner and journal contention in both orders; late fence and terminal rollback; original local holds retained");
}

static void ObserveNoDebitRestart()
{
    // Fresh process only. Positive exact persisted observations; never
    // construct a replacement owner, retry, clear a hold, or grant release.
    assert(Predicate(
        "(SELECT COUNT(*) FROM repair_fixture_no_debit_fence WHERE guid BETWEEN 1201 AND 1212)=7"
        " AND (SELECT COUNT(*) FROM repair_fixture_no_debit_terminal WHERE guid BETWEEN 1201 AND 1212)=3"
        " AND (SELECT COUNT(*) FROM repair_fixture_receipt WHERE guid BETWEEN 1201 AND 1212)=2"
        " AND (SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 1201 AND 1212)=12"
        " AND (SELECT COUNT(*) FROM repair_fixture_no_debit_terminal t"
        " JOIN repair_fixture_no_debit_fence f ON f.attempt_id=t.attempt_id"
        " JOIN repair_fixture_intent i ON i.attempt_id=f.attempt_id"
        " JOIN repair_fixture_quote q ON q.attempt_id=i.attempt_id"
        " JOIN naxx_challenge_payment_attempt p ON p.attempt_id=t.attempt_id"
        " JOIN cosmic_character_owner_active o ON o.guid=f.guid AND o.account_id=f.account_id AND o.epoch=f.epoch"
        " JOIN characters c ON c.guid=f.guid AND c.account=f.account_id"
        " JOIN item_instance x ON x.guid=i.item_guid AND x.owner_guid=f.guid"
        " JOIN character_inventory v ON v.item=x.guid AND v.guid=f.guid AND v.bag=0 AND v.slot=i.slot"
        " WHERE t.guid IN (1201,1206,1210) AND f.guid=t.guid AND f.account_id=t.account_id"
        " AND f.epoch=t.epoch AND f.prior_revision=t.prior_revision AND f.fenced_revision=t.fenced_revision"
        " AND f.request_id=t.request_id AND f.attachment_generation=t.attachment_generation AND f.operation_id=t.operation_id"
        " AND i.guid=f.guid AND i.account_id=f.account_id AND i.epoch=f.epoch AND i.prior_revision=f.prior_revision"
        " AND q.request_id=f.request_id AND q.attachment_generation=f.attachment_generation"
        " AND o.revision=f.fenced_revision AND c.money=i.before_money AND x.durability=i.before_durability"
        " AND p.guid=f.guid AND p.resolution=5 AND p.copper=i.cost AND p.resolved_at=t.resolved_at"
        " AND p.open_guid IS NULL AND t.actual_debit=0 AND p.reviewer_guid IS NULL AND p.review_note IS NULL"
        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt r WHERE r.attempt_id=t.attempt_id))=3"));
    for (uint32 guid=1201;guid<=1212;++guid)
        assert(!MayLoadWithoutSharedHoldFixture(guid,guid+100));
    std::puts("PASS fresh process terminal and fence evidence, original durable admission retained; no recovery authority");
}

int main(int argc,char** argv)
{
    std::setvbuf(stdout,nullptr,_IOLBF,0);
    if ((argc!=2 && argc!=3) || !Safe(argv[1]) ||
        (argc==3 && std::string_view(argv[2])!="--inspect-restart" && std::string_view(argv[2])!="--inspect-missing" && std::string_view(argv[2])!="--claim-restart" && std::string_view(argv[2])!="--claim-missing" && std::string_view(argv[2])!="--intent-write" && std::string_view(argv[2])!="--intent-observe" && std::string_view(argv[2])!="--intent-coordinator" && std::string_view(argv[2])!="--shared-ordinary-save" && std::string_view(argv[2])!="--generated-attempt" && std::string_view(argv[2])!="--generated-coordinator" && std::string_view(argv[2])!="--frozen-quote" && std::string_view(argv[2])!="--frozen-coordinator" && std::string_view(argv[2])!="--frozen-effect" && std::string_view(argv[2])!="--producer-owners" && std::string_view(argv[2])!="--evidence-restart" && std::string_view(argv[2])!="--evidence-failure" && std::string_view(argv[2])!="--terminal" && std::string_view(argv[2])!="--terminal-restart" && std::string_view(argv[2])!="--terminal-gm" && std::string_view(argv[2])!="--pool-publication" && std::string_view(argv[2])!="--terminal-race" && std::string_view(argv[2])!="--unpublished-negative" && std::string_view(argv[2])!="--no-debit-fence" && std::string_view(argv[2])!="--no-debit-race" && std::string_view(argv[2])!="--no-debit-restart") ||
        !Env("GITHUB_ACTIONS","true") || !Env("RUNNER_ENVIRONMENT","github-hosted") ||
        !Env("GITHUB_REPOSITORY","CosmicCuddle/azerothcore-wotlk") ||
        !Env("GITHUB_REF","refs/heads/test/alt-progression-disposable-mysql-20261216")) return 2;
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],2,1);
    if (CharacterDatabase.Open() || !CharacterDatabase.PrepareStatements()) return 2;
    if (argc==3)
    {
        assert(Predicate("BINARY DATABASE()=BINARY 'cosmic_repair_native_proof'"
            " AND CURRENT_USER() LIKE 'repairnative@%'"));
        if (std::string_view(argv[2])=="--inspect-missing")
        {
            assert(InspectSharedAdmissionFixture(48,13)==SharedAdmissionObservation::Unverified);
            assert(!MayLoadWithoutSharedHoldFixture(48,13));
            std::puts("PASS absent expected Challenge table refuses even previously clear character");
        }
        else if (std::string_view(argv[2])=="--claim-missing") SharedClaimFixture(true);
        else if (std::string_view(argv[2])=="--claim-restart") SharedClaimFixture(false);
        else if (std::string_view(argv[2])=="--intent-write") RepairIntentCases();
        else if (std::string_view(argv[2])=="--intent-observe") ObserveRepairIntentRestart();
        else if (std::string_view(argv[2])=="--intent-coordinator") RepairIntentCoordinatorCases();
        else if (std::string_view(argv[2])=="--shared-ordinary-save") SharedOrdinarySaveCases();
        else if (std::string_view(argv[2])=="--generated-attempt") GeneratedRepairAttemptCases();
        else if (std::string_view(argv[2])=="--generated-coordinator") GeneratedRepairCoordinatorCases();
        else if (std::string_view(argv[2])=="--frozen-quote") FrozenRepairQuoteCases();
        else if (std::string_view(argv[2])=="--frozen-coordinator") FrozenRepairCoordinatorCases();
        else if (std::string_view(argv[2])=="--frozen-effect") FrozenRepairEffectCases();
        else if (std::string_view(argv[2])=="--evidence-failure") FrozenRepairEffectCases(true);
        else if (std::string_view(argv[2])=="--terminal") FrozenRepairEffectCases(false,true);
        else if (std::string_view(argv[2])=="--terminal-gm") FrozenRepairEffectCases(false,true,true);
        else if (std::string_view(argv[2])=="--terminal-race") FrozenRepairEffectCases(false,true,true,true);
        else if (std::string_view(argv[2])=="--unpublished-negative") UnpublishedCancellationNegativeCases();
        else if (std::string_view(argv[2])=="--no-debit-fence") RepairNoDebitFenceCases();
        else if (std::string_view(argv[2])=="--no-debit-race") RepairNoDebitRaceCases();
        else if (std::string_view(argv[2])=="--no-debit-restart") ObserveNoDebitRestart();
        else if (std::string_view(argv[2])=="--producer-owners") ProducerOwnerCases();
        else if (std::string_view(argv[2])=="--pool-publication") PoolPublicationCases();
        else if (std::string_view(argv[2])=="--terminal-restart")
        {
            assert(Predicate("(SELECT COUNT(*) FROM repair_fixture_terminal)=1"
                " AND EXISTS (SELECT 1 FROM repair_fixture_terminal t"
                " JOIN repair_fixture_reconciliation e ON e.attempt_id=t.evidence_attempt"
                " JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id"
                " JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision"
                " JOIN naxx_challenge_payment_attempt p ON p.attempt_id=t.attempt_id AND p.guid=e.guid"
                " WHERE e.guid=77 AND e.account_id=42 AND p.resolution=4 AND p.open_guid IS NULL"
                " AND p.reviewer_guid IS NULL AND p.review_note IS NULL AND p.resolved_at=t.resolved_at"
                " AND t.resolved_at=p.prepared_at+1)"
                " AND EXISTS (SELECT 1 FROM repair_fixture_reconciliation e"
                " JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id"
                " JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision"
                " JOIN naxx_challenge_payment_attempt p ON p.attempt_id=e.attempt_id AND p.guid=e.guid"
                " WHERE e.guid=81 AND e.account_id=46 AND p.resolution=0 AND p.open_guid=e.guid"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_terminal t WHERE t.attempt_id=e.attempt_id))"));
            assert(!MayLoadWithoutSharedHoldFixture(77,42));
            assert(!MayLoadWithoutSharedHoldFixture(81,46));
            std::puts("PASS fresh process terminal evidence and retained admission protection");
        }
        else if (std::string_view(argv[2])=="--evidence-restart")
        {
            assert(Predicate("(SELECT COUNT(*) FROM repair_fixture_reconciliation)=1"
                " AND EXISTS (SELECT 1 FROM repair_fixture_reconciliation e"
                " JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id"
                " JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision"
                " JOIN naxx_challenge_payment_attempt p ON p.attempt_id=e.attempt_id AND p.guid=e.guid"
                " WHERE e.guid=77 AND e.account_id=42 AND p.resolution=0)"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_reconciliation WHERE guid=81)"));
            assert(InspectSharedAdmissionFixture(77,42)==SharedAdmissionObservation::MultipleHolds);
            assert(!MayLoadWithoutSharedHoldFixture(77,42));
            assert(!MayLoadWithoutSharedHoldFixture(81,46));
            std::puts("PASS fresh process durable evidence and retained open payment; no release");
        }
        else InspectRestartAdmission();
        CharacterDatabase.Close(); MySQL::Library_End(); return 0;
    }
    assert(Predicate("BINARY DATABASE()=BINARY 'cosmic_repair_native_proof'"
        " AND CURRENT_USER() LIKE 'repairnative@%'"
        " AND FIND_IN_SET('STRICT_ALL_TABLES',@@global.sql_mode)>0"
        " AND (SELECT COUNT(*) FROM characters WHERE guid IN (42,43,44) AND online=1 AND money=1000)=3"
        " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active)"
        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt)"
        " AND (SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE resolution=0)=3"));
    {
        C c(97501);
        Test(c,42,7,900,100,"11111111111111111111111111111111",true,false);
        Test(c,43,8,901,101,"22222222222222222222222222222222",false,true);
        Test(c,44,9,902,102,"33333333333333333333333333333333",false,false);
        assert(Predicate("(SELECT COUNT(*) FROM repair_fixture_receipt)=1"
            " AND (SELECT COUNT(*) FROM cosmic_character_owner_active)=3"
            " AND (SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE resolution=0)=3"));
        // All held states intentionally survive as durable evidence;
        // no worldserver, no real Player or session recovered, no release.
    }
    // Independent reservation-only test owners. Existing fixture holds
    // were checked before entering this extension; never clear them.
    CrossAdmission(45,10,904,103,0);
    CrossAdmission(46,11,905,104,1);
    CrossAdmission(47,12,906,105,2);
    CharacterDatabase.Close(); MySQL::Library_End();
    std::puts("PASS real native coordinator fixture, with exclusive disposable writer assumption; no gameplay or release");
}
