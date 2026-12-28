// Disposable hosted MySQL only. Connects the real snapshot holder to the
// existing durable lease fixture, not a production admission implementation.
#include "alt_session_lease_transactions.h"
#include "fenced_character_save_fixture.h"
#include "alt_leased_purchase_lifecycle.h"
#include "BoundLoginSnapshot.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "CharacterLoadLease.h"
#include "AltProgressionObservationSql.h"
#include "PaidExpansionNewCharacterSql.h"
#include "ExclusiveReferencePreference.h"
#include "ManagedCharacterAdmissionSql.h"
#include "ManagedCharacterSaveSql.h"
#include "ManagedCharacterCoordinator.h"
#include "IndividualProgressionManagedPurchaseSql.h"
#include "IndividualProgressionExclusiveExpansionSql.h"
#include "IndividualProgressionProtectedPurchaseSql.h"
#ifdef COSMIC_TEST_BOUND_EARNED_EVIDENCE
#include "IndividualProgressionEarnedEvidencePredicate.h"
#endif
#include "OrderedCharacterTransactionDispatcher.h"
#include <chrono>
#include <thread>
#include "MySQLThreading.h"
#include "QueryResult.h"
#include "Field.h"
#include <cstdio>
#include <sstream>
#include <vector>

using namespace AltSessionHarness;
using namespace Acore::CharacterWriteOrdering;
static unsigned failures=0;
static void Check(bool ok,char const* text)
{
    std::printf("%s: %s\n",ok?"PASS":"FAIL",text);
    if (!ok) ++failures;
}
static bool SafeConnection(std::string const& connection)
{
    std::istringstream in(connection);
    std::vector<std::string> fields;
    std::string field;
    while (std::getline(in,field,';')) fields.push_back(field);
    return fields.size()==5 && fields[0]=="127.0.0.1" &&
        fields[2]=="harness" && fields[4]=="ip_paid_harness";
}
static bool Predicate(std::string const& sql)
{
    auto row=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return row && row->Fetch()[0].Get<uint32>()==1;
}
static bool Execute(CharacterDatabaseTransaction tx)
{
    return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get();
}
static uint64 Epoch(Owner const& owner)
{
    auto row=CharacterDatabase.Query(ExactEpoch(owner));
    return row ? row->Fetch()[0].Get<uint64>() : 0;
}
static bool Current(Owner const& owner)
{
    return Predicate(OwnedActive(owner,1)+" AND "+ClearOperation(owner));
}
static bool Released(Owner const& owner,uint64 epoch)
{
    return Predicate(StringFormat(
        "EXISTS (SELECT 1 FROM harness_alt_lease_release WHERE epoch={} AND guid={} AND account_id={} AND final_revision=1)"
        " AND NOT EXISTS (SELECT 1 FROM harness_alt_lease_active WHERE guid={})",
        epoch,owner.guid,owner.account,owner.guid));
}
static std::shared_ptr<CharacterDatabaseQueryHolder> Holder(uint32 guid)
{
    auto holder=std::make_shared<CharacterDatabaseQueryHolder>();
    holder->SetSize(1);
    auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    stmt->SetData(0,guid);
    if (!holder->SetPreparedQuery(0,stmt))
        return {};
    return holder;
}

// Exercise the actual pool with one shared ordering lane. Exclusive
// synthetic fixture only; owner reconciliation and writer coverage are
// not established for the production server.
static bool OrderedReadWrite()
{
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,9003);
    SessionLeases leases;
    Owner owner{1220,1,"C05C0000000000000000000000000004"};
    if (!Execute(Claim(owner))) return false;
    auto epoch=Epoch(owner);
    SessionIdentity identity{owner.guid,owner.account,epoch};
    if (!epoch || !Current(owner) || !leases.BeginLoad(identity)) return false;
    auto holder=Holder(owner.guid);
    BoundLoginSnapshot binding;
    unsigned submitted=0, lateBuilt=0;
    // Reserve before collecting the synthetic save SQL. The real
    // Player save producer must later do this on its actual owner context.
    auto priorPermit=dispatcher.TryReservePreparation({1220},1);
    if (!priorPermit) return false;
    auto prior=std::optional<Ticket>(priorPermit->ticket);
    auto save=CharacterDatabase.BeginTransaction();
    save->Append("UPDATE characters SET money=740000 WHERE guid=1220 AND account=1 AND money=750000");
    if (!dispatcher.SubmitPrepared(*priorPermit,std::move(save))) return false;
    auto snapshot=dispatcher.AdmitSnapshot(1220,2,[&](Ticket ticket)->std::future<void>
    {
        if (!holder || !binding.Authorize(leases,{{identity,1,ticket},Current(owner),true,true},holder))
            return {};
        ++submitted;
        auto callback=CharacterDatabase.DelayQueryHolderSnapshotOnce(holder);
        return std::move(callback.m_future);
    });
    auto late=dispatcher.Admit({1220},3,[&](auto& tx)
    {
        ++lateBuilt;
        tx->Append("UPDATE characters SET money=750000 WHERE guid=1220 AND account=1 AND money=740000");
        return true;
    });
    if (!prior || !snapshot || !late ||
        dispatcher.TryReservePreparation({1220},4)) return false;
    Check(true,"prepared save reserves lane before later mutation admission");
    auto poll=[&](Ticket ticket)
    {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            dispatcher.Pump();
            if (auto proof=dispatcher.Recovery(ticket)) return proof;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RecoveryRequest>{};
    };
    auto money=[](uint32 expected)
    {
        return Predicate(StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money={})",expected));
    };
    auto before=poll(*prior);
    if (!before || submitted || lateBuilt || !money(740000) || !Current(owner) ||
        !dispatcher.AcceptVerifiedOutcome(*before,ReconciledOutcome::VerifiedCommit)) return false;
    auto priorDelivery=dispatcher.TakeDelivery(*prior);
    if (!priorDelivery || !dispatcher.Pump() || submitted || lateBuilt ||
        !dispatcher.CompleteDelivery(*priorDelivery,true)) return false;
    Check(true,"ordered login waits for preceding writer reconciliation");
    auto read=poll(*snapshot);
    if (!read || read->observation!=Observation::SnapshotFutureReady || !holder)
        return false; // never inspect result buffers before future observation
    auto row=holder->GetPreparedResult(0);
    bool const exact=submitted==1 && !lateBuilt && row &&
        row->GetRowCount()==1 && row->Fetch()[8].Get<uint32>()==740000 &&
        binding.Complete(leases,*holder,Current(owner));
    if (!exact || !dispatcher.AcceptVerifiedSnapshot(*read,SnapshotDisposition::ReadyForOwner,true,true))
        return false;
    auto delivery=dispatcher.TakeSnapshotDelivery(*snapshot);
    if (!delivery || !dispatcher.Pump() || lateBuilt ||
        !leases.ConfirmPlayerAttached({identity,1,*snapshot},true,Current(owner))) return false;
    Check(true,"ordered snapshot sees prior gold and holds later writer during construction");
    if (!dispatcher.CompleteSnapshotDelivery(*delivery,true)) return false;
    auto after=poll(*late);
    if (!after || lateBuilt!=1 || !money(750000) || !Current(owner) ||
        !dispatcher.AcceptVerifiedOutcome(*after,ReconciledOutcome::VerifiedCommit)) return false;
    auto last=dispatcher.TakeDelivery(*late);
    if (!last || !dispatcher.CompleteDelivery(*last,true) ||
        !dispatcher.CloseAdmission() || !dispatcher.Drained()) return false;
    Check(true,"later writer runs only after snapshot owner reconciliation");
    return leases.BeginClose(identity) && Execute(Release(owner,1)) && Released(owner,epoch) &&
        leases.Retire({identity,1,true,true,true,true}) && leases.Drained();
}

// Exercise actual durable save fencing, independently of in-memory
// permits. All writes are synthetic and use the same active lease row as IP.
static bool FencedSaves()
{
    using namespace AltSaveHarness;
    Owner owner{1220,1,"C05C0000000000000000000000000005"};
    if (!Execute(Claim(owner))) return false;
    auto const epoch=Epoch(owner);
    if (!epoch || !Current(owner)) return false;
    SessionLeases local;
    SessionIdentity identity{owner.guid,owner.account,epoch};
    auto holder=Holder(owner.guid);
    BoundLoginSnapshot binding;
    SnapshotIdentity snapshot{identity,1,100};
    if (!holder || !local.BeginLoad(identity) ||
        !binding.Authorize(local,{snapshot,Current(owner),true,true},holder)) return false;
    auto read=CharacterDatabase.DelayQueryHolderSnapshotOnce(holder);
    read.m_future.get();
    if (!binding.Complete(local,*holder,Current(owner)) ||
        !local.ConfirmPlayerAttached(snapshot,true,Current(owner))) return false;
    using O=MutationOutcome;
    // Owner-memory and attached-player evidence is simulated, not live.
    auto hold=[&](Save const& s)
    {
        return local.HoldSave(identity,s.revision,s.id,false);
    };
    auto reconcile=[&](Save const& s,bool applied)
    {
        bool const proof=Predicate(Proof(s,applied));
        return local.ResolveSave({identity,s.revision,s.id,s.revision+1,
            applied?O::VerifiedCommit:O::VerifiedNoEffect,proof,true,proof});
    };
    Save initial{owner,epoch,1,10001,750000,720000};
    if (!hold(initial)) return false;
    Check(!local.HoldPurchase(identity,1,20001),"pending ordinary save blocks local purchase");
    Check(!Execute(Settle(initial,true,true)) && Current(owner) &&
        Predicate(Money(initial,750000)+" AND NOT EXISTS (SELECT 1 FROM harness_alt_save_journal WHERE save_id=10001)"),
        "save effect and fence roll back together after injected failure");
    Check(!reconcile(initial,false) && !local.MayAdmitOrdinaryWork(identity,1),
        "unsettled failure retains local hold");
    if (!Execute(Settle(initial,false)) || !reconcile(initial,false)) return false;
    Check(!local.MayAdmitOrdinaryWork(identity,1) && local.MayAdmitOrdinaryWork(identity,2),
        "verified no-effect advances local and durable revision together");
    Check(!Execute(Settle(initial,true)) && Predicate(Proof(initial,false)),
        "late save cannot apply after durable no-effect resolution");

    Save normal{owner,epoch,2,10002,750000,730000};
    if (!hold(normal) || !Execute(Settle(normal,true))) return false;
    Check(!local.MayAdmitOrdinaryWork(identity,2) && !local.MayAdmitOrdinaryWork(identity,3),
        "acknowledged save alone does not advance local ownership");
    if (!reconcile(normal,true)) return false;
    Check(!reconcile(normal,true) && local.MayAdmitOrdinaryWork(identity,3),
        "ordinary save advances local revision once after journal proof");
    Check(!Execute(Settle(normal,true)) && Predicate(Proof(normal,true)),
        "duplicate ordinary save cannot repeat effects");
    auto wrong=normal;
    ++wrong.id;
    ++wrong.revision;
    wrong.owner.account=2;
    Check(!Execute(Settle(wrong,true)) && Predicate(Proof(normal,true)),
        "wrong account cannot advance active save fence");

    Save race{owner,epoch,3,10003,730000,750000};
    if (!hold(race)) return false;
    auto effect=CharacterDatabase.AsyncCommitTransactionOnce(Settle(race,true));
    auto reject=CharacterDatabase.AsyncCommitTransactionOnce(Settle(race,false));
    bool const applied=effect.m_future.get(), rejected=reject.m_future.get();
    Check(applied!=rejected && Predicate(Proof(race,applied)) &&
        !Predicate(Proof(race,!applied)),"concurrent save and no-effect resolution have one durable winner");
    if (!reconcile(race,applied) || !local.BeginClose(identity) ||
        !local.MayPrepareFinalSave(identity,4)) return false;
    // A late transaction built under this old epoch but not yet submitted.
    Save stale{owner,epoch,4,10004,applied?750000u:730000u,1};
    auto staleTx=Settle(stale,true);
    if (!Execute(Release(owner,4)) ||
        !Predicate(StringFormat("EXISTS (SELECT 1 FROM harness_alt_lease_release WHERE epoch={} AND final_revision=4)",epoch)) ||
        !local.Retire({identity,4,true,true,true,true})) return false;
    Owner successor{1220,1,"C05C0000000000000000000000000006"};
    if (!Execute(Claim(successor))) return false;
    auto const newer=Epoch(successor);
    Check(newer>epoch && Current(successor) && !Execute(std::move(staleTx)) &&
        Current(successor) && Predicate(Money(stale,stale.before)),
        "previous session save cannot overwrite successor gold or revision");
    Save restore{successor,newer,1,10005,stale.before,750000};
    if (!Execute(Settle(restore,true)) || !Predicate(Proof(restore,true))) return false;
    Check(!Execute(Release(owner,4)) && Predicate(Proof(restore,true)),
        "old session retirement cannot release successor save fence");
    return Execute(Release(successor,2)) &&
        Predicate(StringFormat("EXISTS (SELECT 1 FROM harness_alt_lease_release WHERE epoch={} AND guid=1220 AND account_id=1 AND final_revision=2)"
            " AND NOT EXISTS (SELECT 1 FROM harness_alt_lease_active WHERE guid=1220)",newer)) &&
        Predicate(Money(restore,750000));
}

// Real fixture: ordinary save, TBC purchase (commit or verified rejection),
// final save and relog under one advancing ownership revision. No actual
// Player, runtime gossip, quest reward, or production producer is exercised.
static bool SavePurchaseRelog(bool commit)
{
    using namespace AltSaveHarness;
    using O=MutationOutcome;
    constexpr uint32 purchaseEpoch=1800000000;
    uint32 const guid=commit?1231:1232;
    uint64 const op=commit?10101:10102;
    Owner owner{guid,1,commit?"C05C0000000000000000000000000031":"C05C0000000000000000000000000032"};
    if (!Execute(Claim(owner))) return false;
    auto const epoch=Epoch(owner);
    SessionIdentity id{guid,1,epoch};
    SessionLeases local;
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,epoch);
    auto poll=[&](Ticket ticket)
    {
        auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            if (!dispatcher.Pump()) break;
            if (auto proof=dispatcher.Recovery(ticket)) return proof;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RecoveryRequest>{};
    };
    auto verify=[&](RecoveryRequest const& request, PurchasePhaseProof kind, std::string predicate)
    {
        if (!dispatcher.StartPurchaseReadback(request,kind,[predicate=std::move(predicate)]
        {
            auto proof=std::make_shared<std::optional<bool>>();
            auto query=std::make_shared<QueryCallback>(CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)));
            query->WithCallback([proof](QueryResult row)
            {
                *proof=row && row->GetRowCount()==1 && row->Fetch()[0].Get<uint32>()==1;
            });
            return [query,proof]() -> std::optional<bool>
            {
                query->InvokeIfReady();
                return *proof;
            };
        })) return false;
        auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            if (!dispatcher.Pump()) return false;
            if (dispatcher.HasVerifiedPurchaseReadback(request,kind)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    auto holder=Holder(guid);
    BoundLoginSnapshot binding;
    SnapshotIdentity snapshot{id,1,101};
    if (!epoch || !holder || !local.BeginLoad(id) ||
        !binding.Authorize(local,{snapshot,Current(owner),true,true},holder)) return false;
    auto load=CharacterDatabase.DelayQueryHolderSnapshotOnce(holder);
    load.m_future.get();
    if (!binding.Complete(local,*holder,Current(owner)) ||
        !local.ConfirmPlayerAttached(snapshot,true,Current(owner))) return false;

    Save prior{owner,epoch,1,op+100,40000000,39000000};
    if (!local.HoldSave(id,1,prior.id,false) ||
        local.HoldPurchase(id,1,op) ||
        !Execute(Settle(prior,true))) return false;
    bool const saved=Predicate(Proof(prior,true));
    if (!local.ResolveSave({id,1,prior.id,2,O::VerifiedCommit,saved,true,saved}))
        return false;
    Check(local.MayAdmitOrdinaryWork(id,2),"ordinary save advances ownership before TBC purchase");

    P::Quote q{op,guid,1,epoch,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
    P::Snapshot before{guid,1,39000000,127,0,0,true,"0 0 0 1 0 0 0 0 "};
    auto expected=P::ExpectedAfter(q,before,purchaseEpoch);
    if (!expected || !Predicate(H::SnapshotPredicate(before))) return false;
    // Hold the shared lane before reservation. All three SQL phases below
    // belong to this purchase, with one ticket across asynchronous SQL
    // phases. Phase proof reads are asynchronous and bound to the observation.
    auto permit=dispatcher.TryReservePurchasePreparation({guid},op);
    if (!permit || !local.HoldPurchase(id,2,op) ||
        !dispatcher.SubmitPrepared(*permit,Reserve(owner,2,q,before,purchaseEpoch))) return false;
    unsigned lateReads=0;
    auto lateHolder=Holder(guid);
    auto late=dispatcher.AdmitSnapshot(guid,op+500,[&](Ticket)->std::future<void>
    {
        ++lateReads;
        auto callback=CharacterDatabase.DelayQueryHolderSnapshotOnce(lateHolder);
        return std::move(callback.m_future);
    });
    if (!lateHolder || !late || !dispatcher.Pump() || lateReads ||
        dispatcher.TryReservePreparation({guid},op+501)) return false;
    auto reserved=poll(permit->ticket);
    if (!reserved || !verify(*reserved,PurchasePhaseProof::ReservationVerified,OwnedActive(owner,3)+" AND "+ExactReservationFence(owner,3,q)+
        " AND "+H::ReservationPredicate(q,before,purchaseEpoch)+" AND "+H::SnapshotPredicate(before)) ||
        dispatcher.AcceptVerifiedOutcome(*reserved,ReconciledOutcome::VerifiedCommit) || lateReads) return false;
    auto effectPermit=dispatcher.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified);
    if (!effectPermit || effectPermit->ticket!=permit->ticket) return false;
    Check(true,"purchase owns dispatcher lane before durable reservation and blocks later reader");
    Save blocked{owner,epoch,3,op+200,before.money,40000000};
    Check(!local.HoldSave(id,2,blocked.id,false) &&
        !Execute(Settle(blocked,true)) &&
        Predicate(OwnedActive(owner,3)+" AND "+H::SnapshotPredicate(before)),
        "active TBC reservation rejects both local and durable ordinary saves");

    // Capture a stale pre-purchase transaction and execute only AFTER
    // settlement. It must not restore gold or overwrite the new revision.
    Save stale{owner,epoch,2,op+300,before.money,40000000};
    auto staleTx=Settle(stale,true);
    if (!dispatcher.SubmitPrepared(*effectPermit,Apply(owner,3,q,before,purchaseEpoch,!commit))) return false;
    auto observed=poll(permit->ticket);
    if (!observed || observed->observation!=(commit?Observation::Acknowledged:Observation::MissingAcknowledgement) ||
        dispatcher.TakeDelivery(permit->ticket) || lateReads) return false;
    Check(true,"TBC effect acknowledgement alone cannot release ordered lane");
    auto const result=commit?*expected:before;
    auto const settled=commit?5u:4u;
    auto const outcome=commit?P::Outcome::VerifiedCommit:P::Outcome::VerifiedNoEffect;
    if (!verify(*observed,commit?PurchasePhaseProof::EffectObservedCommit:PurchasePhaseProof::EffectNoEffectCandidate,OwnedActive(owner,commit?4:3)+" AND "+H::SnapshotPredicate(result)+" AND "+
        H::ReservationPredicate(q,before,purchaseEpoch)+" AND "+ExactReservationFence(owner,3,q)+" AND "+
        (commit?ExactEffect(owner,q,3):"NOT ("+ExactEffect(owner,q,3)+")")) ||
        !local.BeginClose(id) || local.MayPrepareFinalSave(id,2) ||
        dispatcher.AcceptVerifiedOutcome(*observed,commit?ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect)) return false;
    auto settlePermit=dispatcher.AdvancePurchasePhase(*observed,commit?PurchasePhaseProof::EffectObservedCommit:
        PurchasePhaseProof::EffectNoEffectCandidate);
    if (!settlePermit) return false;
    if (!commit)
    {
        if (!dispatcher.SubmitPrepared(*settlePermit,FenceRejectedFixture(owner,3,q,before,purchaseEpoch))) return false;
        auto fenced=poll(permit->ticket);
        if (!fenced || !verify(*fenced,PurchasePhaseProof::RejectionFenced,
            ExactFencedRejection(owner,3,q,before)+" AND NOT ("+ClearOperation(owner)+")") ||
            dispatcher.AcceptVerifiedOutcome(*fenced,ReconciledOutcome::VerifiedNoEffect) || lateReads) return false;
        // Attempt a delayed original debit after positive rejection fencing.
        if (Execute(Apply(owner,3,q,before,purchaseEpoch)) ||
            !Predicate(ExactFencedRejection(owner,3,q,before))) return false;
        Check(true,"durable rejection fences delayed debit before owner reconciliation, slot remains held");
        settlePermit=dispatcher.AdvancePurchasePhase(*fenced,PurchasePhaseProof::RejectionFenced);
    }
    // Simulated owner reconciliation after exact effect or fenced rejection
    // proof and before durable slot release. No live Player is exercised.
    if (!settlePermit || !local.ClaimPurchaseReconciliation(id,2,op) ||
        !local.CompletePurchaseReconciliation(id,2,op,commit?O::VerifiedCommit:O::VerifiedNoEffect) ||
        !dispatcher.SubmitPrepared(*settlePermit,commit?ResolveFixture(owner,3,q,before,purchaseEpoch,outcome,true):
            ReleaseRejectedFixture(owner,3,q,before,true))) return false;
    auto settledObservation=poll(permit->ticket);
    if (!settledObservation || lateReads || dispatcher.TakeDelivery(permit->ticket)) return false;
    auto const exact=verify(*settledObservation,commit?PurchasePhaseProof::SettlementCommit:PurchasePhaseProof::SettlementNoEffect,OwnedActive(owner,settled)+" AND "+ClearOperation(owner)+" AND "+
        H::SnapshotPredicate(result)+" AND "+
        (commit?ExactEffect(owner,q,3):"NOT ("+ExactEffect(owner,q,3)+")")+" AND "+
        StringFormat("EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id={} AND buyer_guid={}"
            " AND outcome={} AND write_fence={} AND write_sequence=4 AND write_token=UNHEX('{}'))",
            op,guid,commit?1:2,epoch,owner.token));
    if (!exact || !dispatcher.AcceptVerifiedOutcome(*settledObservation,
        commit?ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect)) return false;
    auto delivery=dispatcher.TakeDelivery(permit->ticket);
    if (!delivery || !dispatcher.Pump() || lateReads ||
        dispatcher.TryReservePreparation({guid},op+502)) return false;
    Check(true,"verified durable settlement still holds ordered lane during owner reconciliation");
    if (!local.ResolvePurchase({id,2,op,settled,
        commit?O::VerifiedCommit:O::VerifiedNoEffect,exact,true,exact})) return false;
    Check(!local.MayPrepareFinalSave(id,2) && local.MayPrepareFinalSave(id,settled),
        "purchase reconciliation advances exact local revision while closing");
    if (!dispatcher.CompleteDelivery(*delivery,true)) return false;
    auto lateRead=poll(*late);
    if (!lateRead || lateRead->observation!=Observation::SnapshotFutureReady || lateReads!=1 ||
        !lateHolder->HasCompletedReadOnlySnapshot()) return false;
    auto lateRow=lateHolder->GetPreparedResult(0);
    if (!lateRow || lateRow->GetRowCount()!=1 || lateRow->Fetch()[8].Get<uint32>()!=result.money ||
        !Predicate(OwnedActive(owner,settled)+" AND "+H::SnapshotPredicate(result)) ||
        !dispatcher.AcceptVerifiedSnapshot(*lateRead,SnapshotDisposition::Discarded,true,false)) return false;
    auto discarded=dispatcher.TakeSnapshotDelivery(*late);
    if (!discarded || !dispatcher.CompleteSnapshotDelivery(*discarded,true) ||
        !dispatcher.CloseAdmission() || !dispatcher.Drained()) return false;
    Check(true,"later ordered read sees exact settled gold only after local purchase completion");
    Check(!Execute(std::move(staleTx)) && Predicate(H::SnapshotPredicate(result)),
        "stale pre-purchase save cannot restore gold or change receipt");
    Check(!Execute(Apply(owner,3,q,before,purchaseEpoch)) &&
        Predicate(H::SnapshotPredicate(result)),"resolved TBC purchase cannot charge twice");

    // Save only new synthetic gold; all progression/receipt fields must
    // remain identical. Full live Player save coverage is still separate.
    Save final{owner,epoch,settled,op+400,result.money,result.money+10000};
    auto persisted=result;
    persisted.money=final.requested;
    if (!local.HoldSave(id,settled,final.id,true) || !Execute(Settle(final,true))) return false;
    bool const finalProof=Predicate(Proof(final,true)+" AND "+H::SnapshotPredicate(persisted));
    if (!local.ResolveSave({id,settled,final.id,settled+1,O::VerifiedCommit,
        finalProof,true,finalProof})) return false;
    Check(!local.MayPrepareFinalSave(id,settled+1) &&
        !Execute(Settle(final,true)) && Predicate(H::SnapshotPredicate(persisted)),
        "final save preserves exact TBC receipt and cannot repeat");
    if (!Execute(Release(owner,settled+1)) ||
        !Predicate(StringFormat("EXISTS (SELECT 1 FROM harness_alt_lease_release WHERE epoch={} AND final_revision={})",
            epoch,settled+1)) ||
        !local.Retire({id,settled+1,true,true,true,true})) return false;

    Owner successor{guid,1,commit?"C05C0000000000000000000000000041":"C05C0000000000000000000000000042"};
    if (!Execute(Claim(successor))) return false;
    auto nextEpoch=Epoch(successor);
    SessionIdentity next{guid,1,nextEpoch};
    auto relog=Holder(guid);
    BoundLoginSnapshot nextBinding;
    SnapshotIdentity nextSnapshot{next,1,102};
    if (!relog || nextEpoch<=epoch || !local.BeginLoad(next)) return false;
    auto* settings=CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
    settings->SetData(0,guid);
    // SetSize preserves existing index 0. Bind only after the entire
    // catalogue is configured and before any submission.
    relog->SetSize(2);
    if (!relog->SetPreparedQuery(1,settings) ||
        !nextBinding.Authorize(local,{nextSnapshot,Current(successor),true,true},relog)) return false;
    auto nextLoad=CharacterDatabase.DelayQueryHolderSnapshotOnce(relog);
    nextLoad.m_future.get();
    auto row=relog->GetPreparedResult(0);
    auto receipt=relog->GetPreparedResult(1);
    bool const relogProof=nextBinding.Complete(local,*relog,Current(successor)) &&
        row && row->GetRowCount()==1 && row->Fetch()[8].Get<uint32>()==persisted.money &&
        receipt && receipt->GetRowCount()==1 &&
        receipt->Fetch()[0].Get<std::string>()=="ip_paid_expansion" &&
        receipt->Fetch()[1].Get<std::string>()==persisted.expansionRaw &&
        Predicate(H::SnapshotPredicate(persisted));
    Check(relogProof,commit?"relog preserves paid TBC receipt and exact gold":
        "relog preserves unpaid receipt and gold after verified rejection");
    return relogProof && local.BeginClose(next) && Execute(Release(successor,1)) &&
        Released(successor,nextEpoch) && local.Retire({next,1,true,true,true,true}) && local.Drained();
}

static bool CancelUnreservedPurchase(bool reservationWins)
{
    constexpr uint32_t epoch=1800000000;
    Owner owner{1232,1,reservationWins?"C05C0000000000000000000000000052":"C05C0000000000000000000000000051"};
    if (!Execute(Claim(owner))) return false;
    auto lease=Epoch(owner);
    if (!lease) return false;
    P::Quote q{reservationWins?10552u:10551u,1232,1,lease,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
    P::Snapshot before{1232,1,39010000,127,0,0,true,"0 0 0 1 0 0 0 0 "};
    if (!P::ExpectedAfter(q,before,epoch) || !Predicate(H::SnapshotPredicate(before))) return false;
    SessionLeases local;
    SessionIdentity id{1232,1,lease};
    SnapshotIdentity snap{id,1,1};
    if (!local.BeginLoad(id) || !local.AuthorizeSnapshot({snap,true,true,true}) ||
        !local.Admit({snap,true,true}) || !local.ConfirmPlayerAttached(snap,true,true) ||
        !local.HoldPurchase(id,1,q.operationId)) return false;
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,lease);
    auto permit=dispatcher.TryReservePurchasePreparation({1232},q.operationId);
    if (!permit) return false;
    if (reservationWins)
    {
        // An attempted reservation with an ambiguous result. The injected
        // failure rolls it back; a later controlled competing reservation
        // models the race after the absent snapshot.
        auto attempted=Reserve(owner,1,q,before,epoch);
        attempted->Append(StringFormat("INSERT INTO harness_fail(guid) VALUES ({})",q.buyerGuid));
        if (!dispatcher.SubmitPrepared(*permit,std::move(attempted))) return false;
    }
    else if (!dispatcher.AbandonPreparation(*permit)) return false;
    std::optional<RecoveryRequest> obs;
    auto originalDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<originalDeadline && !obs)
    {
        dispatcher.Pump(); obs=dispatcher.Recovery(permit->ticket);
        if (!obs) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!obs || obs->observation!=(reservationWins?Observation::MissingAcknowledgement:Observation::NeverSubmitted))
        return false;
    auto check=[&](RecoveryRequest const& req, PurchasePhaseProof kind, std::string predicate)
    {
        // Disposable synchronous proof acquisition only; dispatcher proof
        // polling remains separate from any production adapter.
        if (!dispatcher.StartPurchaseReadback(req,kind,[predicate=std::move(predicate)]
            { bool ok=Predicate(predicate); return [ok]() -> std::optional<bool> { return ok; }; })) return false;
        return dispatcher.Pump() && dispatcher.HasVerifiedPurchaseReadback(req,kind);
    };
    if (!obs || !check(*obs,PurchasePhaseProof::ReservationAbsentCandidate,
        OwnedActive(owner,1)+" AND "+ClearOperation(owner)+" AND "+NoReservation(q)+" AND "+H::SnapshotPredicate(before)) ||
        dispatcher.AcceptVerifiedOutcome(*obs,ReconciledOutcome::VerifiedNoEffect) ||
        local.ResolveUnreservedCancellation({id,1,q.operationId,2,MutationOutcome::VerifiedNoEffect,false,true,true}))
        return false;
    auto cancel=dispatcher.AdvancePurchasePhase(*obs,PurchasePhaseProof::ReservationAbsentCandidate);
    if (!cancel) return false;
    // Force the other ordering of the competing CAS operations: a delayed
    // reservation reaches the database after the absent readback and wins
    // before cancellation submission. Never submit an effect in recovery.
    if (reservationWins && !Execute(Reserve(owner,1,q,before,epoch))) return false;
    if (!dispatcher.SubmitPrepared(*cancel,CancelUnreservedFixture(owner,1,q,before,epoch))) return false;
    std::optional<RecoveryRequest> fenced;
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<deadline && !fenced)
    {
        dispatcher.Pump(); fenced=dispatcher.Recovery(cancel->ticket);
        if (!fenced) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!fenced) return false;
    if (reservationWins)
    {
        if (fenced->observation!=Observation::MissingAcknowledgement ||
            dispatcher.AcceptVerifiedOutcome(*fenced,ReconciledOutcome::VerifiedNoEffect) ||
            !check(*fenced,PurchasePhaseProof::ReservationWonCancellationRace,
                OwnedActive(owner,2)+" AND "+ExactReservationFence(owner,2,q)+" AND "+
                H::ReservationPredicate(q,before,epoch)+" AND "+H::SnapshotPredicate(before)+
                StringFormat(" AND NOT EXISTS (SELECT 1 FROM harness_alt_reservation_cancel WHERE operation_id={})",q.operationId))) return false;
        auto rejection=dispatcher.AdvancePurchasePhase(*fenced,PurchasePhaseProof::ReservationWonCancellationRace);
        if (!rejection || rejection->purchasePhase!=PurchasePhase::RejectionFence ||
            !dispatcher.SubmitPrepared(*rejection,FenceRejectedFixture(owner,2,q,before,epoch))) return false;
        auto poll=[&](Ticket ticket)
        {
            auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
            while (std::chrono::steady_clock::now()<until)
            {
                dispatcher.Pump(); if (auto result=dispatcher.Recovery(ticket)) return result;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return std::optional<RecoveryRequest>{};
        };
        auto rejected=poll(rejection->ticket);
        if (!rejected || !check(*rejected,PurchasePhaseProof::RejectionFenced,ExactFencedRejection(owner,2,q,before)) ||
            Execute(Apply(owner,2,q,before,epoch)) || !Predicate(ExactFencedRejection(owner,2,q,before))) return false;
        auto release=dispatcher.AdvancePurchasePhase(*rejected,PurchasePhaseProof::RejectionFenced);
        if (!release || !local.ClaimPurchaseReconciliation(id,1,q.operationId) ||
            !local.CompletePurchaseReconciliation(id,1,q.operationId,MutationOutcome::VerifiedNoEffect) ||
            !dispatcher.SubmitPrepared(*release,ReleaseRejectedFixture(owner,2,q,before,true))) return false;
        auto settled=poll(release->ticket);
        if (!settled || !check(*settled,PurchasePhaseProof::SettlementNoEffect,
            OwnedActive(owner,3)+" AND "+ClearOperation(owner)+" AND "+H::SnapshotPredicate(before)+
            StringFormat(" AND EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id={} AND buyer_guid={} AND outcome=2 AND write_sequence=3 AND write_fence={} AND write_token=UNHEX('{}'))",q.operationId,q.buyerGuid,q.sessionEpoch,owner.token)) ||
            !dispatcher.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedNoEffect)) return false;
        auto delivery=dispatcher.TakeDelivery(release->ticket);
        if (!delivery || !local.ResolvePurchase({id,1,q.operationId,3,MutationOutcome::VerifiedNoEffect,true,true,true}) ||
            !dispatcher.CompleteDelivery(*delivery,true) || !dispatcher.CloseAdmission() || !dispatcher.Drained() ||
            !local.MayAdmitOrdinaryWork(id,3)) return false;
        Check(true,"winning reservation is durably rejected without submitting purchase effect");
        return local.BeginClose(id) && Execute(Release(owner,3)) && local.Retire({id,3,true,true,true,true}) && local.Drained();
    }
    if (!check(*fenced,PurchasePhaseProof::ReservationCancelled,ExactCancelledReservation(owner,1,q,before)) ||
        Execute(Reserve(owner,1,q,before,epoch)) || Execute(Reserve(owner,2,q,before,epoch)) ||
        !Predicate(ExactCancelledReservation(owner,1,q,before))) return false;
    if (!dispatcher.AcceptVerifiedOutcome(*fenced,ReconciledOutcome::VerifiedNoEffect)) return false;
    auto delivery=dispatcher.TakeDelivery(cancel->ticket);
    if (!delivery || !local.ResolveUnreservedCancellation({id,1,q.operationId,2,MutationOutcome::VerifiedNoEffect,true,true,true}) ||
        !dispatcher.CompleteDelivery(*delivery,true) || !dispatcher.CloseAdmission() || !dispatcher.Drained() ||
        !local.MayAdmitOrdinaryWork(id,2)) return false;
    Check(true,"positive unreserved cancellation rejects delayed reservation at old and new revision");
    // Synthetic owner only; no actual Player or production final-save path.
    return local.BeginClose(id) && Execute(Release(owner,2)) &&
        local.Retire({id,2,true,true,true,true}) && local.Drained();
}

// Controlled late effect wins the CAS after an absent readback. The
// original attempted transaction is deliberately rolled back first.
// Synthetic owner, exclusive disposable database, no actual Player.
static bool EffectWinsRejection()
{
    constexpr uint32_t purchaseEpoch=1800000000;
    Owner owner{1232,1,"C05C0000000000000000000000000053"};
    if (!Execute(Claim(owner))) return false;
    auto lease=Epoch(owner);
    if (!lease) return false;
    P::Quote q{10553,1232,1,lease,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
    P::Snapshot before{1232,1,39010000,127,0,0,true,"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(q,before,purchaseEpoch);
    if (!after || !Predicate(H::SnapshotPredicate(before))) return false;
    SessionLeases local;
    SessionIdentity id{1232,1,lease};
    SnapshotIdentity snap{id,1,1};
    if (!local.BeginLoad(id) || !local.AuthorizeSnapshot({snap,true,true,true}) ||
        !local.Admit({snap,true,true}) || !local.ConfirmPlayerAttached(snap,true,true) ||
        !local.HoldPurchase(id,1,q.operationId)) return false;
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,lease);
    auto poll=[&](Ticket ticket)
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<until)
        {
            if (!dispatcher.Pump()) break;
            if (auto result=dispatcher.Recovery(ticket)) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RecoveryRequest>{};
    };
    auto verify=[&](RecoveryRequest const& req, PurchasePhaseProof kind, std::string predicate)
    {
        if (!dispatcher.StartPurchaseReadback(req,kind,[predicate=std::move(predicate)]
            { bool ok=Predicate(predicate); return [ok]() -> std::optional<bool> { return ok; }; })) return false;
        return dispatcher.Pump() && dispatcher.HasVerifiedPurchaseReadback(req,kind);
    };
    auto permit=dispatcher.TryReservePurchasePreparation({1232},q.operationId);
    if (!permit || !dispatcher.SubmitPrepared(*permit,Reserve(owner,1,q,before,purchaseEpoch))) return false;
    auto reserved=poll(permit->ticket);
    auto reservation=H::ReservationPredicate(q,before,purchaseEpoch)+" AND "+ExactReservationFence(owner,2,q);
    if (!reserved || !verify(*reserved,PurchasePhaseProof::ReservationVerified,
        OwnedActive(owner,2)+" AND "+reservation+" AND "+H::SnapshotPredicate(before))) return false;
    auto effect=dispatcher.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified);
    if (!effect || !dispatcher.SubmitPrepared(*effect,Apply(owner,2,q,before,purchaseEpoch,true))) return false;
    auto observed=poll(effect->ticket);
    if (!observed || observed->observation!=Observation::MissingAcknowledgement ||
        !verify(*observed,PurchasePhaseProof::EffectNoEffectCandidate,OwnedActive(owner,2)+" AND "+reservation+
            " AND "+H::SnapshotPredicate(before)+" AND NOT ("+ExactEffect(owner,q,2)+")")) return false;
    auto reject=dispatcher.AdvancePurchasePhase(*observed,PurchasePhaseProof::EffectNoEffectCandidate);
    // Controlled competing SQL, not a dispatcher retry. The original
    // reservation remains valid until either effect or rejection wins CAS.
    if (!reject || !Execute(Apply(owner,2,q,before,purchaseEpoch)) ||
        !dispatcher.SubmitPrepared(*reject,FenceRejectedFixture(owner,2,q,before,purchaseEpoch))) return false;
    auto lost=poll(reject->ticket);
    if (!lost || lost->observation!=Observation::MissingAcknowledgement ||
        dispatcher.AcceptVerifiedOutcome(*lost,ReconciledOutcome::VerifiedNoEffect) ||
        !verify(*lost,PurchasePhaseProof::EffectWonRejectionRace,OwnedActive(owner,3)+" AND "+reservation+
            " AND "+ExactEffect(owner,q,2)+" AND "+ExactNewProvenance(q)+" AND "+H::SnapshotPredicate(*after))) return false;
    auto settle=dispatcher.AdvancePurchasePhase(*lost,PurchasePhaseProof::EffectWonRejectionRace);
    if (!settle || settle->purchasePhase!=PurchasePhase::Settlement ||
        !local.ClaimPurchaseReconciliation(id,1,q.operationId) ||
        !local.CompletePurchaseReconciliation(id,1,q.operationId,MutationOutcome::VerifiedCommit) ||
        !dispatcher.SubmitPrepared(*settle,ResolveFixture(owner,2,q,before,purchaseEpoch,P::Outcome::VerifiedCommit,true))) return false;
    auto settled=poll(settle->ticket);
    if (!settled || !verify(*settled,PurchasePhaseProof::SettlementCommit,
        OwnedActive(owner,4)+" AND "+ClearOperation(owner)+" AND "+H::SnapshotPredicate(*after)+" AND "+ExactEffect(owner,q,2)+
        StringFormat(" AND EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id={} AND buyer_guid={} AND outcome=1 AND write_sequence=3 AND write_fence={} AND write_token=UNHEX('{}'))",q.operationId,q.buyerGuid,lease,owner.token)) ||
        dispatcher.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedNoEffect) ||
        !dispatcher.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedCommit)) return false;
    auto delivery=dispatcher.TakeDelivery(settle->ticket);
    if (!delivery || !local.ResolvePurchase({id,1,q.operationId,4,MutationOutcome::VerifiedCommit,true,true,true}) ||
        !dispatcher.CompleteDelivery(*delivery,true) || !dispatcher.CloseAdmission() || !dispatcher.Drained() ||
        Execute(Apply(owner,2,q,before,purchaseEpoch)) || !Predicate(H::SnapshotPredicate(*after))) return false;
    Check(true,"effect wins rejection race: committed receipt and single debit preserved");
    return local.BeginClose(id) && Execute(Release(owner,4)) && local.Retire({id,4,true,true,true,true}) && local.Drained();
}

// Real Core SQL adapter, with separately named candidate schema. No live
// login or other writer is present. Exercise async readback and exact owner
// retirement independently of the historic fixture lease tables.
static bool ManagedAdmission()
{
    using A=ManagedCharacterAdmissionSql;
    DurableClaimKey key{1220,1,"C05C0000000000000000000000000101"};
    DurableClaimKey other{1220,1,"C05C0000000000000000000000000102"};
    DurableClaimKey wrong{1220,2,"C05C0000000000000000000000000103"};
    auto read=[](DurableClaimKey const& k)
    {
        std::optional<DurableCharacterFence> fence;
        auto cb=A::ReadClaim(k);
        cb.WithCallback([&](QueryResult result) { fence=A::DecodeClaim(k,std::move(result)); });
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            if (cb.InvokeIfReady()) return fence;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<DurableCharacterFence>{};
    };
    if (Execute(A::BuildClaim(wrong)) || read(wrong) || !Execute(A::BuildClaim(key))) return false;
    auto first=read(key);
    if (!first || !Predicate(A::Current(*first)) || Execute(A::BuildClaim(other)) || read(other) ||
        !Predicate(A::Current(*first))) return false;
    // Unique owner prevents concurrent claim; failed claim must roll back
    // the provisional epoch row as well, allowing a later fresh claim.
    if (!Predicate("NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch WHERE claim_token=UNHEX('C05C0000000000000000000000000102'))")) return false;
    auto stale=*first; ++stale.revision;
    bool refused=false;
    try { (void)A::BuildRetirement(*first,false); } catch (std::invalid_argument const&) { refused=true; }
    if (!refused || Execute(A::BuildRetirement(stale,true)) || !Predicate(A::Current(*first)) ||
        !Execute(A::BuildRetirement(*first,true)) || !Predicate(A::Retired(*first)) || read(key)) return false;
    if (!Execute(A::BuildClaim(other))) return false;
    auto next=read(other);
    if (!next || next->epoch<=first->epoch || Predicate(A::Retired(*first)) ||
        Execute(A::BuildRetirement(*first,true)) || !Predicate(A::Current(*next))) return false;
    if (!Execute(A::BuildRetirement(*next,true)) || !Predicate(A::Retired(*next))) return false;
    Check(true,"Core durable admission adapter verifies exclusive exact claim and stale retirement refusal");
    return true;
}

// Candidate adapter + exact ordered login. The original admission ticket
// owns the GUID throughout claim, snapshot and synthetic attachment.
static bool ManagedOrderedLogin()
{
    using A=ManagedCharacterAdmissionSql;
    DurableClaimKey key{1220,1,"C05C0000000000000000000000000104"};
    DurableClaimKey wrong{1220,1,"C05C0000000000000000000000000105"};
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,9104);
    SessionLeases leases;
    auto permit=dispatcher.TryReserveAdmissionPreparation(key.guid,91041);
    if (!permit || !dispatcher.SubmitPrepared(*permit,A::BuildClaim(key))) return false;
    unsigned lateBuilt=0;
    auto late=dispatcher.Admit({key.guid},91042,[&](auto& tx)
    {
        ++lateBuilt;
        tx->Append("UPDATE characters SET money=750000 WHERE guid=1220 AND account=1 AND money=750000");
        return true;
    });
    auto poll=[&](Ticket ticket)
    {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            if (!dispatcher.Pump()) break;
            if (auto result=dispatcher.Recovery(ticket)) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RecoveryRequest>{};
    };
    auto claim=poll(permit->ticket);
    if (!late || !claim || lateBuilt || dispatcher.AcceptVerifiedOutcome(*claim,ReconciledOutcome::VerifiedCommit) ||
        dispatcher.AdvanceAdmissionSnapshot(*claim,[](Ticket){return std::future<void>{};})) return false;
    auto fence=std::make_shared<std::optional<DurableCharacterFence>>();
    if (!dispatcher.StartPurchaseReadback(*claim,PurchasePhaseProof::AdmissionClaimVerified,[key,wrong,fence]
    {
        auto done=std::make_shared<std::optional<bool>>();
        auto cb=std::make_shared<QueryCallback>(A::ReadClaim(key));
        cb->WithCallback([key,wrong,fence,done](QueryResult result)
        {
            // The row itself must identify the exact claim, not merely
            // match an externally supplied GUID or current revision.
            if (A::DecodeClaim(wrong,result)) { *done=false; return; }
            *fence=A::DecodeClaim(key,std::move(result));
            *done=bool(*fence);
        });
        return [cb,done]() -> std::optional<bool> { cb->InvokeIfReady(); return *done; };
    })) return false;
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<deadline && !dispatcher.HasVerifiedPurchaseReadback(*claim,PurchasePhaseProof::AdmissionClaimVerified))
    {
        if (!dispatcher.Pump() || lateBuilt) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!*fence || !dispatcher.HasVerifiedPurchaseReadback(*claim,PurchasePhaseProof::AdmissionClaimVerified)) return false;
    SessionIdentity id{key.guid,key.account,(*fence)->epoch};
    SnapshotIdentity snapshot{id,(*fence)->revision,permit->ticket};
    auto holder=Holder(key.guid);
    BoundLoginSnapshot binding;
    if (!holder || !leases.BeginLoad(id) ||
        !dispatcher.AdvanceAdmissionSnapshot(*claim,[&](Ticket ticket)->std::future<void>
        {
            if (ticket!=snapshot.queryTicket || !binding.Authorize(leases,{snapshot,true,true,true},holder)) return {};
            auto cb=CharacterDatabase.DelayQueryHolderSnapshotOnce(holder);
            return std::move(cb.m_future);
        })) return false;
    if (dispatcher.AdvanceAdmissionSnapshot(*claim,[](Ticket){return std::future<void>{};}) ||
        dispatcher.SubmitPrepared(*permit,A::BuildClaim(key))) return false;
    auto loaded=poll(permit->ticket);
    if (!loaded || lateBuilt || loaded->observation!=Observation::SnapshotFutureReady ||
        !holder->HasCompletedReadOnlySnapshot()) return false;
    // The post-snapshot owner check must be fresh. This fixture polls an
    // asynchronous query; no actual Player construction is performed.
    auto cb=A::ReadClaim(key);
    std::optional<DurableCharacterFence> current;
    cb.WithCallback([&](QueryResult result){current=A::DecodeClaim(key,std::move(result));});
    deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<deadline)
    {
        if (!dispatcher.Pump() || lateBuilt) return false;
        if (cb.InvokeIfReady()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!current || current->epoch!=id.epoch || current->revision!=snapshot.fence ||
        !binding.Complete(leases,*holder,true) ||
        !dispatcher.AcceptVerifiedSnapshot(*loaded,SnapshotDisposition::ReadyForOwner,true,true)) return false;
    auto delivery=dispatcher.TakeSnapshotDelivery(permit->ticket);
    if (!delivery || !dispatcher.Pump() || lateBuilt ||
        !leases.ConfirmPlayerAttached(snapshot,true,true) ||
        !dispatcher.CompleteSnapshotDelivery(*delivery,true)) return false;
    auto lateResult=poll(*late);
    if (!lateResult || lateBuilt!=1 || !dispatcher.AcceptVerifiedOutcome(*lateResult,ReconciledOutcome::VerifiedCommit)) return false;
    auto lateDelivery=dispatcher.TakeDelivery(*late);
    if (!lateDelivery || !dispatcher.CompleteDelivery(*lateDelivery,true) ||
        !dispatcher.CloseAdmission() || !dispatcher.Drained()) return false;
    Check(true,"durable claim and exact login snapshot retain one ordered ticket through attachment");
    return leases.BeginClose(id) && Execute(A::BuildRetirement(*current,true)) &&
        Predicate(A::Retired(*current)) && leases.Retire({id,1,true,true,true,true}) && leases.Drained();
}

static bool ManagedMoneySaveLifecycle()
{
    using A=ManagedCharacterAdmissionSql;
    using S=ManagedCharacterSaveSql;
    using O=MutationOutcome;
    DurableClaimKey key{1220,1,"C05C0000000000000000000000000106"};
    if (!Execute(A::BuildClaim(key))) return false;
    auto cb=A::ReadClaim(key);
    std::optional<DurableCharacterFence> fence;
    cb.WithCallback([&](QueryResult result){fence=A::DecodeClaim(key,std::move(result));});
    auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<until && !cb.InvokeIfReady())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!fence) return false;
    SessionLeases local;
    SessionIdentity id{key.guid,key.account,fence->epoch};
    SnapshotIdentity snapshot{id,1,1};
    if (!local.BeginLoad(id) || !local.AuthorizeSnapshot({snapshot,true,true,true}) ||
        !local.Admit({snapshot,true,true}) || !local.ConfirmPlayerAttached(snapshot,true,true)) return false;
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,9106);
    auto settle=[&](ManagedMoneySave const& s,O outcome,bool inject)
    {
        auto permit=dispatcher.TryReservePreparation({key.guid},s.saveId);
        if (!permit || !local.HoldSave(id,s.fence.revision,s.saveId,false) ||
            !local.HasOrdinarySaveHold(id,s.fence.revision,s.saveId) ||
            local.HasOrdinarySaveHold(id,s.fence.revision,s.saveId+1) ||
            local.HoldPurchase(id,s.fence.revision,s.saveId+2)) return false;
        auto tx=S::Build(s,outcome);
        if (inject) tx->Append("INSERT INTO harness_fail(guid) VALUES (1220)");
        if (!dispatcher.SubmitPrepared(*permit,std::move(tx))) return false;
        std::optional<RecoveryRequest> request;
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline && !request)
        {
            if (!dispatcher.Pump()) return false;
            request=dispatcher.Recovery(permit->ticket);
            if (!request) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!request) return false;
        // The injected failure tests atomic rollback. This fixture then
        // fences no effect through a separately reviewed transaction while
        // the original dispatcher lane stays held. No live Player.
        if (inject)
        {
            if (request->observation!=Observation::MissingAcknowledgement ||
                Predicate(S::Proof(s,O::VerifiedCommit)) || !Predicate(A::Current(s.fence)+" AND "+S::ExactMoney(s,s.before)) ||
                !Execute(S::Build(s,O::VerifiedNoEffect))) return false;
            outcome=O::VerifiedNoEffect;
        }
        std::optional<bool> proof;
        auto read=S::ReadProof(s,outcome);
        read.WithCallback([&](QueryResult row){proof=S::DecodeProof(std::move(row));});
        deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline && !read.InvokeIfReady())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        auto verified=outcome==O::VerifiedCommit?ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect;
        auto next=S::SettledFence(s);
        if (!proof.value_or(false) || !dispatcher.AcceptVerifiedOutcome(*request,verified)) return false;
        auto delivery=dispatcher.TakeDelivery(permit->ticket);
        if (!delivery || local.MayAdmitOrdinaryWork(id,next.revision) ||
            !local.ResolveSave({id,s.fence.revision,s.saveId,next.revision,outcome,true,true,true}) ||
            !dispatcher.CompleteDelivery(*delivery,true)) return false;
        return local.MayAdmitOrdinaryWork(id,next.revision) &&
            !Execute(S::Build(s,O::VerifiedCommit));
    };
    ManagedMoneySave first{*fence,91061,750000,760000};
    if (!settle(first,O::VerifiedCommit,false)) return false;
    ManagedMoneySave rejected{S::SettledFence(first),91062,760000,770000};
    if (!settle(rejected,O::VerifiedCommit,true)) return false;
    ManagedMoneySave restore{S::SettledFence(rejected),91063,760000,750000};
    if (!settle(restore,O::VerifiedCommit,false) ||
        !dispatcher.CloseAdmission() || !dispatcher.Drained()) return false;
    auto final=S::SettledFence(restore);
    Check(true,"managed money adapter commits exact save, fences failed save and rejects replay");
    // Fixture-only external detached/final-save proof; no full save tested.
    return local.BeginClose(id) && Execute(A::BuildRetirement(final,true)) &&
        Predicate(A::Retired(final)) && local.Retire({id,final.revision,true,true,true,true}) && local.Drained();
}

// Same coordinator instance drives admission, snapshot, money save and
// retirement with no blocking wait inside coordinator. Synthetic Player.
static bool ManagedCoordinatorLifecycle()
{
    using C=ManagedCharacterCoordinator;
    DurableClaimKey key{1220,1,"C05C0000000000000000000000000107"};
    DurableClaimKey wrong{1220,1,"C05C0000000000000000000000000108"};
    C coordinator(9107);
    auto holder=Holder(key.guid);
    auto wait=[&](C::State target)
    {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<deadline)
        {
            if (!coordinator.Pump()) return false;
            if (coordinator.Status(key.guid)==target) return true;
            if (coordinator.Status(key.guid)==C::State::Blocked) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    if (!holder || coordinator.BeginAdmission(key,91071,holder,false) ||
        !coordinator.BeginAdmission(key,91071,holder,true) ||
        coordinator.BeginAdmission(wrong,91072,Holder(key.guid),true) ||
        !wait(C::State::Ready) || coordinator.TakeReadySnapshot(wrong) ||
        coordinator.ConfirmAttachment(key,true,true)) return false;
    auto received=coordinator.TakeReadySnapshot(key);
    if (received!=holder || coordinator.TakeReadySnapshot(key) ||
        coordinator.ConfirmAttachment(key,true,false) ||
        !coordinator.ConfirmAttachment(key,true,true)) return false;
    auto first=coordinator.BeginMoneySave(key,91073);
    if (!first || coordinator.BeginMoneySave(key,91074)) return false;
    ManagedMoneySave save{*first,91073,750000,760000};
    auto altered=save; altered.saveId++;
    if (coordinator.SubmitMoneySave(altered) || !coordinator.SubmitMoneySave(save) ||
        coordinator.SubmitMoneySave(save) || !wait(C::State::SaveReady) ||
        coordinator.ConfirmMoneySave(key,false) || coordinator.BeginMoneySave(key,91074) ||
        !coordinator.ConfirmMoneySave(key,true)) return false;
    auto second=coordinator.BeginMoneySave(key,91074);
    if (!second || second->revision!=first->revision+1 ||
        !coordinator.SubmitMoneySave({*second,91074,760000,750000}) ||
        !wait(C::State::SaveReady) || !coordinator.ConfirmMoneySave(key,true)) return false;
    // Disposable fault injection: a failed preimage or final assertion
    // rolls back BOTH the owner revision and the quest/gold payload.
    auto current=*second; ++current.revision;
    auto rejectedFullSave=[&](ManagedFullSave const& plan)
    {
        auto tx=ManagedFullSaveSql::Begin(plan);
        tx->Append("UPDATE characters SET money=760000 WHERE guid=1220 AND account=1");
        tx->Append("INSERT INTO character_queststatus_rewarded (guid,quest,active) VALUES (1220,999991,1)");
        ManagedFullSaveSql::Finish(tx,plan);
        return !Execute(std::move(tx)) && !Predicate(ManagedFullSaveSql::Proof(plan)) &&
            Predicate(ManagedCharacterAdmissionSql::Current(current)+
                " AND EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"
                " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1220 AND quest=999991)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE save_id="+std::to_string(plan.saveId)+")");
    };
    if (!rejectedFullSave({*second,91079,750000,760000}) ||
        !rejectedFullSave({current,91080,750001,760000}) ||
        !rejectedFullSave({current,91081,750000,760001})) return false;
    auto full=coordinator.BeginFullSave(key,91076);
    if (!full) return false;
    std::string observation="1 1 11502 ";
    for (unsigned i=3;i<20;++i) observation+="0 ";
    ManagedFullSave fullPlan{*full,91076,750000,750000,observation,{}};
    auto malformed=fullPlan; malformed.bossObservation="1 2 "+observation;
    if (ManagedFullSaveSql::Valid(malformed) || full->revision!=second->revision+1 || coordinator.BeginPurchase(key,91077) ||
        coordinator.MatchesMoneySavePreparation(*full,91076) ||
        coordinator.SubmitMoneySave({*full,91076,750000,750000}) ||
        !coordinator.SubmitFullSave(fullPlan,[](CharacterDatabaseTransaction const& tx)
        {
            tx->Append("UPDATE characters SET money=750000 WHERE guid=1220 AND account=1");
            tx->Append("INSERT INTO character_queststatus_rewarded (guid,quest,active) VALUES (1220,999991,1)");
            return true;
        }) || !wait(C::State::FullSaveReady) ||
        !Predicate(ManagedFullSaveSql::Proof(fullPlan)+
            " AND EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1220 AND quest=999991 AND active=1)") ||
        Predicate(ManagedFullSaveSql::Proof({*full,91076,750000,750000})) ||
        coordinator.ConfirmMoneySave(key,true) || coordinator.ConfirmFullSave(*full,91077,750000,true) ||
        coordinator.ConfirmFullSave(*full,91076,750001,true) || coordinator.ConfirmFullSave(*full,91076,750000,false) ||
        !coordinator.ConfirmFullSave(*full,91076,750000,true) || coordinator.ConfirmFullSave(*full,91076,750000,true)) return false;
    auto cleanup=coordinator.BeginFullSave(key,91078);
    if (!cleanup || cleanup->revision!=full->revision+1 ||
        !coordinator.SubmitFullSave({*cleanup,91078,750000,750000},[](CharacterDatabaseTransaction const& tx)
        {
            tx->Append("DELETE FROM character_queststatus_rewarded WHERE guid=1220 AND quest=999991");
            return true;
        }) || !wait(C::State::FullSaveReady) ||
        !coordinator.ConfirmFullSave(*cleanup,91078,750000,true) ||
        !Predicate("NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1220 AND quest=999991)") ||
        coordinator.BeginRetirement(key,91075,false)) return false;
    // Free unlink / return to automatic. No mutation of gold or markers.
    auto preferenceFence=*cleanup; ++preferenceFence.revision;
    ManagedReferenceChange unlink{preferenceFence,91082,0,0,0,2};
    auto manual=unlink; manual.requestedMode=1;
    auto wrongPreference=unlink; wrongPreference.requestedMode=0;
    auto wrongOperation=unlink; ++wrongOperation.operation;
    auto wrongFence=unlink; ++wrongFence.fence.revision;
    if (coordinator.SubmitReferenceChange(manual) || !coordinator.SubmitReferenceChange(unlink) ||
        coordinator.SubmitReferenceChange(unlink) || coordinator.BeginPurchase(key,91083) ||
        coordinator.MatchesReferenceChangeDelivery(unlink) ||
        !wait(C::State::ReferenceReady) || !Predicate(ManagedReferenceChangeSql::Proof(unlink)) ||
        !coordinator.MatchesReferenceChangeDelivery(unlink) ||
        coordinator.MatchesReferenceChangeDelivery(wrongPreference) ||
        coordinator.MatchesReferenceChangeDelivery(wrongOperation) ||
        coordinator.MatchesReferenceChangeDelivery(wrongFence) ||
        coordinator.ConfirmReferenceChange(preferenceFence,91083,true) ||
        coordinator.ConfirmReferenceChange(preferenceFence,91082,false) ||
        !coordinator.ConfirmReferenceChange(preferenceFence,91082,true) ||
        coordinator.MatchesReferenceChangeDelivery(unlink)) return false;
    auto automaticFence=preferenceFence; ++automaticFence.revision;
    ManagedReferenceChange stale{automaticFence,91084,0,0,0,0};
    if (Execute(ManagedReferenceChangeSql::Build(stale)) || Predicate(ManagedReferenceChangeSql::Proof(stale))) return false;
    ManagedReferenceChange automatic{automaticFence,91085,1,2,0,0};
    if (!coordinator.SubmitReferenceChange(automatic) || !wait(C::State::ReferenceReady) ||
        !coordinator.ConfirmReferenceChange(automaticFence,91085,true) ||
        !Predicate(ManagedReferenceChangeSql::Proof(automatic)+
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1220 AND quest=999991)") ||
        !coordinator.BeginRetirement(key,91075,true) || !wait(C::State::Retired) ||
        !coordinator.ForgetRetired(key) || !coordinator.Drained()) return false;
    Check(true,"one managed coordinator drives exact login, money saves and retirement");
    return true;
}

// Both real candidate adapters use the same durable ownership row.
// The session is synthetic; do not interpret this as live Player coverage.
static bool SharedManagedPurchase(bool commit)
{
    namespace M=IndividualProgressionManagedPurchase;
    using A=ManagedCharacterAdmissionSql;
    using S=ManagedCharacterSaveSql;
    using O=MutationOutcome;
    uint32 guid=commit?1241:1242;
    uint64 op=commit?91101:91102;
    DurableClaimKey key{guid,1,commit?"C05C0000000000000000000000000111":"C05C0000000000000000000000000112"};
    if (!Execute(A::BuildClaim(key))) return false;
    auto cb=A::ReadClaim(key);
    std::optional<DurableCharacterFence> fence;
    cb.WithCallback([&](QueryResult row){fence=A::DecodeClaim(key,std::move(row));});
    auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now()<until && !cb.InvokeIfReady())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!fence) return false;
    ManagedMoneySave prior{*fence,op+1000,40000000,39000000};
    if (!Execute(S::Build(prior,O::VerifiedCommit)) || !Predicate(S::Proof(prior,O::VerifiedCommit))) return false;
    auto original=S::SettledFence(prior);
    M::Plan p{original,{op,guid,1,original.epoch,P::Service::Tbc,7,7,0,0,0,1,1,25000000},
        {guid,1,39000000,127,0,0,true,"0 0 0 1 0 0 0 0 "},1800000000};
    auto expected=P::ExpectedAfter(p.quote,p.before,p.purchaseEpoch);
    if (!expected || !M::Valid(p)) return false;
    auto wrong=p; ++wrong.fence.epoch;
    if (M::Valid(wrong)) return false;
    TransactionDispatcher<decltype(CharacterDatabase)> dispatcher(CharacterDatabase,op);
    SessionLeases local;
    SessionIdentity id{guid,1,original.epoch};
    SnapshotIdentity snap{id,original.revision,1};
    if (!local.BeginLoad(id) || !local.AuthorizeSnapshot({snap,true,true,true}) ||
        !local.Admit({snap,true,true}) || !local.ConfirmPlayerAttached(snap,true,true)) return false;
    auto permit=dispatcher.TryReservePurchasePreparation({guid},op);
    if (!permit || !local.HoldPurchase(id,original.revision,op) ||
        !dispatcher.SubmitPrepared(*permit,M::Reserve(p))) return false;
    auto poll=[&](Ticket ticket)
    {
        auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<end)
        {
            if (!dispatcher.Pump()) break;
            if (auto proof=dispatcher.Recovery(ticket)) return proof;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RecoveryRequest>{};
    };
    auto verify=[&](RecoveryRequest const& req,PurchasePhaseProof kind,std::string predicate)
    {
        if (!dispatcher.StartPurchaseReadback(req,kind,[predicate=std::move(predicate)]
        {
            auto proof=std::make_shared<std::optional<bool>>();
            auto query=std::make_shared<QueryCallback>(CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)));
            query->WithCallback([proof](QueryResult row){*proof=S::DecodeProof(std::move(row));});
            return [query,proof]() -> std::optional<bool> { query->InvokeIfReady(); return *proof; };
        })) return false;
        auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<end)
        {
            if (!dispatcher.Pump()) return false;
            if (dispatcher.HasVerifiedPurchaseReadback(req,kind)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    auto req=poll(permit->ticket);
    if (!req || !verify(*req,PurchasePhaseProof::ReservationVerified,M::Reserved(p))) return false;
    auto reservedFence=original; ++reservedFence.revision;
    ManagedMoneySave blocked{reservedFence,op+2000,p.before.money,40000000};
    if (local.HoldSave(id,original.revision,blocked.saveId,false) || Execute(S::Build(blocked,O::VerifiedCommit)) ||
        !Predicate(M::Reserved(p))) return false;
    auto effect=dispatcher.AdvancePurchasePhase(*req,PurchasePhaseProof::ReservationVerified);
    if (!effect) return false;
    auto tx=M::Apply(p);
    if (!commit) tx->Append(StringFormat("INSERT INTO harness_fail(guid) VALUES ({})",guid));
    if (!dispatcher.SubmitPrepared(*effect,std::move(tx))) return false;
    req=poll(permit->ticket);
    auto outcome=commit?P::Outcome::VerifiedCommit:P::Outcome::VerifiedNoEffect;
    auto observed=commit?PurchasePhaseProof::EffectObservedCommit:PurchasePhaseProof::EffectNoEffectCandidate;
    if (!req || !verify(*req,observed,commit?M::Committed(p):M::Reserved(p)+" AND NOT ("+M::Committed(p)+")")) return false;
    auto settle=dispatcher.AdvancePurchasePhase(*req,observed);
    if (!settle) return false;
    if (!commit)
    {
        if (!dispatcher.SubmitPrepared(*settle,M::FenceRejected(p))) return false;
        req=poll(permit->ticket);
        if (!req || !verify(*req,PurchasePhaseProof::RejectionFenced,M::Rejected(p)) ||
            Execute(M::Apply(p))) return false;
        settle=dispatcher.AdvancePurchasePhase(*req,PurchasePhaseProof::RejectionFenced);
    }
    auto ownerOutcome=commit?O::VerifiedCommit:O::VerifiedNoEffect;
    if (!settle || !local.ClaimPurchaseReconciliation(id,original.revision,op) ||
        !local.CompletePurchaseReconciliation(id,original.revision,op,ownerOutcome) ||
        !dispatcher.SubmitPrepared(*settle,M::Settle(p,outcome,true))) return false;
    req=poll(permit->ticket);
    if (!req || !verify(*req,commit?PurchasePhaseProof::SettlementCommit:PurchasePhaseProof::SettlementNoEffect,M::Settled(p,outcome)) ||
        !dispatcher.AcceptVerifiedOutcome(*req,commit?ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect)) return false;
    auto delivery=dispatcher.TakeDelivery(permit->ticket);
    auto settled=original; settled.revision+=commit?3:2;
    if (!delivery || !local.ResolvePurchase({id,original.revision,op,settled.revision,ownerOutcome,true,true,true}) ||
        !dispatcher.CompleteDelivery(*delivery,true) || !dispatcher.CloseAdmission() || !dispatcher.Drained()) return false;
    ManagedMoneySave stale{original,op+3000,p.before.money,40000000};
    if (Execute(S::Build(stale,O::VerifiedCommit)) || Execute(M::Apply(p)) ||
        !Predicate(M::Settled(p,outcome))) return false;
    auto result=commit?*expected:p.before;
    ManagedMoneySave later{settled,op+4000,result.money,result.money+10000};
    if (!local.HoldSave(id,settled.revision,later.saveId,false) || !Execute(S::Build(later,O::VerifiedCommit)) ||
        !Predicate(S::Proof(later,O::VerifiedCommit))) return false;
    auto final=S::SettledFence(later);
    result.money=later.requested;
    if (!Predicate(M::Detail::SnapshotPredicate(result)) ||
        !local.ResolveSave({id,settled.revision,later.saveId,final.revision,O::VerifiedCommit,true,true,true}) ||
        !local.BeginClose(id) || !Execute(A::BuildRetirement(final,true)) ||
        !Predicate(A::Retired(final)) || !local.Retire({id,final.revision,true,true,true,true}) || !local.Drained()) return false;
    Check(true,commit?"shared Core fence: TBC payment and later money save":"shared Core fence: rejected payment and later money save");
    return true;
}

static bool CoordinatorPurchase(bool commit)
{
    namespace M=IndividualProgressionManagedPurchase;
    using C=ManagedCharacterCoordinator;
    using O=MutationOutcome;
    uint32 guid=commit?1243:1244;
    uint64 op=commit?91201:91202;
    DurableClaimKey key{guid,1,commit?"C05C0000000000000000000000000121":"C05C0000000000000000000000000122"};
    C c(op);
    auto wait=[&](C::State target)
    {
        auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (std::chrono::steady_clock::now()<end)
        {
            if (!c.Pump() || c.Status(guid)==C::State::Blocked) return false;
            if (c.Status(guid)==target) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    ManagedSessionAttachment initial{std::make_shared<ManagedSessionToken const>(),1};
    ManagedSessionAttachment wrongSession{std::make_shared<ManagedSessionToken const>(),1};
    auto attached=initial; ++attached.generation;
    // Both synthetic characters belong to account 1. A second native
    // admission must refuse before reserving another lane for that account.
    DurableClaimKey sameAccount{commit?1244u:1243u,1,"C05C0000000000000000000000000991"};
    if (!c.BeginAdmission(key,op+1000,Holder(guid),true,initial) ||
        c.BeginAdmission(sameAccount,op+1001,Holder(sameAccount.guid),true,wrongSession) ||
        c.Status(sameAccount.guid) || !wait(C::State::Ready) ||
        c.TakeReadySnapshot(key) || c.TakeReadySnapshot(key,wrongSession) || !c.TakeReadySnapshot(key,initial) ||
        c.ConfirmAttachment(key,true,true,initial) || c.ConfirmAttachment(key,true,true) ||
        !c.ConfirmAttachment(key,true,true,attached)) return false;
    auto f=c.BeginPurchase(key,op);
    if (!f || !c.MatchesSessionAttachment(*f,attached) || c.MatchesSessionAttachment(*f,initial) ||
        c.MatchesSessionAttachment(*f,wrongSession) || c.BeginMoneySave(key,op+2000) || c.BeginRetirement(key,op+3000,true)) return false;
    M::Plan p{*f,{op,guid,1,f->epoch,P::Service::Tbc,7,7,0,0,0,1,1,25000000},
        {guid,1,40000000,127,0,0,true,"0 0 0 1 0 0 0 0 "},1800000000};
    if (!c.SubmitPurchase(M::CoordinatorSql(p)) || !wait(C::State::PurchaseReserved) ||
        !c.MatchesPurchasePlan(M::CoordinatorSql(p)) ||
        c.DecideReservedPurchase(key,op+1,true) || c.TakePurchaseResult(key,op) ||
        !c.DecideReservedPurchase(key,op,commit) || !wait(C::State::PurchaseReconcile)) return false;
    auto wrongPlan=M::CoordinatorSql(p);
    wrongPlan.committed+=" AND 0";
    if (c.MatchesPurchasePlan(wrongPlan) || !c.MatchesPurchasePlan(M::CoordinatorSql(p))) return false;
    auto expected=commit?O::VerifiedCommit:O::VerifiedNoEffect;
    if (c.PurchaseReconciliationOutcome(key,op)!=expected || c.BeginMoneySave(key,op+2000) ||
        c.TakePurchaseResult(key,op) || !c.ReconcilePurchase(key,op,[&](SessionLeases& l,O o)
        {
            SessionIdentity id{guid,1,f->epoch};
            return o==expected && l.ClaimPurchaseReconciliation(id,f->revision,op) &&
                l.CompletePurchaseReconciliation(id,f->revision,op,o);
        }) || !wait(C::State::PurchaseSettled) || c.BeginMoneySave(key,op+2000) ||
        c.TakePurchaseResult(key,op)!=expected || c.TakePurchaseResult(key,op)) return false;
    auto next=c.BeginMoneySave(key,op+2000);
    auto after=P::ExpectedAfter(p.quote,p.before,p.purchaseEpoch);
    if (!next || !after || next->revision!=f->revision+(commit?3:2) ||
        !c.MatchesSessionAttachment(*next,attached) || c.MatchesSessionAttachment(*next,initial) ||
        c.MatchesSessionAttachment(*next,wrongSession) || c.MatchesMoneySavePreparation(*f,op+2000) ||
        c.MatchesMoneySavePreparation(*next,op+2001) || !c.MatchesMoneySavePreparation(*next,op+2000)) return false;
    auto balance=commit?after->money:p.before.money;
    if (!c.SubmitMoneySave({*next,op+2000,balance,balance+10000}) ||
        c.MatchesMoneySavePreparation(*next,op+2000) || !wait(C::State::SaveReady) ||
        c.MatchesMoneySaveDelivery(*f,op+2000,balance+10000) ||
        c.MatchesMoneySaveDelivery(*next,op+2001,balance+10000) ||
        c.MatchesMoneySaveDelivery(*next,op+2000,balance) ||
        !c.MatchesMoneySaveDelivery(*next,op+2000,balance+10000) ||
        !c.ConfirmMoneySave(key,true) || c.MatchesMoneySaveDelivery(*next,op+2000,balance+10000)) return false;
    auto result=commit?*after:p.before; result.money=balance+10000;
    if (!Predicate(M::Detail::SnapshotPredicate(result)) ||
        c.BeginRetirement(key,op+3000,true)) return false;

    // A money save is not a final save. Exercise the exact final
    // receipt/closing/detachment contract with a synthetic offline
    // payload, NOT a claim about actual Player serialization or logout.
    auto current=c.ReadAttachedFence(guid,1,attached);
    if (!current || current->revision!=next->revision+1 ||
        c.BeginFinalFullSave(*current,op+3000,wrongSession,true) ||
        c.BeginFinalFullSave(*current,op+3000,attached,false)) return false;
    auto final=c.BeginFinalFullSave(*current,op+3000,attached,true);
    if (!final || c.BeginMoneySave(key,op+5000) ||
        !c.Leases().HasFinalSaveHold({guid,1,final->epoch},final->revision,op+3000)) return false;
    ManagedFullSave saved{*final,op+3000,result.money,result.money};
    if (!c.SubmitFullSave(saved,[&](CharacterDatabaseTransaction const& tx)
        {
            tx->Append(StringFormat("UPDATE characters SET online=0 WHERE guid={} AND account=1",guid));
            return true;
        }) || !wait(C::State::FullSaveReady) ||
        !Predicate(ManagedFullSaveSql::Proof(saved,false,true)) ||
        Predicate(ManagedFullSaveSql::Receipt(saved,false)) ||
        c.ConfirmFullSave(*final,op+3000,result.money,true)) return false;
    auto detached=attached; ++detached.generation;
    if (c.ConfirmFinalFullSaveDetached(*final,op+3000,attached,true) ||
        c.ConfirmFinalFullSaveDetached(*final,op+3001,detached,true) ||
        c.ConfirmFinalFullSaveDetached(*final,op+3000,detached,false) ||
        !c.ConfirmFinalFullSaveDetached(*final,op+3000,detached,true) ||
        c.Status(guid)!=C::State::Closing || c.BeginMoneySave(key,op+5000)) return false;
    auto settled=*final; ++settled.revision;
    // The exact saved final receipt is not an ordinary receipt, even
    // with identical owner, balance and offline state. Recovery guard
    // construction is tested here without applying a recovery mutation.
    if (ManagedFullSaveSql::Receipt(saved,true)==ManagedFullSaveSql::Receipt(saved,false) ||
        ManagedFullSaveSql::StoppedFinalRecoveryGuard(saved).empty()) return false;
    if (!c.Leases().HasCommittedFinalSave({guid,1,settled.epoch},settled.revision) ||
        c.BeginFinalFullSaveRetirement(*final,op+3000,op+4000,detached,true) ||
        c.BeginFinalFullSaveRetirement(settled,op+3001,op+4000,detached,true) ||
        c.BeginFinalFullSaveRetirement(settled,op+3000,op+4000,attached,true) ||
        c.BeginFinalFullSaveRetirement(settled,op+3000,op+4000,detached,false) ||
        !c.BeginFinalFullSaveRetirement(settled,op+3000,op+4000,detached,true) ||
        !wait(C::State::Retired) || !Predicate(ManagedFullSaveSql::FinalRetirementProof(saved)) ||
        !c.ForgetRetired(key) || !c.Drained()) return false;
    return Predicate(M::Detail::SnapshotPredicate(result));
}

static bool ExclusiveExpansionPurchase(bool wrath)
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    auto const guid=wrath?1252u:1251u;
    auto const stage=uint8_t(wrath?13:7);
    P::Quote quote{wrath?9252u:9251u,guid,1,9999,wrath?P::Service::Wrath:P::Service::Tbc,
        stage,stage,0,0,0,1,1,wrath?75000000u:25000000u};
    P::Snapshot before{guid,1,wrath?100000000u:40000000u,P::StageBit(stage),0,0,true,
        wrath?"1 0 0 1 25000000 1799999999 0 0 ":"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(quote,before,1800000000);
    if (!after) return false;
    X::Plan plan{quote,before,*after,1800000000};
    if (!X::Valid(plan) || Predicate(X::Fresh(plan)) ||
        X::ReadPendingCommittedExpansion(guid,1) ||
        !MayLoadWithoutPendingPurchase(guid,true) ||
        !MayLoadWithoutPendingPurchase(guid,false) ||
        MayLoadWithoutPendingPurchase(0,false)) return false;
    // Only Busy may be repeated: no SQL was attempted. No replay on
    // missing acknowledgement. All owner state here is synthetic fixture.
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    // Raw marker alone is insufficient. Separate synthetic audit proof
    // from ordinary reference authorization.
    if (attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected) return false;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append(Acore::StringFormat(
        "INSERT INTO ip_alt_legacy_authorization"
        "(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES ({},1,{},0,'SYNTHETIC-EXPANSION-FIXTURE',1,1800000000)",guid,static_cast<unsigned>(stage)));
    if (!Execute(seed) || attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected) return false;
    auto approve=CharacterDatabase.BeginTransaction();
    approve->Append(Acore::StringFormat(
        "UPDATE ip_alt_legacy_authorization SET earned_final_mask={},revision=2 WHERE character_guid={}",
        wrath?2:1,guid));
    if (!Execute(approve) || !Predicate(X::Fresh(plan))) return false;
    auto revoke=CharacterDatabase.BeginTransaction();
    revoke->Append(Acore::StringFormat("UPDATE ip_alt_legacy_authorization SET revoked=1,revision=3 WHERE character_guid={}",guid));
    if (!Execute(revoke) || attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected) return false;
    auto restore=CharacterDatabase.BeginTransaction();
    restore->Append(Acore::StringFormat("UPDATE ip_alt_legacy_authorization SET revoked=0,revision=4 WHERE character_guid={}",guid));
    if (!Execute(restore) || !Predicate(X::Fresh(plan))) return false;
    if (!wrath)
    {
        auto rewarded=CharacterDatabase.BeginTransaction();
        rewarded->Append(Acore::StringFormat("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES ({},10259,1)",guid));
        if (!Execute(rewarded) || attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected) return false;
        auto remove=CharacterDatabase.BeginTransaction();
        remove->Append(Acore::StringFormat("DELETE FROM character_queststatus_rewarded WHERE guid={} AND quest=10259",guid));
        if (!Execute(remove) || !Predicate(X::Fresh(plan))) return false;
    }
    else
    {
        auto unpaid=plan;
        unpaid.before.expansionRaw="0 0 0 1 0 0 0 0 ";
        auto invalidAfter=P::ExpectedAfter(unpaid.quote,unpaid.before,unpaid.purchaseEpoch);
        if (!invalidAfter) return false;
        unpaid.after=*invalidAfter;
        if (X::Valid(unpaid)) return false;
    }
    // Wrong preimage is rejected without touching gold or receipt.
    auto stale=plan;
    ++stale.before.money;
    ++stale.after.money;
    if (attempt([&]{return X::Submit(stale);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Fresh(plan))) return false;
    if (attempt([&]{return X::Submit(plan);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Effect(plan)) || Predicate(X::Settled(plan)) ||
        MayLoadWithoutPendingPurchase(guid,true) ||
        MayLoadWithoutPendingPurchase(guid,false) ||
        !MayLoadWithoutPendingPurchase(1220,true)) return false;
    if (attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Effect(plan))) return false;
    // Recover from the durable journal without supplying the original plan.
    // Synthetic test owns the fixture; no real session admission is implied.
    auto recovered=X::ReadPendingCommittedExpansion(guid,1);
    if (!recovered || !P::SameQuote(recovered->quote,plan.quote) ||
        !P::SameSnapshot(recovered->before,plan.before) ||
        !P::SameSnapshot(recovered->after,plan.after) ||
        recovered->purchaseEpoch!=plan.purchaseEpoch ||
        X::ReadPendingCommittedExpansion(guid,2)) return false;
    bool refused=false;
    try { (void)X::Settlement(*recovered,false); }
    catch (std::invalid_argument const&) { refused=true; }
    if (!refused || !Predicate(X::Effect(plan))) return false;
    if (attempt([&]{return X::Finish(*recovered,true);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Settled(plan)) || Predicate(X::Effect(plan)) ||
        X::ReadPendingCommittedExpansion(guid,1) ||
        !MayLoadWithoutPendingPurchase(guid,true) ||
        !MayLoadWithoutPendingPurchase(guid,false)) return false;
    if (attempt([&]{return X::Submit(plan);})!=X::Result::PreconditionRejected ||
        attempt([&]{return X::Finish(plan,true);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Settled(plan))) return false;
    // Remove only this synthetic authorization for later independent
    // reference tests. A completed expansion receipt remains valid.
    auto clearAudit=CharacterDatabase.BeginTransaction();
    clearAudit->Append(Acore::StringFormat("DELETE FROM ip_alt_legacy_authorization WHERE character_guid={}",guid));
    return Execute(clearAudit) && Predicate(X::Settled(plan));
}

// Exercise the exact free reference CAS used by the runtime callback.
bool ExclusiveFreeReference()
{
    namespace R=Acore::CharacterWriteOrdering::ExclusiveReferencePreference;
    auto const guid=1251u,account=1u;
    auto read=[&](uint8 mode){return R::Decode(guid,account,mode,CharacterDatabase.Query(R::ReadSql(guid,account)));};
    auto attempt=[](R::Plan const& p)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=R::Submit(p);
            if (result!=R::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return R::Result::Busy;
    };
    auto initialize=[](R::Plan const& p)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=R::InitializeDefault(p);
            if (result!=R::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return R::Result::Busy;
    };
    auto first=read(0);
    if (!first || first->priorRevision!=0 ||
        initialize(*first)!=R::Result::VerifiedCommit ||
        !Predicate(R::Saved(*first)) ||
        initialize(*first)!=R::Result::PreconditionRejected) return false;
    auto second=read(2);
    if (!second || second->priorRevision!=1 || second->priorMode!=0 ||
        attempt(*second)!=R::Result::VerifiedCommit ||
        !Predicate(R::Saved(*second)) ||
        attempt(*first)!=R::Result::PreconditionRejected ||
        attempt(*second)!=R::Result::PreconditionRejected) return false;
    auto third=read(0);
    if (!third || third->priorMode!=2 || third->priorRevision!=2 ||
        initialize(*third)!=R::Result::PreconditionRejected ||
        !Predicate(R::Saved(*second)) ||
        attempt(*third)!=R::Result::VerifiedCommit ||
        !Predicate(R::Saved(*third))) return false;
    auto bad=*third;
    bad.requestedMode=1;
    if (attempt(bad)!=R::Result::PreconditionRejected) return false;
    return !R::Decode(guid,2,0,CharacterDatabase.Query(R::ReadSql(guid,2))) &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1251 AND account=1 AND money=15000000)"
            " AND EXISTS (SELECT 1 FROM character_settings WHERE guid=1251 AND source='ip_paid_expansion'"
            " AND data='1 0 0 1 25000000 1800000000 0 0 ')");
}

// Same-account reference provenance and useful NPC checks are synthetic
// fixture assumptions, not runtime eligibility certification.
bool ExclusiveTravelPurchase()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    P::Quote q{9253,1251,1,9999,P::Service::Travel,7,7,13,1252,3,2,1,500000};
    P::Snapshot before{1251,1,15000000,P::StageBit(7),0,0,true,
        "1 0 0 1 25000000 1800000000 0 0 "};
    auto after=P::ExpectedAfter(q,before,1800000001);
    if (!after) return false;
    X::Plan p{q,before,*after,1800000001};
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    // Raw stage 13 alone cannot authorize the reference, even with the
    // correct saved preference. Only synthetic audit data in this fixture.
    if (!X::Valid(p) || Predicate(X::Fresh(p)) ||
        attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected ||
        X::ReadSettledTravelOperation(1251,1)) return false;
    auto audit=CharacterDatabase.BeginTransaction();
    audit->Append("INSERT INTO ip_alt_legacy_authorization"
        "(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1252,1,13,2,'SYNTHETIC-REFERENCE-FIXTURE',1,1800000000)");
    if (!Execute(audit) || !Predicate(X::Fresh(p))) return false;
    auto revoke=CharacterDatabase.BeginTransaction();
    revoke->Append("UPDATE ip_alt_legacy_authorization SET revoked=1,revision=2 WHERE character_guid=1252");
    if (!Execute(revoke) || attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected)
        return false;
    auto restore=CharacterDatabase.BeginTransaction();
    restore->Append("UPDATE ip_alt_legacy_authorization SET revoked=0,revision=3 WHERE character_guid=1252");
    if (!Execute(restore) || !Predicate(X::Fresh(p))) return false;
    auto stale=p;
    --stale.quote.referenceVersion;
    if (attempt([&]{return X::Submit(stale);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Fresh(p))) return false;
    auto wrong=p;
    wrong.quote.referenceGuid=4294967294u;
    if (attempt([&]{return X::Submit(wrong);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Fresh(p))) return false;
    if (attempt([&]{return X::Submit(p);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Effect(p)) || X::ReadPendingCommittedExpansion(1251,1) ||
        X::ReadSettledTravelOperation(1251,1) ||
        MayLoadWithoutPendingPurchase(1251,false)) return false;
    auto recovered=X::ReadPendingCommittedTravel(1251,1);
    if (!recovered || !P::SameQuote(recovered->quote,q) ||
        !P::SameSnapshot(recovered->before,before) ||
        !P::SameSnapshot(recovered->after,*after) ||
        X::ReadPendingCommittedTravel(1251,2)) return false;
    // Test the exact startup-only SQL fence: neither a live-owner refusal
    // nor a persisted online flag may release the retained operation.
    if (X::FinishOfflineRecovery(*recovered,false)!=X::Result::PreconditionRejected ||
        !Predicate(X::Effect(p))) return false;
    auto online=CharacterDatabase.BeginTransaction();
    online->Append("UPDATE characters SET online=1 WHERE guid=1251");
    if (!Execute(online) ||
        attempt([&]{return X::FinishOfflineRecovery(*recovered,true);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Effect(p))) return false;
    if (X::InspectOfflineRecovery(1251,1).state!=X::OfflineRecoveryState::Unverified) return false;
    auto offline=CharacterDatabase.BeginTransaction();
    offline->Append("UPDATE characters SET online=0 WHERE guid=1251");
    if (!Execute(offline)) return false;
    auto inspection=X::InspectOfflineRecovery(1251,1);
    if (inspection.state!=X::OfflineRecoveryState::CommittedEffect || !inspection.plan ||
        !P::SameQuote(inspection.plan->quote,q) || !P::SameSnapshot(inspection.plan->after,*after) ||
        X::InspectOfflineRecovery(1251,2).state!=X::OfflineRecoveryState::Unverified)
        return false;
    if (attempt([&]{return X::FinishOfflineRecovery(*recovered,true);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Settled(p)) || X::ReadPendingCommittedTravel(1251,1) ||
        X::InspectOfflineRecovery(1251,1).state!=X::OfflineRecoveryState::Unverified ||
        X::ReadSettledTravelOperation(1251,1)!=9253 || X::ReadSettledTravelOperation(1251,2) ||
        !MayLoadWithoutPendingPurchase(1251,false) ||
        attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected) return false;
    return Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1251 AND money=14500000)"
        " AND EXISTS (SELECT 1 FROM character_settings WHERE guid=1251 AND source='ip_paid_expansion'"
        " AND data='1 0 0 1 25000000 1800000000 0 0 ')"
        " AND EXISTS (SELECT 1 FROM ip_alt_travel WHERE buyer_guid=1251 AND operation_id=9253 AND version=1)"
        " AND EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid=1251 AND revision=3 AND mode=0)");
}

// Synthetic exclusively owned test buyer. Reference eligibility and
// actual player/quest recovery are NOT asserted by this database fixture.
bool ExclusiveVanillaPurchase()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)"
        " VALUES (1253,1,'AltTest1253',1,1,0,60,50000000,'',0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES (1253,'ip_paid_expansion','0 0 0 1 0 0 0 0 ')");
    seed->Append("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision) VALUES (1253,1,1252,1)");
    if (!Execute(seed) || X::HasSettledPurchasedVanillaFinal(1253,1) ||
        X::HasSettledPurchasedVanillaFinal(1251,1)) return false;
    P::Snapshot before{1253,1,50000000,0,0,0,true,"0 0 0 1 0 0 0 0 "};
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    for (bool bundle : {false,true})
    {
        auto tariff=IndividualProgressionAltTariff::MakeQuote(bundle?1:0,7,
            bundle?IndividualProgressionAltTariff::Kind::Complete:IndividualProgressionAltTariff::Kind::Next);
        if (!tariff) return false;
        P::Quote q{bundle?9255u:9254u,1253,1,9999,bundle?P::Service::Complete:P::Service::NextTier,
            tariff->start,tariff->target,7,1252,1,bundle?2u:1u,1,tariff->total};
        auto after=P::ExpectedAfter(q,before,1800000002);
        if (!after) return false;
        X::Plan p{q,before,*after,1800000002};
        if (!X::Valid(p) || !Predicate(X::Fresh(p))) return false;
        // Audit ceiling below the quoted target must never be sufficient.
        auto lower=CharacterDatabase.BeginTransaction();
        lower->Append("UPDATE ip_alt_legacy_authorization SET ceiling=6,earned_final_mask=0,revision=revision+1 WHERE character_guid=1252");
        if (!Execute(lower) || attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected) return false;
        auto restore=CharacterDatabase.BeginTransaction();
        restore->Append("UPDATE ip_alt_legacy_authorization SET ceiling=13,earned_final_mask=2,revision=revision+1 WHERE character_guid=1252");
        if (!Execute(restore) || !Predicate(X::Fresh(p))) return false;
        auto stale=p;
        ++stale.quote.referenceVersion;
        if (attempt([&]{return X::Submit(stale);})!=X::Result::PreconditionRejected ||
            !Predicate(X::Fresh(p))) return false;
        // An unfinished hidden marker must not be silently converted.
        auto active=CharacterDatabase.BeginTransaction();
        active->Append(Acore::StringFormat("INSERT INTO character_queststatus(guid,quest,status,explored,timer)"
            " VALUES (1253,{},3,0,0)",66001u+q.start));
        if (!Execute(active) ||
            attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected) return false;
        auto clear=CharacterDatabase.BeginTransaction();
        clear->Append(Acore::StringFormat("DELETE FROM character_queststatus WHERE guid=1253 AND quest={}",66001u+q.start));
        if (!Execute(clear) || !Predicate(X::Fresh(p))) return false;
        if (attempt([&]{return X::Submit(p);})!=X::Result::VerifiedCommit ||
            !Predicate(X::Effect(p)) || MayLoadWithoutPendingPurchase(1253,false) ||
            X::ReadPendingCommittedTravel(1253,1) || X::ReadPendingCommittedExpansion(1253,1) ||
            X::HasSettledPurchasedVanillaFinal(1253,1)) return false;
        auto recovered=X::ReadPendingCommittedVanilla(1253,1);
        if (!recovered || !P::SameQuote(recovered->quote,q) ||
            !P::SameSnapshot(recovered->before,before) || !P::SameSnapshot(recovered->after,*after) ||
            X::ReadPendingCommittedVanilla(1253,2)) return false;
        if (attempt([&]{return X::FinishOfflineRecovery(*recovered,true);})!=X::Result::VerifiedCommit ||
            !Predicate(X::Settled(p)) || !MayLoadWithoutPendingPurchase(1253,false) ||
            attempt([&]{return X::Submit(p);})!=X::Result::PreconditionRejected) return false;
        if (X::HasSettledPurchasedVanillaFinal(1253,1)!=bundle ||
            X::HasSettledPurchasedVanillaFinal(1253,2)) return false;
        before=*after;
    }
    // 150g then 3000g * 1.15 = 3450g; total 3600g. No stage 8.
    if (!X::HasSettledPurchasedVanillaFinal(1253,1)) return false;
    if (!(before.money==14000000 && before.rewardedMarkers==127 &&
        before.purchasedMarkers==127 &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1253 AND money=14000000)"
            " AND (SELECT COUNT(*) FROM ip_alt_purchased_milestone WHERE buyer_guid=1253 AND operation_id=9254)=1"
            " AND (SELECT COUNT(*) FROM ip_alt_purchased_milestone WHERE buyer_guid=1253 AND operation_id=9255)=6"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1253 AND quest=66008)"
            " AND EXISTS (SELECT 1 FROM character_settings WHERE guid=1253 AND source='ip_paid_expansion'"
            " AND data='0 0 0 1 0 0 0 0 ')"))) return false;
    // Legitimate later spending/unlinking must not invalidate historical E1.
    auto later=CharacterDatabase.BeginTransaction();
    later->Append("UPDATE characters SET money=13900000 WHERE guid=1253");
    later->Append("UPDATE ip_alt_reference SET mode=2,reference_guid=NULL,revision=2 WHERE buyer_guid=1253");
    if (!Execute(later) || !X::HasSettledPurchasedVanillaFinal(1253,1)) return false;
    // Synthetic contradictory current marker: history alone cannot sell TBC.
    auto contradiction=CharacterDatabase.BeginTransaction();
    contradiction->Append("DELETE FROM character_queststatus_rewarded WHERE guid=1253 AND quest=66007");
    return Execute(contradiction) && !X::HasSettledPurchasedVanillaFinal(1253,1);
}

bool AuditedLegacyEligibility()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    // Existing raw stage7 fixture is not automatically authorized.
    if (X::ReadLegacyAuthorization(1251,1) ||
        X::HasAuthorizedLegacyFinal(1251,1,false)) return false;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO ip_alt_legacy_authorization"
        "(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1251,1,7,0,'SYNTHETIC-FIXTURE-ONLY',1,1800000000)");
    if (!Execute(seed)) return false;
    auto proof=X::ReadLegacyAuthorization(1251,1);
    if (!proof || proof->ceiling!=7 || proof->earnedFinalMask ||
        X::HasAuthorizedLegacyFinal(1251,1,false) ||
        X::ReadLegacyAuthorization(1251,2)) return false;
    auto approve=CharacterDatabase.BeginTransaction();
    approve->Append("UPDATE ip_alt_legacy_authorization SET earned_final_mask=1,revision=2 WHERE character_guid=1251");
    if (!Execute(approve) || !X::HasAuthorizedLegacyFinal(1251,1,false) ||
        X::HasAuthorizedLegacyFinal(1251,1,true)) return false;
    namespace R=Acore::CharacterWriteOrdering::ExclusiveReferencePreference;
    auto choice=R::Decode(1253,1,1,CharacterDatabase.Query(R::ReadSql(1253,1)),1251,2);
    if (!choice || !R::Valid(*choice)) return false;
    auto attempt=[](R::Plan const& p)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=R::Submit(p);
            if (result!=R::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return R::Result::Busy;
    };
    auto stale=*choice;
    stale.authorizationRevision=1;
    if (attempt(stale)!=R::Result::PreconditionRejected ||
        !Predicate(R::Fresh(*choice))) return false;
    auto self=*choice;
    self.requestedReference=1253;
    if (attempt(self)!=R::Result::PreconditionRejected ||
        attempt(*choice)!=R::Result::VerifiedCommit ||
        !Predicate(R::Saved(*choice)) ||
        attempt(*choice)!=R::Result::PreconditionRejected) return false;
    auto revoke=CharacterDatabase.BeginTransaction();
    revoke->Append("UPDATE ip_alt_legacy_authorization SET revoked=1,revision=3 WHERE character_guid=1251");
    if (!Execute(revoke) || X::ReadLegacyAuthorization(1251,1) ||
        X::HasAuthorizedLegacyFinal(1251,1,false)) return false;
    auto fresh=R::Decode(1253,1,1,CharacterDatabase.Query(R::ReadSql(1253,1)),1251,3);
    return fresh && attempt(*fresh)==R::Result::PreconditionRejected &&
        Predicate("EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid=1253 AND mode=1 AND reference_guid=1251)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1253 AND money=13900000)");
}

bool ExclusiveE1Passage()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    // Earlier test intentionally removed the stage7 marker to prove that
    // historical payment alone cannot qualify. Restore it in this fixture.
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1253,66007,1)");
    seed->Append("UPDATE characters SET money=40000000 WHERE guid=1253");
    if (!Execute(seed) || !X::HasSettledPurchasedVanillaFinal(1253,1) ||
        X::ReadLegacyAuthorization(1253,1)) return false;
    P::Quote quote{9256,1253,1,9999,P::Service::Tbc,7,7,0,0,0,3,1,25000000};
    P::Snapshot before{1253,1,40000000,127,127,0,true,"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(quote,before,1800000003);
    if (!after) return false;
    X::Plan p{quote,before,*after,1800000003};
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    if (!X::Valid(p) || !Predicate(X::Fresh(p)) ||
        attempt([&]{return X::Submit(p);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Effect(p))) return false;
    auto recovered=X::ReadPendingCommittedExpansion(1253,1);
    return recovered && attempt([&]{return X::FinishOfflineRecovery(*recovered,true);})==X::Result::VerifiedCommit &&
        Predicate(X::Settled(p)) &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1253 AND money=15000000)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1253 AND quest IN (66008,10259))");
}

bool NewCharacterReceipt()
{
    namespace N=Acore::PaidExpansionNewCharacter;
    namespace R=IndividualProgressionReceiptPolicy;
    auto tx=CharacterDatabase.BeginTransaction();
    tx->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)"
        " VALUES (1254,1,'AltTest1254',1,1,0,1,0,'',0)");
    if (!N::Append(tx,1254) || !Execute(tx)) return false;
    auto row=CharacterDatabase.Query("SELECT data FROM character_settings WHERE guid=1254 AND BINARY source=BINARY 'ip_paid_expansion'");
    if (!row || row->GetRowCount()!=1 || row->Fetch()[0].IsNull()) return false;
    auto receipt=R::DecodeRaw(row->Fetch()[0].Get<std::string>(),true);
    if (!receipt || receipt.ledger.fields[R::TbcFlag] || receipt.ledger.fields[R::WrathFlag] ||
        receipt.ledger.fields[R::GrandfatherEvaluated]) return false;
    auto paid=CharacterDatabase.BeginTransaction();
    paid->Append("UPDATE character_settings SET data='1 0 0 1 25000000 1800000000 0 0 ' WHERE guid=1254 AND source='ip_paid_expansion'");
    if (!Execute(paid)) return false;
    auto duplicate=CharacterDatabase.BeginTransaction();
    if (!N::Append(duplicate,1254) || Execute(duplicate) ||
        !Predicate("EXISTS (SELECT 1 FROM character_settings WHERE guid=1254 AND source='ip_paid_expansion' AND BINARY data=BINARY '1 0 0 1 25000000 1800000000 0 0 ')")) return false;
    auto rollback=CharacterDatabase.BeginTransaction();
    rollback->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)"
        " VALUES (1255,1,'AltTest1255',1,1,0,1,0,'',0)");
    if (!N::Append(rollback,1255) || !N::Append(rollback,1255) || Execute(rollback)) return false;
    return Predicate("NOT EXISTS (SELECT 1 FROM characters WHERE guid=1255)"
        " AND NOT EXISTS (SELECT 1 FROM character_settings WHERE guid=1255)");
}

bool AtomicOfflinePassage()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1256,1,'AltTest1256',1,1,0,60,40000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES (1256,'ip_paid_expansion','0 0 0 1 0 0 0 0 ')");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1256,66007,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1256,1,7,1,'SYNTHETIC-OFFLINE-FIXTURE',1,1800000000)");
    if (!Execute(seed)) return false;
    P::Quote q{9257,1256,1,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
    P::Snapshot before{1256,1,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(q,before,1800000004);
    if (!after) return false;
    X::Plan p{q,before,*after,1800000004};
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    if (X::SubmitAndSettleOffline(p,false)!=X::Result::PreconditionRejected ||
        !Predicate(X::Fresh(p))) return false;
    auto online=CharacterDatabase.BeginTransaction();
    online->Append("UPDATE characters SET online=1 WHERE guid=1256");
    if (!Execute(online) ||
        attempt([&]{return X::SubmitAndSettleOffline(p,true);})!=X::Result::PreconditionRejected ||
        !Predicate(X::Fresh(p))) return false;
    auto offline=CharacterDatabase.BeginTransaction();
    offline->Append("UPDATE characters SET online=0 WHERE guid=1256");
    if (!Execute(offline)) return false;
    // Test late assertion failure: a deliberately conflicting resolution
    // must roll back the preceding debit, receipt and active slot.
    auto fail=X::Build(p,true);
    X::AppendSettlement(fail,p,true,true);
    X::AppendSettlement(fail,p,true,true);
    if (Execute(fail) || !Predicate(X::Fresh(p))) return false;
    // Positive atomic path: no intermediate retained purchase is visible.
    if (attempt([&]{return X::SubmitAndSettleOffline(p,true);})!=X::Result::VerifiedCommit ||
        !Predicate(X::Settled(p)) || Predicate(X::Effect(p)) ||
        X::ReadPendingCommittedExpansion(1256,1) ||
        !MayLoadWithoutPendingPurchase(1256,true)) return false;
    return attempt([&]{return X::SubmitAndSettleOffline(p,true);})==X::Result::PreconditionRejected &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1256 AND money=15000000 AND online=0)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1256 AND quest IN (66008,10259))");
}

bool DurableOfflineReservation()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1257,1,'AltTest1257',1,1,0,60,40000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES (1257,'ip_paid_expansion','0 0 0 1 0 0 0 0 ')");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1257,66007,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1257,1,7,1,'SYNTHETIC-RESERVATION-FIXTURE',1,1800000000)");
    if (!Execute(seed)) { std::puts("reservation fixture seed failed"); return false; }
    P::Quote q{9258,1257,1,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
    P::Snapshot before{1257,1,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(q,before,1800000004);
    if (!after) return false;
    X::Plan p{q,before,*after,1800000004};
    auto attempt=[](auto const& submit)
    {
        auto const until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    auto expect=[](bool ok,char const* stage)
    {
        std::printf("reservation %s: %s\n",stage,ok?"PASS":"FAIL");
        return ok;
    };
    auto result=[&](X::Result actual,X::Result expected,char const* stage)
    {
        std::printf("reservation %s: result=%d expected=%d\n",stage,int(actual),int(expected));
        return actual==expected;
    };
    if (!result(X::SubmitOfflineReservation(p,false),X::Result::PreconditionRejected,"detached guard") ||
        !expect(Predicate(X::Fresh(p)),"fresh preimage") ||
        !result(attempt([&]{return X::SubmitOfflineReservation(p,true);}),X::Result::VerifiedCommit,"reserve") ||
        !expect(Predicate(X::ReservedBefore(p)),"reserved preimage") ||
        !expect(!MayLoadWithoutPendingPurchase(1257,true),"admission on") ||
        !expect(!MayLoadWithoutPendingPurchase(1257,false),"admission off") ||
        !expect(!X::ReadPendingCommittedExpansion(1257,1),"not committed effect") ||
        !result(attempt([&]{return X::SubmitOfflineReservation(p,true);}),X::Result::PreconditionRejected,"duplicate reservation"))
        return false;
    // Reconstruct from durable journal only, as a new process would.
    // No original in-memory quote is passed into the recovery reader.
    auto recovered=X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Expansion);
    auto inspection=X::InspectOfflineRecovery(1257,1);
    if (!expect(inspection.state==X::OfflineRecoveryState::UnpaidReservation && inspection.plan &&
        inspection.plan->quote.operationId==9258 &&
        P::SameSnapshot(inspection.plan->before,p.before) &&
        X::InspectOfflineRecovery(1257,2).state==X::OfflineRecoveryState::Unverified,
        "unified offline recovery inspection")) return false;
    if (!expect(recovered && recovered->quote.operationId==9258 &&
        P::SameSnapshot(recovered->before,p.before) && P::SameSnapshot(recovered->after,p.after),
        "durable unpaid reconstruction") ||
        !expect(!X::ReadPendingUnpaidReservation(1257,2,X::RecoveryKind::Expansion) &&
            !X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Travel),"wrong owner or service refusal"))
        return false;
    auto change=CharacterDatabase.BeginTransaction();
    change->Append("UPDATE characters SET money=39999999 WHERE guid=1257");
    if (!expect(Execute(change),"alter preimage") ||
        !expect(!X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Expansion) &&
            X::InspectOfflineRecovery(1257,1).state==X::OfflineRecoveryState::Unverified,
            "changed preimage cannot recover") ||
        !result(attempt([&]{return X::CancelOfflineReservation(*recovered,true);}),
            X::Result::PreconditionRejected,"changed preimage cannot cancel") ||
        !expect(!MayLoadWithoutPendingPurchase(1257,true),"changed preimage held"))
        return false;
    auto restorePreimage=CharacterDatabase.BeginTransaction();
    restorePreimage->Append("UPDATE characters SET money=40000000 WHERE guid=1257");
    if (!Execute(restorePreimage)) return false;
    // Startup cancellation is permitted even if eligibility was revoked;
    // no new purchase is authorized by recovery.
    auto revokeFirst=CharacterDatabase.BeginTransaction();
    revokeFirst->Append("UPDATE ip_alt_legacy_authorization SET revoked=1 WHERE character_guid=1257");
    if (!Execute(revokeFirst)) return false;
    recovered=X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Expansion);
    if (!expect(bool(recovered),"revoked eligibility remains cancellable")) return false;
    // A reserved-but-unpaid operation cannot use the ordinary payment lane.
    if (!result(attempt([&]{return X::SubmitAndSettleOffline(p,true);}),X::Result::PreconditionRejected,"ordinary lane refusal") ||
        !result(X::CancelOfflineReservation(p,false),X::Result::PreconditionRejected,"cancel guard") ||
        !result(attempt([&]{return X::CancelOfflineReservation(*recovered,true);}),X::Result::VerifiedCommit,"cancel reconstructed unpaid reservation") ||
        !expect(Predicate(X::CancelledBeforeDebit(p)),"unpaid cancellation proof") ||
        !expect(MayLoadWithoutPendingPurchase(1257,true),"admission released") ||
        !result(attempt([&]{return X::SubmitReservedAndSettleOffline(p,true);}),X::Result::PreconditionRejected,"cancelled replay"))
        return false;
    if (!expect(!X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Expansion),
        "cancelled reservation not recoverable")) return false;
    auto restoreFirst=CharacterDatabase.BeginTransaction();
    restoreFirst->Append("UPDATE ip_alt_legacy_authorization SET revoked=0 WHERE character_guid=1257");
    if (!Execute(restoreFirst)) return false;
    // New quote, distinct immutable operation. A prior cancellation cannot
    // be replayed or converted into a paid receipt.
    q.operationId=9259;
    after=P::ExpectedAfter(q,before,1800000004);
    if (!after) return false;
    X::Plan next{q,before,*after,1800000004};
    if (!result(attempt([&]{return X::SubmitOfflineReservation(next,true);}),X::Result::VerifiedCommit,"reserve successor") ||
        !expect(Predicate(X::ReservedBefore(next)),"successor preimage")) return false;
    auto revoke=CharacterDatabase.BeginTransaction();
    revoke->Append("UPDATE ip_alt_legacy_authorization SET revoked=1 WHERE character_guid=1257");
    if (!expect(Execute(revoke),"revoke eligibility") ||
        !result(attempt([&]{return X::SubmitReservedAndSettleOffline(next,true);}),X::Result::PreconditionRejected,"revoked debit refusal") ||
        !expect(Predicate(X::ReservedBefore(next)) && !MayLoadWithoutPendingPurchase(1257,true),"revoked reservation retained")) return false;
    auto restore=CharacterDatabase.BeginTransaction();
    restore->Append("UPDATE ip_alt_legacy_authorization SET revoked=0 WHERE character_guid=1257");
    if (!Execute(restore)) return false;
    auto fail=X::Build(next,true,true);
    X::AppendSettlement(fail,next,true,true);
    X::AppendSettlement(fail,next,true,true);
    if (!expect(!Execute(fail),"injected rollback") ||
        !expect(Predicate(X::ReservedBefore(next)) && !MayLoadWithoutPendingPurchase(1257,true),"rollback reservation retained")) return false;
    if (!result(attempt([&]{return X::SubmitReservedAndSettleOffline(next,true);}),X::Result::VerifiedCommit,"settle") ||
        !expect(Predicate(X::Settled(next)) && MayLoadWithoutPendingPurchase(1257,true) &&
            !X::ReadPendingUnpaidReservation(1257,1,X::RecoveryKind::Expansion),"settled proof and admission") ||
        !result(attempt([&]{return X::CancelOfflineReservation(next,true);}),X::Result::PreconditionRejected,"settled cancel refusal") ||
        !result(attempt([&]{return X::SubmitReservedAndSettleOffline(next,true);}),X::Result::PreconditionRejected,"settled replay refusal"))
        return false;
    return Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1257 AND money=15000000 AND online=0)"
        " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1257 AND quest IN (66008,10259))");
}

// Exercise the exact shared delivery function used by the runtime
// callback, using synthetic offline buyers (not real Player ownership).
bool AllServiceReservedDelivery()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    using Delivery=X::OfflineDelivery;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1260,1,'AltTest1260',1,1,0,60,70000000,'',0,0),"
        "(1261,1,'AltTest1261',1,1,0,70,100000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES"
        "(1260,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),"
        "(1261,'ip_paid_expansion','1 0 0 1 25000000 1799999999 0 0 ')");
    seed->Append("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision) VALUES (1260,1,1252,1)");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1261,66013,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1261,1,13,2,'SYNTHETIC-ALL-SERVICES',1,1800000000)");
    if (!Execute(seed)) return false;
    auto attempt=[](X::Plan const& plan)
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=X::DeliverReservedOffline(plan,true);
            if (result!=Delivery::BusyBeforeReservation) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return Delivery::BusyBeforeReservation;
    };
    auto deliver=[&](P::Quote const& quote,P::Snapshot& before)
    {
        auto after=P::ExpectedAfter(quote,before,1800000005);
        if (!after) return false;
        X::Plan plan{quote,before,*after,1800000005};
        if (!X::Valid(plan) || X::DeliverReservedOffline(plan,false)!=Delivery::Refused ||
            !Predicate(X::Fresh(plan))) return false;
        auto result=attempt(plan);
        std::printf("shared offline service %u delivery result %d\n",
            static_cast<unsigned>(quote.service),static_cast<int>(result));
        if (result!=Delivery::Settled || !Predicate(X::Settled(plan)) ||
            !MayLoadWithoutPendingPurchase(quote.buyerGuid,true) ||
            attempt(plan)!=Delivery::Refused) return false;
        before=*after;
        return true;
    };
    P::Snapshot alt{1260,1,70000000,0,0,0,true,"0 0 0 1 0 0 0 0 "};
    if (!deliver({9260,1260,1,9999,P::Service::NextTier,0,1,7,1252,1,1,1,1500000},alt) ||
        !deliver({9261,1260,1,9999,P::Service::Travel,1,1,13,1252,1,2,1,500000},alt) ||
        !deliver({9262,1260,1,9999,P::Service::Complete,1,7,7,1252,1,3,1,34500000},alt) ||
        !X::HasSettledPurchasedVanillaFinal(1260,1) ||
        !deliver({9263,1260,1,9999,P::Service::Tbc,7,7,0,0,0,4,1,25000000},alt))
        return false;
    P::Snapshot wrath{1261,1,100000000,P::StageBit(13),0,0,true,
        "1 0 0 1 25000000 1799999999 0 0 "};
    if (!deliver({9264,1261,1,9999,P::Service::Wrath,13,13,0,0,0,1,1,75000000},wrath))
        return false;
    return alt.money==8500000 && alt.rewardedMarkers==127 && alt.purchasedMarkers==127 &&
        X::ReadSettledTravelOperation(1260,1)==9261 && wrath.money==25000000 &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1260 AND money=8500000 AND online=0)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1261 AND money=25000000 AND online=0)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1260 AND quest IN (66008,10259))"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1261 AND quest=66014)"
            " AND (SELECT COUNT(*) FROM ip_alt_purchased_milestone WHERE buyer_guid=1260)=7"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid IN (1260,1261))");
}

bool ExactDetachedReferenceSelection()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1262,91,'AltTest1262',1,1,0,60,70000000,'',0,0),"
        "(1263,91,'AltTest1263',1,1,0,60,70000000,'',0,0),"
        "(1264,91,'AltTest1264',1,1,0,70,70000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES"
        "(1262,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),"
        "(1263,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),"
        "(1264,'ip_paid_expansion','1 0 0 1 25000000 1799999999 0 0 ')");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1263,66007,1),(1264,66013,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1263,91,7,1,'SYNTHETIC-REF-GUARD',1,1800000000)");
    seed->Append("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision) VALUES (1262,0,NULL,1)");
    if (!Execute(seed)) return false;
    P::Quote q{9265,1262,91,9999,P::Service::NextTier,0,1,7,1263,1,1,1,1500000};
    P::Snapshot before{1262,91,70000000,0,0,0,true,"0 0 0 1 0 0 0 0 "};
    auto after=P::ExpectedAfter(q,before,1800000005);
    if (!after) return false;
    X::Plan plan{q,before,*after,1800000005};
    auto attempt=[](auto const& fn)
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=fn();
            if (result!=X::Result::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return X::Result::Busy;
    };
    auto guard=X::CaptureReferenceSelection(plan,1,0);
    if (!guard || !Predicate(X::Fresh(plan)+X::ExactReferenceSelection(plan,&*guard)) ||
        X::CaptureReferenceSelection(plan,2,0)) return false;
    // A valid change of the selected receipt, with the same authority
    // revision and same effective Vanilla ceiling, must not replace
    // the originally confirmed snapshot while waiting for relog.
    auto receiptChange=CharacterDatabase.BeginTransaction();
    receiptChange->Append("UPDATE character_settings SET data='1 0 0 1 25000000 1800000000 0 0 '"
        " WHERE guid=1263 AND source='ip_paid_expansion'");
    if (!Execute(receiptChange) || !X::CaptureReferenceSelection(plan,1,0) ||
        attempt([&]{return X::SubmitOfflineReservation(plan,true,&*guard);})!=X::Result::PreconditionRejected)
        return false;
    auto receiptRestore=CharacterDatabase.BeginTransaction();
    receiptRestore->Append("UPDATE character_settings SET data='0 0 0 1 0 0 0 0 '"
        " WHERE guid=1263 AND source='ip_paid_expansion'");
    if (!Execute(receiptRestore) || !Predicate(X::Fresh(plan)+X::ExactReferenceSelection(plan,&*guard)))
        return false;
    // A newly authorised higher reference must invalidate automatic
    // selection even when the Vanilla tariff/ceiling remain identical.
    auto higher=CharacterDatabase.BeginTransaction();
    higher->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1264,91,13,2,'SYNTHETIC-HIGHER-REF',1,1800000000)");
    if (!Execute(higher) || X::CaptureReferenceSelection(plan,1,0) ||
        attempt([&]{return X::SubmitOfflineReservation(plan,true,&*guard);})!=X::Result::PreconditionRejected)
        return false;
    auto manual=CharacterDatabase.BeginTransaction();
    manual->Append("UPDATE ip_alt_reference SET mode=1,reference_guid=1263,revision=2 WHERE buyer_guid=1262");
    if (!Execute(manual)) return false;
    plan.quote.referenceVersion=2;
    guard=X::CaptureReferenceSelection(plan,1,0);
    if (!guard || attempt([&]{return X::SubmitOfflineReservation(plan,true,&*guard);})!=X::Result::VerifiedCommit)
        return false;
    // Change exact receipt bytes after reserve (even another reference
    // candidate). The guard is conservative: reject, then cancel unpaid.
    auto change=CharacterDatabase.BeginTransaction();
    change->Append("UPDATE character_settings SET data='invalid' WHERE guid=1264 AND source='ip_paid_expansion'");
    if (!Execute(change) ||
        attempt([&]{return X::SubmitReservedAndSettleOffline(plan,true,&*guard);})!=X::Result::PreconditionRejected ||
        attempt([&]{return X::CancelOfflineReservation(plan,true);})!=X::Result::VerifiedCommit ||
        !Predicate(X::CancelledBeforeDebit(plan))) return false;
    // A fresh exact manual selection may settle once; no stale debit.
    plan.quote.operationId=9266;
    plan.quote.stateVersion=2;
    guard=X::CaptureReferenceSelection(plan,1,0);
    return guard && attempt([&]{return X::SubmitOfflineReservation(plan,true,&*guard);})==X::Result::VerifiedCommit &&
        attempt([&]{return X::SubmitReservedAndSettleOffline(plan,true,&*guard);})==X::Result::VerifiedCommit &&
        Predicate(X::Settled(plan)) && Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1262 AND money=68500000)");
}

bool FreshEventSave()
{
    namespace O=Acore::AltProgressionObservation;
    if (!O::SchemaPresent()) return false;
    O::Event boss{1251,1,7,0,351019,1800000000};
    auto tx=CharacterDatabase.BeginTransaction();
    if (!O::Append(tx,boss) || !Execute(tx) ||
        !Predicate("EXISTS (SELECT 1 FROM ip_alt_event_observation WHERE character_guid=1251 AND account_id=1 AND stage=7 AND event_kind=0 AND event_id=351019 AND observed_at=1800000000)"))
        return false;
    auto repeat=CharacterDatabase.BeginTransaction();
    boss.observedAt++;
    if (!O::Append(repeat,boss) || !O::Append(repeat,{1251,2,7,0,351019,1800000000}) ||
        !O::Append(repeat,{1251,1,6,0,15727,1800000000}) ||
        !O::Append(repeat,{1251,1,7,1,10259,1800000000}) || !Execute(repeat) ||
        !Predicate("(SELECT COUNT(*) FROM ip_alt_event_observation WHERE character_guid=1251)=1"
          " AND EXISTS (SELECT 1 FROM ip_alt_event_observation WHERE character_guid=1251 AND observed_at=1800000000)"))
        return false;
    // Record and marker are in the same transaction; force a constraint
    // failure after append to ensure neither can be partially committed.
    auto fail=CharacterDatabase.BeginTransaction();
    fail->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1252,66014,1)");
    if (!O::Append(fail,{1252,1,14,0,15990,1800000000})) return false;
    fail->Append("INSERT INTO ip_alt_event_observation VALUES (1252,1,19,0,1,1800000000)");
    return !Execute(fail) &&
        Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_event_observation WHERE character_guid=1252)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1252 AND quest=66014)");
}

// The account-transfer statement must compare the original account.
static bool GuardedAccountTransfer()
{
    auto tx=CharacterDatabase.BeginTransaction();
    tx->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1267,1,'AltTest1267',1,1,0,60,1000,'',0,0)");
    if (!Execute(tx)) return false;
    auto lease=CharacterLoadLease::Acquire(1267);
    if (!lease) return false;
    auto transfer=[&](uint32 from,uint32 to)
    {
        auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UPD_CHAR_ACCOUNT_GUARDED);
        stmt->SetData(0,to);
        stmt->SetData(1,1267u);
        stmt->SetData(2,from);
        stmt->BindCharacterWriteToken(lease->Token());
        CharacterDatabase.DirectExecute(stmt);
    };
    transfer(2,3);
    if (!Predicate("EXISTS(SELECT 1 FROM characters WHERE guid=1267 AND account=1 AND money=1000)"))
        return false;
    transfer(1,2);
    if (!Predicate("EXISTS(SELECT 1 FROM characters WHERE guid=1267 AND account=2 AND money=1000)"))
        return false;
    transfer(1,3);
    return Predicate("EXISTS(SELECT 1 FROM characters WHERE guid=1267 AND account=2 AND money=1000)");
}

// Exercise all five actual protected deliveries, retaining each terminal
// hold until the exact successor is admitted. Separate synthetic account
// avoids coupling reference selection to previous test fixtures.
static bool ProtectedAllServiceDelivery()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    namespace Protected=IndividualProgressionProtectedPurchase;
    using R=decltype(CharacterDatabase)::PurchaseStepResult;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1280,92,'AltTest1280',1,1,0,60,70000000,'',0,0),"
        "(1281,92,'AltTest1281',1,1,0,70,100000000,'',0,0),"
        "(1282,92,'AltTest1282',1,1,0,70,100000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES"
        "(1280,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),"
        "(1281,'ip_paid_expansion','1 0 0 1 25000000 1799999999 0 0 '),"
        "(1282,'ip_paid_expansion','1 0 0 1 25000000 1799999999 0 0 ')");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1281,66013,1),(1282,66013,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1281,92,13,2,'SYNTHETIC-PROTECTED-ALL',1,1800000000),"
        "(1282,92,13,2,'SYNTHETIC-PROTECTED-REF',1,1800000000)");
    seed->Append("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision) VALUES (1280,1,1282,1)");
    if (!Execute(seed)) return false;
    auto provider=+[](uint32 g,uint32 account,F::Admission& result)
    {
        return Protected::AdmitRetainedSuccessor(g,account,result)==R::VerifiedCommit;
    };
    auto deliver=[&](P::Quote const& quote,P::Snapshot& before)
    {
        auto after=P::ExpectedAfter(quote,before,1800000007);
        if (!after) return false;
        X::Plan plan{quote,before,*after,1800000007};
        if (!X::Valid(plan) || !Predicate(X::Fresh(plan))) return false;
        auto lease=CharacterLoadLease::Acquire(quote.buyerGuid);
        if (!lease) return false;
        std::optional<X::ReferenceSelectionGuard> guard;
        if (X::Vanilla(quote.service) || quote.service==P::Service::Travel)
        {
            guard=X::CaptureReferenceSelection(plan,1,0);
            if (!guard || !Predicate(X::Fresh(plan)+X::ExactReferenceSelection(plan,&*guard)))
            {
                std::printf("protected service %u exact reference guard rejected (ceiling %u)\n",
                    static_cast<unsigned>(quote.service),static_cast<unsigned>(quote.ceiling));
                return false;
            }
            if (quote.service==P::Service::Travel)
            {
                auto overstated=plan;
                overstated.quote.ceiling=13;
                if (X::CaptureReferenceSelection(overstated,1,0))
                    return false; // unpaid Wrath cannot raise the reference ceiling
            }
        }
        // An attached character cannot enter the offline payment lane.
        if (Protected::Deliver(plan,guard?&*guard:nullptr)!=X::OfflineDelivery::Retained)
            return false;
        lease.reset();
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (CharacterDatabase.DescribeCharacterWriteDiagnostics().outstanding &&
            std::chrono::steady_clock::now()<until)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        auto delivered=Protected::Deliver(plan,guard?&*guard:nullptr);
        std::printf("protected service %u delivery result %d\n",
            static_cast<unsigned>(quote.service),static_cast<int>(delivered));
        if (delivered!=X::OfflineDelivery::Settled ||
            !Predicate(X::ReservedTerminalProof(plan,X::TerminalSlot::Retained)) ||
            MayLoadWithoutPendingPurchase(quote.buyerGuid,true) ||
            CharacterLoadLease::Acquire(quote.buyerGuid) ||
            CharacterDatabase.PendingCharacterHoldRelease(quote.buyerGuid)!=quote.operationId)
            return false;
        auto inspected=Protected::InspectRetained(quote.buyerGuid,quote.account);
        if (!inspected.plan || inspected.state!=Protected::RecoveryState::PaidRetained ||
            !P::SameQuote(inspected.plan->quote,quote) ||
            !P::SameSnapshot(inspected.plan->after,*after)) return false;
        if (Protected::Deliver(plan,guard?&*guard:nullptr)!=X::OfflineDelivery::Retained ||
            CharacterLoadLease::AcquireSuccessor(quote.buyerGuid,quote.account+1,provider))
            return false;
        auto successor=CharacterLoadLease::AcquireSuccessor(quote.buyerGuid,quote.account,provider);
        if (!successor || !Predicate(X::BuildRetainedRelease(plan,X::RetainedOutcome::Paid).proof) ||
            !MayLoadWithoutPendingPurchase(quote.buyerGuid,true) ||
            CharacterLoadLease::AcquireSuccessor(quote.buyerGuid,quote.account,provider))
            return false;
        successor.reset();
        before=*after;
        std::printf("protected service %u retained payment and exact successor PASS\n",
            static_cast<unsigned>(quote.service));
        return true;
    };
    P::Snapshot alt{1280,92,70000000,0,0,0,true,"0 0 0 1 0 0 0 0 "};
    if (!deliver({9280,1280,92,9999,P::Service::NextTier,0,1,7,1282,1,1,1,1500000},alt) ||
        // Stage 13 without Wrath entitlement has effective account ceiling 12.
        !deliver({9281,1280,92,9999,P::Service::Travel,1,1,12,1282,1,2,1,500000},alt) ||
        !deliver({9282,1280,92,9999,P::Service::Complete,1,7,7,1282,1,3,1,34500000},alt) ||
        !X::HasSettledPurchasedVanillaFinal(1280,92) ||
        !deliver({9283,1280,92,9999,P::Service::Tbc,7,7,0,0,0,4,1,25000000},alt))
        return false;
    P::Snapshot wrath{1281,92,100000000,P::StageBit(13),0,0,true,
        "1 0 0 1 25000000 1799999999 0 0 "};
    if (!deliver({9284,1281,92,9999,P::Service::Wrath,13,13,0,0,0,1,1,75000000},wrath))
        return false;
    return alt.money==8500000 && alt.rewardedMarkers==127 && alt.purchasedMarkers==127 &&
        X::ReadSettledTravelOperation(1280,92)==9281 && wrath.money==25000000 &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1280 AND money=8500000 AND online=0)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1281 AND money=25000000 AND online=0)"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1280 AND quest IN (66008,10259))"
            " AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid=1281 AND quest=66014)"
            " AND (SELECT COUNT(*) FROM ip_alt_purchased_milestone WHERE buyer_guid=1280)=7"
            " AND (SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id BETWEEN 9280 AND 9284 AND outcome=1)=5"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid IN (1280,1281))");
}

// Real IP schema + corrected Core fence. Synthetic offline buyers only;
// no Player/session admission or runtime writer coverage is implied.
static bool RetainedTerminalIntegration()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    using R=decltype(CharacterDatabase)::PurchaseStepResult;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1265,1,'AltTest1265',1,1,0,60,40000000,'',0,0),"
        "(1266,1,'AltTest1266',1,1,0,60,40000000,'',0,0)");
    seed->Append("INSERT INTO character_settings(guid,source,data) VALUES"
        "(1265,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),(1266,'ip_paid_expansion','0 0 0 1 0 0 0 0 ')");
    seed->Append("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (1265,66007,1),(1266,66007,1)");
    seed->Append("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
        " VALUES (1265,1,7,1,'SYNTHETIC-RETAINED',1,1800000000),(1266,1,7,1,'SYNTHETIC-RETAINED',1,1800000000)");
    if (!Execute(seed)) return false;
    auto attempt=[](auto const& submit)
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=submit();
            if (result!=R::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<until);
        return R::Busy;
    };
    for (bool paid:{true,false})
    {
        uint32 guid=paid?1265:1266;
        uint64 op=paid?9270:9271;
        P::Quote q{op,guid,1,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
        P::Snapshot before{guid,1,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
        auto after=P::ExpectedAfter(q,before,1800000006);
        if (!after) return false;
        X::Plan p{q,before,*after,1800000006};
        namespace Protected=IndividualProgressionProtectedPurchase;
        // Synthetic holder -> Player ownership transfer and destruction.
        // The exact RAII lease is shared with the experimental login path.
        auto holderLease=CharacterLoadLease::Acquire(guid);
        if (!holderLease || CharacterLoadLease::Acquire(guid) ||
            Protected::Deliver(p)!=X::OfflineDelivery::Retained) return false;
        auto firstEpoch=holderLease->Token().epoch;
        auto staleToken=holderLease->Token();
        PreparedQueryResult settingRows;
        // An idle read distinguishes failed admission from actual rows.
        auto readUntil=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        bool read=false;
        do
        {
            read=CharacterDatabase.TryReadIdleCharacterSettings(staleToken,settingRows);
            if (!read) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (!read && std::chrono::steady_clock::now()<readUntil);
        if (!read || !settingRows || settingRows->GetRowCount()!=1 ||
            settingRows->Fetch()[0].Get<std::string>()!="ip_paid_expansion" ||
            CharacterDatabase.TryReadIdleCharacterSettings({guid,firstEpoch+1},settingRows) || settingRows)
            return false;
        auto staleWrite=CharacterDatabase.BeginTransaction();
        auto* staleMoney=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        staleMoney->SetData(0,1u);
        staleMoney->SetData(1,guid);
        staleMoney->BindCharacterWriteToken(holderLease->Token());
        staleWrite->Append(staleMoney);
        auto playerLease=std::move(holderLease);
        if (holderLease || !playerLease || playerLease->Token().epoch!=firstEpoch ||
            CharacterLoadLease::Acquire(guid)) return false;
        playerLease.reset();
        auto cancelledLoad=CharacterLoadLease::Acquire(guid);
        if (!cancelledLoad || cancelledLoad->Token().epoch==firstEpoch ||
            CharacterLoadLease::Acquire(guid)) return false;
        if (CharacterDatabase.TryReadIdleCharacterSettings(staleToken,settingRows) || settingRows)
            return false;
        cancelledLoad.reset();
        auto terminal=paid?X::BuildOfflineDebit(p,nullptr,X::TerminalSlot::Retained):
            X::BuildOfflineCancel(p,X::TerminalSlot::Retained);
        if (paid)
        {
            // Synthetic test only: allow earlier fixture publication to drain
            // before entering the actual no-retry protected dispatcher.
            auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
            while (CharacterDatabase.DescribeCharacterWriteDiagnostics().outstanding &&
                std::chrono::steady_clock::now()<until)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (Protected::Deliver(p)!=X::OfflineDelivery::Settled) return false;
        }
        else
        {
            if (CharacterDatabase.BeginCharacterPurchaseProtection(guid,op)!=F::BeginResult::Protected) return false;
            auto dispatch=[&](X::OfflineStepSql const& step,F::Step kind)
            {
                return attempt([&]{return CharacterDatabase.TryAuthorizedPurchaseStepOnce(step.guid,step.operation,kind,
                    step.precondition,step.transaction,step.proof);});
            };
            if (dispatch(X::BuildOfflineHold(p),F::Step::Hold)!=R::VerifiedCommit ||
                MayLoadWithoutPendingPurchase(guid,true) ||
                Protected::InspectRetained(guid,1).state!=Protected::RecoveryState::UnpaidReservation ||
                dispatch(terminal,F::Step::Cancel)!=R::VerifiedCommit ||
                CharacterDatabase.EndCharacterPurchaseProtection(guid,op)!=F::EndResult::Ended) return false;
        }
        if (!Predicate(terminal.proof) || MayLoadWithoutPendingPurchase(guid,true) ||
            CharacterDatabase.PendingCharacterHoldRelease(guid)!=op) return false;
        auto inspection=Protected::InspectRetained(guid,1);
        if (!inspection.plan || inspection.plan->quote.operationId!=op ||
            inspection.state!=(paid?Protected::RecoveryState::PaidRetained:Protected::RecoveryState::CancelledRetained) ||
            Protected::InspectRetained(guid,2).state!=Protected::RecoveryState::Unverified ||
            !Predicate(terminal.proof)) return false;
        auto release=X::BuildRetainedRelease(p,paid?X::RetainedOutcome::Paid:X::RetainedOutcome::Cancelled);
        auto wrong=X::BuildRetainedRelease(p,paid?X::RetainedOutcome::Cancelled:X::RetainedOutcome::Paid);
        F::Admission admission{};
        auto submitRelease=[&](X::OfflineStepSql const& step,uint64 operation)
        {
            return attempt([&]{return CharacterDatabase.TryAdmitSuccessorAfterReleaseOnce(guid,operation,
                step.precondition,step.transaction,step.proof,admission);});
        };
        if (X::SubmitExclusiveOfflineStep(release)!=X::Result::PreconditionRejected ||
            submitRelease(release,op+100)!=R::NotAuthorized || admission.Allowed() ||
            submitRelease(wrong,op)!=R::PreconditionRejected || admission.Allowed() ||
            !Predicate(terminal.proof) || MayLoadWithoutPendingPurchase(guid,false)) return false;
        auto provider=+[](uint32 g,uint32 account,F::Admission& result)
        {
            return Protected::AdmitRetainedSuccessor(g,account,result)==R::VerifiedCommit;
        };
        if (Protected::AdmitRetainedSuccessor(guid,2,admission)!=R::PreconditionRejected || admission.Allowed() ||
            CharacterLoadLease::AcquireSuccessor(guid,1,nullptr) ||
            CharacterLoadLease::AcquireSuccessor(guid,2,provider) ||
            !Predicate(terminal.proof)) return false;
        // Same factory as the real login path; takes the token issued by
        // atomic release instead of calling ordinary admission again.
        auto successor=CharacterLoadLease::AcquireSuccessor(guid,1,provider);
        if (!successor || !Predicate(release.proof) ||
            Protected::InspectRetained(guid,1).state!=Protected::RecoveryState::Unverified ||
            CharacterDatabase.PendingCharacterHoldRelease(guid) ||
            !MayLoadWithoutPendingPurchase(guid,true) ||
            CharacterLoadLease::Acquire(guid) ||
            CharacterLoadLease::AcquireSuccessor(guid,1,provider)) return false;
        auto successorToken=successor->Token();
        // A normal prepared gold save carries the producer's exact epoch
        // through the existing commit API, without any caller-supplied token.
        auto const balance=(paid?after->money:before.money)+1000;
        auto* fresh=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        fresh->SetData(0,balance);
        fresh->SetData(1,guid);
        fresh->BindCharacterWriteToken(successorToken);
        auto current=CharacterDatabase.BeginTransaction();
        current->Append(fresh);
        if (!Execute(current) || !Predicate(StringFormat(
            "EXISTS (SELECT 1 FROM characters WHERE guid={} AND money={})",guid,balance))) return false;
        // A mixed batch must refuse the old prepared statement even if
        // a fresh statement and an explicit current token accompany it.
        auto* mixed=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        mixed->SetData(0,balance+1);
        mixed->SetData(1,guid);
        mixed->BindCharacterWriteToken(successorToken);
        staleWrite->Append(mixed);
        if (CharacterDatabase.AsyncCommitCharacterTransaction(staleWrite,{successorToken}).m_future.get() ||
            !Predicate(StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND money={})",guid,balance)) ||
            !CharacterDatabase.BlocksCharacterAdmission(guid)) return false;
        successor.reset();
        if (Protected::AdmitRetainedSuccessor(guid,1,admission)!=R::NotAuthorized || admission.Allowed()) return false;
        std::printf("retained terminal %s exact successor release and statement token PASS\n",paid?"paid":"cancelled");
    }
    return true;
}

// A token-bound prepared save cannot outlive its first owning load,
// even before this character has ever bought a progression service.
static bool FirstLoadStaleSaveRefused()
{
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1289,94,'AltTest1289',1,1,0,60,1000,'',0,0)");
    if (!Execute(seed)) return false;
    auto first=CharacterLoadLease::Acquire(1289);
    if (!first) return false;
    auto prepare=[&](uint32 money)
    {
        auto tx=CharacterDatabase.BeginTransaction();
        auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        stmt->SetData(0,money);
        stmt->SetData(1,1289u);
        stmt->BindCharacterWriteToken(first->Token());
        tx->Append(stmt);
        return tx;
    };
    auto stale=prepare(1);
    if (!Execute(prepare(2000))) return false;
    first.reset();
    auto second=CharacterLoadLease::Acquire(1289);
    if (!second) return false;
    auto* current=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
    current->SetData(0,3000u);
    current->SetData(1,1289u);
    current->BindCharacterWriteToken(second->Token());
    stale->Append(current);
    if (CharacterDatabase.AsyncCommitCharacterTransaction(stale,{second->Token()}).m_future.get() ||
        !CharacterDatabase.BlocksCharacterAdmission(1289) ||
        !Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1289 AND money=2000)"))
        return false;
    second.reset();
    return !MayLoadWithoutPendingPurchase(1289,true) &&
        CharacterDatabase.BeginCharacterPurchaseProtection(1289,9295)==
            Acore::CharacterWriteOrdering::Fence::BeginResult::Quarantined;
}

// Active hidden markers are part of the paid catch-up precondition.
// Old prepared deletes must not erase that preimage after a new load.
static bool ActiveMarkerWriterFence()
{
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1290,94,'AltTest1290',1,1,0,60,1000,'',0,0)");
    seed->Append("INSERT INTO character_queststatus(guid,quest,status,explored,timer) VALUES (1290,66001,3,0,0),(1290,10259,3,0,0)");
    if (!Execute(seed)) return false;
    auto first=CharacterLoadLease::Acquire(1290);
    if (!first) return false;
    auto prepare=[&](uint32 quest)
    {
        auto tx=CharacterDatabase.BeginTransaction();
        auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_DEL_CHAR_QUESTSTATUS_BY_QUEST);
        stmt->SetData(0,1290u);
        stmt->SetData(1,quest);
        stmt->BindCharacterWriteToken(first->Token());
        tx->Append(stmt);
        return tx;
    };
    auto stale=prepare(66001);
    auto ordinary=prepare(10259);
    first.reset();
    auto next=CharacterLoadLease::Acquire(1290);
    if (!next || !Execute(ordinary) ||
        !Predicate("NOT EXISTS (SELECT 1 FROM character_queststatus WHERE guid=1290 AND quest=10259)"))
        return false;
    if (CharacterDatabase.AsyncCommitCharacterTransaction(stale,{next->Token()}).m_future.get() ||
        !CharacterDatabase.BlocksCharacterAdmission(1290))
        return false;
    return Predicate("EXISTS (SELECT 1 FROM character_queststatus WHERE guid=1290 AND quest=66001 AND status=3)");
}

// Focused check of the exact GM transfer preflight, using the existing
// protected payment fixtures and an otherwise clean character.
static bool ProtectedTransferScope()
{
    using Acore::CharacterWriteOrdering::MayTransferWithoutProtectedHistory;
    if (!MayTransferWithoutProtectedHistory(1267,2) ||
        MayTransferWithoutProtectedHistory(1267,1) ||
        MayTransferWithoutProtectedHistory(1280,92) ||
        MayTransferWithoutProtectedHistory(1281,92) ||
        MayTransferWithoutProtectedHistory(1282,92))
        return false;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1288,2,'AltTest1288',1,1,0,60,1000,'',0,0)");
    if (!Execute(seed) || !MayTransferWithoutProtectedHistory(1288,2)) return false;
    auto preference=CharacterDatabase.BeginTransaction();
    preference->Append("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision) VALUES (1267,1,1288,1)");
    return Execute(preference) &&
        !MayTransferWithoutProtectedHistory(1267,2) &&
        !MayTransferWithoutProtectedHistory(1288,2) &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1267 AND account=2 AND money=1000)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1288 AND account=2 AND money=1000)"
            " AND EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid=1267 AND reference_guid=1288 AND revision=1)");
}

// The natural tables are present in the complete disposable schema.
// No synthetic row is runtime authority. Even a revoked/empty head is
// protected history, and must not be migrated to a different account.
static bool NaturalHistoryTransferScope()
{
    using Acore::CharacterWriteOrdering::MayTransferWithoutProtectedHistory;
    auto seed=CharacterDatabase.BeginTransaction();
    seed->Append("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
        " VALUES (1292,94,'AltTest1292',1,1,0,60,1000,'',0,0),"
        "(1293,94,'AltTest1293',1,1,0,60,1000,'',0,0),"
        "(1294,94,'AltTest1294',1,1,0,60,1000,'',0,0)");
    if (!Execute(seed) || !MayTransferWithoutProtectedHistory(1292,94) ||
        !MayTransferWithoutProtectedHistory(1293,94) ||
        !MayTransferWithoutProtectedHistory(1294,94))
        return false;
    auto history=CharacterDatabase.BeginTransaction();
    history->Append("INSERT INTO ip_alt_natural_authority VALUES (1292,94,1,0),(1293,94,5,1)");
    history->Append("INSERT INTO ip_alt_natural_event VALUES (1292,94,1,7,0,351019,1,0xA101,123)");
    if (!Execute(history)) return false;
    return !MayTransferWithoutProtectedHistory(1292,94) &&
        !MayTransferWithoutProtectedHistory(1293,94) &&
        MayTransferWithoutProtectedHistory(1294,94) &&
        !MayTransferWithoutProtectedHistory(1294,95) &&
        Predicate("EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=1292 AND account_id=94 AND revision=1 AND revoked=0)"
            " AND EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=1293 AND account_id=94 AND revision=5 AND revoked=1)"
            " AND EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=1292 AND account_id=94 AND ordinal=1 AND HEX(origin_key)='A101')"
            " AND (SELECT COUNT(*) FROM characters WHERE guid BETWEEN 1292 AND 1294 AND account=94 AND money=1000)=3");
}

// The previous process creates real-schema holds; a fresh process has
// no in-memory release authority. This test alone is the stopped-realm
// executor, restricted to SafeConnection and the disposable fixtures.
#ifdef COSMIC_TEST_BOUND_EARNED_EVIDENCE
// The additional evidence is synthetic and never authorizes a purchase by
// itself. All buyers retain the existing audited-final eligibility proof.
static bool BoundEarnedDebitAssertions()
{
    namespace A=IndividualProgressionEarnedAuthority;
    namespace E=A::EvidencePredicate;
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    namespace Protected=IndividualProgressionProtectedPurchase;
    auto seed=CharacterDatabase.BeginTransaction();
    for (uint32 g:{1301u,1302u,1303u})
    {
        seed->Append(StringFormat("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
            " VALUES ({},{} ,'AltTest{}',1,1,0,60,40000000,'',0,0)",g,g,g));
        seed->Append(StringFormat("INSERT INTO character_settings(guid,source,data)"
            " VALUES ({},'ip_paid_expansion','0 0 0 1 0 0 0 0 ')",g));
        seed->Append(StringFormat("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES ({},66007,1)",g));
        seed->Append(StringFormat("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
            " VALUES ({},{},7,1,'SYNTHETIC-BOUND-DEBIT',1,1800000000)",g,g));
        seed->Append(StringFormat("INSERT INTO ip_alt_natural_authority VALUES ({},{},1,0)",g,g));
        seed->Append(StringFormat("INSERT INTO ip_alt_natural_event VALUES ({},{},1,7,0,351019,1,0xA1,123)",g,g));
    }
    if (!Execute(seed)) return false;
    auto idle=[]()
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (CharacterDatabase.DescribeCharacterWriteDiagnostics().outstanding &&
            std::chrono::steady_clock::now()<until)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };
    auto plan=[](uint32 g)
    {
        P::Quote q{9300u+g-1300u,g,g,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
        P::Snapshot before{g,g,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
        return X::Plan{q,before,*P::ExpectedAfter(q,before,1800000010),1800000010};
    };
    auto bind=[](X::Plan const& p)
    {
        auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
        auto snap=A::ReadSql::Read(query,p.quote.buyerGuid,p.quote.account,1,true);
        return snap?E::Bind(p.quote.operationId,p.quote.buyerGuid,p.quote.account,1,*snap,true):
            std::optional<E::BoundAssertion>{};
    };
    auto revokeNatural=[](uint32 guid)
    {
        auto tx=CharacterDatabase.BeginTransaction();
        tx->Append(StringFormat("UPDATE ip_alt_natural_authority SET revision=2,revoked=1 WHERE character_guid={}",guid));
        return Execute(tx);
    };

    auto staleHold=plan(1301);
    auto holdEvidence=bind(staleHold);
    if (!holdEvidence || !revokeNatural(1301)) return false;
    idle();
    auto hold=X::BuildOfflineHold(staleHold,nullptr,&*holdEvidence);
    if (X::SubmitExclusiveOfflineStep(hold)!=X::Result::PreconditionRejected ||
        Predicate(hold.precondition)) return false;
    // Fault injection only: deliberately bypass outer predicate to prove
    // the real phase-59 assertion rolls back the journal/hold creation.
    if (CharacterDatabase.TryExclusiveIdleTransactionOnce("1",hold.transaction,hold.proof)!=X::Result::Uncertain ||
        !Predicate("NOT EXISTS (SELECT 1 FROM ip_alt_operation WHERE operation_id=9301)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_managed_assertion WHERE operation_id=9301)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1301)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1301 AND money=40000000)"))
        return false;

    auto staleDebit=plan(1302);
    auto debitEvidence=bind(staleDebit);
    if (!debitEvidence || X::ExactEarnedEvidence(staleDebit,&*holdEvidence)!=" AND 0") return false;
    idle();
    if (X::SubmitExclusiveOfflineStep(X::BuildOfflineHold(staleDebit,nullptr,&*debitEvidence))!=X::Result::VerifiedCommit ||
        !revokeNatural(1302)) return false;
    idle();
    auto debit=X::BuildOfflineDebit(staleDebit,nullptr,X::TerminalSlot::Released,&*debitEvidence);
    if (X::SubmitExclusiveOfflineStep(debit)!=X::Result::PreconditionRejected ||
        Predicate(debit.precondition)) return false;
    // Same deliberate injection at the actual phase-60 assertion. The
    // conservative uncertain result is NOT permission to retry payment.
    if (CharacterDatabase.TryExclusiveIdleTransactionOnce("1",debit.transaction,debit.proof)!=X::Result::Uncertain ||
        !Predicate(X::ReservedBefore(staleDebit)) ||
        !Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1302 AND money=40000000)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id=9302)"))
        return false;
    // Separate synthetic stopped-realm-style cancellation of the exact
    // proven unchanged unpaid preimage. No stale evidence required.
    idle();
    if (X::SubmitExclusiveOfflineStep(X::BuildOfflineCancel(staleDebit))!=X::Result::VerifiedCommit ||
        !Predicate(X::CancelledBeforeDebit(staleDebit))) return false;

    // Natural revocation must invalidate an old confirmation even when
    // independently valid legacy authority continues to support TBC.
    // A newly captured exact snapshot can support a new purchase; the
    // revoked natural source itself grants nothing and remains retained.
    auto current=plan(1303);
    auto oldEvidence=bind(current);
    if (!oldEvidence || !revokeNatural(1303)) return false;
    idle();
    if (Predicate(X::BuildOfflineHold(current,nullptr,&*oldEvidence).precondition))
        return false;
    current.quote.operationId=9313; // distinct synthetic fresh confirmation
    auto currentEvidence=bind(current);
    auto currentRows=A::ReadSql::Read([](std::string const& sql){return CharacterDatabase.Query(sql);},
        1303,1303,1,true);
    if (!currentRows || currentRows->size()!=1) return false;
    auto projected=A::ProjectEvidenceSources(currentRows->front(),1303,1303,1);
    if (!projected || !projected->natural || projected->natural->earnedCeiling ||
        projected->natural->earnedFinalMask || !projected->legacy ||
        projected->legacy->earnedCeiling!=7 || projected->legacy->earnedFinalMask!=1)
        return false;
    auto lease=CharacterLoadLease::Acquire(1303);
    if (!currentEvidence || !lease) return false;
    lease.reset();
    idle();
    if (Protected::Deliver(current,nullptr,&*currentEvidence)!=X::OfflineDelivery::Settled ||
        !Predicate(X::ReservedTerminalProof(current,X::TerminalSlot::Retained))) return false;
    auto provider=+[](uint32 g,uint32 account,F::Admission& result)
    {
        return Protected::AdmitRetainedSuccessor(g,account,result)==
            decltype(CharacterDatabase)::PurchaseStepResult::VerifiedCommit;
    };
    auto successor=CharacterLoadLease::AcquireSuccessor(1303,1303,provider);
    return successor && Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1303 AND money=15000000)"
        " AND EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=1303 AND revision=2 AND revoked=1)"
        " AND EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid=1303 AND ordinal=1 AND HEX(origin_key)='A1')"
        " AND EXISTS (SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid=1303 AND revision=1 AND revoked=0)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1303)");
}
#endif

static bool SeedStoppedRealmFixtures()
{
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace P=IndividualProgressionAltPurchase;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    namespace Protected=IndividualProgressionProtectedPurchase;
    using R=decltype(CharacterDatabase)::PurchaseStepResult;
    auto seed=CharacterDatabase.BeginTransaction();
    for (uint32 guid:{1283u,1284u,1285u,1286u,1287u,1291u})
    {
        seed->Append(StringFormat("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
            " VALUES ({},93,'AltTest{}',1,1,0,60,40000000,'',0,0)",guid,guid));
        seed->Append(StringFormat("INSERT INTO character_settings(guid,source,data)"
            " VALUES ({},'ip_paid_expansion','0 0 0 1 0 0 0 0 ')",guid));
        seed->Append(StringFormat("INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES ({},66007,1)",guid));
        seed->Append(StringFormat("INSERT INTO ip_alt_legacy_authorization(character_guid,account_id,ceiling,earned_final_mask,audit_reference,revision,approved_at)"
            " VALUES ({},93,7,1,'SYNTHETIC-STOPPED-REALM',1,1800000000)",guid));
    }
    if (!Execute(seed)) return false;
    auto idle=[]()
    {
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (CharacterDatabase.DescribeCharacterWriteDiagnostics().outstanding &&
            std::chrono::steady_clock::now()<until)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };
    auto plan=[](uint32 guid)->X::Plan
    {
        P::Quote q{9290u+guid-1283u,guid,93,9999,P::Service::Tbc,7,7,0,0,0,1,1,25000000};
        P::Snapshot before{guid,93,40000000,P::StageBit(7),0,0,true,"0 0 0 1 0 0 0 0 "};
        return {q,before,*P::ExpectedAfter(q,before,1800000008),1800000008};
    };
    // Prior legacy committed effect and deliberately inconsistent unpaid
    // reservation are useful migration/restart fixtures too.
    idle();
    if (X::Submit(plan(1284))!=X::Result::VerifiedCommit ||
        X::SubmitOfflineReservation(plan(1287),true)!=X::Result::VerifiedCommit)
        return false;
    auto changed=CharacterDatabase.BeginTransaction();
    changed->Append("UPDATE characters SET money=39999999 WHERE guid=1287");
    if (!Execute(changed)) return false;
    idle();
    for (uint32 guid:{1285u,1286u,1283u,1291u})
    {
        auto p=plan(guid);
        auto owner=CharacterLoadLease::Acquire(guid);
        if (!owner) return false;
        owner.reset();
        if (guid==1285)
        {
            if (Protected::Deliver(p)!=X::OfflineDelivery::Settled) return false;
            continue;
        }
        if (CharacterDatabase.BeginCharacterPurchaseProtection(guid,p.quote.operationId)!=F::BeginResult::Protected)
            return false;
        auto dispatch=[&](X::OfflineStepSql const& step,F::Step kind)
        {
            return CharacterDatabase.TryAuthorizedPurchaseStepOnce(step.guid,step.operation,kind,
                step.precondition,step.transaction,step.proof);
        };
        if (dispatch(X::BuildOfflineHold(p),F::Step::Hold)!=R::VerifiedCommit) return false;
        if (guid==1286 &&
            (dispatch(X::BuildOfflineCancel(p,X::TerminalSlot::Retained),F::Step::Cancel)!=R::VerifiedCommit ||
             CharacterDatabase.EndCharacterPurchaseProtection(guid,p.quote.operationId)!=F::EndResult::Ended))
            return false;
        // 1283 and 1291 intentionally exit with verified unpaid holds.
        // The separate command-line candidate handles only 1291.
    }
    return Predicate("(SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid BETWEEN 1283 AND 1287)=5"
        " AND EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1291 AND operation_id=9298)");
}

static bool ReconcileStoppedRealmFixtures()
{
    namespace Protected=IndividualProgressionProtectedPurchase;
    namespace X=IndividualProgressionExclusiveExpansion;
    namespace F=Acore::CharacterWriteOrdering::Fence;
    using S=Protected::RecoveryState;
    constexpr S states[]={S::UnpaidReservation,S::CommittedEffect,S::PaidRetained,S::CancelledRetained};
    auto provider=+[](uint32 g,uint32 account,F::Admission& result)
    {
        return Protected::AdmitRetainedSuccessor(g,account,result)==
            decltype(CharacterDatabase)::PurchaseStepResult::VerifiedCommit;
    };
    if (!Predicate("(SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid BETWEEN 1283 AND 1287)=5"))
        return false;
    for (uint32 i=0;i<4;++i)
    {
        uint32 guid=1283+i;
        uint64 op=9290+i;
        auto state=states[i];
        if (CharacterDatabase.PendingCharacterHoldRelease(guid) ||
            CharacterLoadLease::AcquireSuccessor(guid,93,provider) ||
            MayLoadWithoutPendingPurchase(guid,true) ||
            Protected::InspectRetained(guid,93).state!=state ||
            Protected::BuildStoppedRealmDisposition(guid,94,op,state) ||
            Protected::BuildStoppedRealmDisposition(guid,93,op+100,state) ||
            Protected::BuildStoppedRealmDisposition(guid,93,op,S::Unverified) ||
            Protected::BuildStoppedRealmDisposition(guid,93,op,states[(i+1)%4]))
            return false;
        auto disposition=Protected::BuildStoppedRealmDisposition(guid,93,op,state);
        if (!disposition || !Predicate(disposition->precondition)) return false;
        // Only the disposable stopped-realm fixture invokes the generic
        // idle executor. No production command or automatic startup hook.
        auto result=CharacterDatabase.TryExclusiveIdleTransactionOnce(
            disposition->precondition,disposition->transaction,disposition->proof);
        std::printf("stopped realm fixture %u disposition result %d\n",guid,static_cast<int>(result));
        if (result!=X::Result::VerifiedCommit || !Predicate(disposition->proof) ||
            !MayLoadWithoutPendingPurchase(guid,true) ||
            Protected::BuildStoppedRealmDisposition(guid,93,op,state))
            return false;
    }
    // An inconsistent record remains held; no debit, refund or release.
    return Protected::InspectRetained(1287,93).state==S::Unverified &&
        !Protected::BuildStoppedRealmDisposition(1287,93,9294,S::UnpaidReservation) &&
        !MayLoadWithoutPendingPurchase(1287,true) &&
        Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1283 AND money=40000000)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1284 AND money=15000000)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1285 AND money=15000000)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1286 AND money=40000000)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1287 AND money=39999999)"
            " AND (SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id BETWEEN 9290 AND 9293 AND outcome=1)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id BETWEEN 9290 AND 9293 AND outcome=2)=2"
            " AND (SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid BETWEEN 1283 AND 1287)=1"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1291 AND account=93 AND money=40000000)"
            " AND EXISTS (SELECT 1 FROM ip_alt_resolution WHERE buyer_guid=1291 AND operation_id=9298 AND outcome=2)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1291)");
}

// Independent fresh-process fixture; requires a NEW disposable database
// with the full reviewed IP/Challenge and native candidate schemas.
// Do not mix with older deliberately inconsistent stopped-realm fixtures.
static DurableClaimKey NativeFinalFixtureKey(uint32 guid)
{
    return {guid,94,std::string(28,'A')+std::to_string(guid)};
}
static std::optional<DurableCharacterFence> NativeFinalFixtureFence(uint32 guid)
{
    auto k=NativeFinalFixtureKey(guid);
    auto row=CharacterDatabase.Query(
        "SELECT epoch FROM cosmic_character_owner_epoch WHERE guid={} AND account_id={} AND claim_token=UNHEX('{}')",
        k.guid,k.account,k.token);
    if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=1 || row->Fetch()[0].IsNull()) return {};
    DurableCharacterFence f{k,row->Fetch()[0].Get<uint64>(),1};
    if (!ManagedCharacterAdmissionSql::Valid(f)) return {};
    return f;
}
static bool SeedNativeFinalFixtures()
{
    using A=ManagedCharacterAdmissionSql;
    using S=ManagedFullSaveSql;
    if (!A::HasColdStartSchema() || !A::HasStoppedFinalRecoverySchema() ||
        !Predicate("NOT EXISTS (SELECT 1 FROM characters WHERE guid BETWEEN 1390 AND 1398)"
            " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE state NOT IN (1,2) OR state IS NULL)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE state NOT IN (1,2) OR state IS NULL)"
            " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending)"
            " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending_item)"))
        return false;
    auto seed=CharacterDatabase.BeginTransaction();
    for (uint32 guid=1390;guid<=1398;++guid)
        seed->Append(StringFormat("INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)"
            " VALUES ({},94,'FinTest{}',1,1,0,60,750000,'',0,1)",guid,guid));
    if (!Execute(seed)) return false;
    for (uint32 guid=1390;guid<=1398;++guid)
    {
        if (!Execute(A::BuildClaim(NativeFinalFixtureKey(guid),true))) return false;
        auto fence=NativeFinalFixtureFence(guid);
        if (!fence || !Predicate(A::Current(*fence))) return false;
        ManagedFullSave save{*fence,10000u+guid,750000,740000};
        bool final=guid!=1391;
        if (guid==1390)
        {
            // A native save without original inventory capture cannot
            // commit, even when the money and owner postimage matches.
            auto omitted=S::Begin(save,true,final,true);
            omitted->Append("UPDATE characters SET money=740000,online=0 WHERE guid=1390 AND account=94");
            S::Finish(omitted,save,true,final);
            if (Execute(omitted) || !Predicate(A::Current(*fence)) ||
                !Predicate("NOT EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE save_id=11390)"))
                return false;
        }
        auto tx=S::Begin(save,true,final,true);
        std::vector<ManagedInventorySaveRow> items;
        if (guid==1390)
        {
            ManagedInventorySaveRow item;
            item.item=901390; item.owner=guid; item.slot=23; item.kind=1;
            item.entry=6948; item.count=1; item.charges="0 0 0 0 0 ";
            item.enchantments=""; item.text="fixture";
            items.push_back(item);
        }
        if (!ManagedInventorySaveSql::AppendEvidence(tx,save.saveId,guid,items)) return false;
        if (guid==1390)
        {
            tx->Append("INSERT INTO item_instance(guid,itemEntry,owner_guid,count,charges,enchantments,text)"
                " VALUES (901390,6948,1390,1,'0 0 0 0 0 ','','fixture')");
            tx->Append("INSERT INTO character_inventory(guid,bag,slot,item) VALUES (1390,0,23,901390)");
        }
        tx->Append(StringFormat("UPDATE characters SET money=740000,online=0 WHERE guid={} AND account=94",guid));
        S::Finish(tx,save,true,final);
        if (!Execute(tx) || !Predicate(S::Proof(save,true,final))) return false;
    }
    // Deliberate fixture-only contradictions after verified transactions.
    // The pet flag is a negative test, NOT a simulated native pet save.
    auto faults=CharacterDatabase.BeginTransaction();
    faults->Append("UPDATE cosmic_character_full_save SET save_kind=0 WHERE guid=1392");
    faults->Append("UPDATE cosmic_character_full_save SET has_current_pet=1 WHERE guid=1393");
    faults->Append("INSERT INTO ip_alt_operation(operation_id,buyer_guid,buyer_account,session_epoch,service,start_stage,target_stage,"
        "ceiling_stage,reference_guid,reference_revision,state_revision,policy_revision,charge_copper,before_money,before_rewarded_mask,"
        "before_purchased_mask,before_travel_operation,before_expansion_raw,purchase_epoch)"
        " VALUES (21394,1394,94,9999,0,0,1,1,1390,1,1,1,10000,740000,0,0,0,NULL,1800000000)");
    faults->Append("INSERT INTO ip_alt_active_operation(buyer_guid,operation_id) VALUES (1394,21394)");
    faults->Append("UPDATE characters SET money=739999 WHERE guid=1395");
    faults->Append("UPDATE characters SET online=1 WHERE guid=1396");
    faults->Append("INSERT INTO naxx_challenge_run(guid,schema_version,activated_at) VALUES (1397,3,1800000000)");
    faults->Append("INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)"
        " VALUES (1397,'cost-of-living',1,1065353216,0,0)");
    faults->Append("INSERT INTO naxx_challenge_cost_profile(guid,riding_quarters,mount_quarters,class_quarters,"
        "profession_quarters,vendor_quarters,flight_quarters,repair_quarters) VALUES (1397,4,4,4,4,4,4,4)");
    faults->Append("INSERT INTO naxx_challenge_payment_attempt(guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)"
        " VALUES (1397,1,1,1,1,10000,740000,1800000000)");
    faults->Append("UPDATE cosmic_character_owner_active SET revision=3 WHERE guid=1398 AND revision=2");
    return Execute(faults) && Predicate("(SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 1390 AND 1398)=9"
        " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_release WHERE guid BETWEEN 1390 AND 1398)");
}
static bool ReconcileNativeFinalFixtures()
{
    using A=ManagedCharacterAdmissionSql;
    using S=ManagedFullSaveSql;
    using R=decltype(CharacterDatabase)::ExclusiveIdleResult;
    if (!A::HasColdStartSchema() || !A::HasStoppedFinalRecoverySchema() ||
        !Predicate("(SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 1390 AND 1398)=9"
            " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_release WHERE guid BETWEEN 1390 AND 1398)"))
        return false;
    constexpr char const* refusals[]={"ordinary receipt","historical receipt","pet-bearing receipt",
        "active IP purchase","changed gold","online character","unresolved Challenge payment","later owner revision"};
    for (uint32 guid=1391;guid<=1398;++guid)
    {
        auto original=NativeFinalFixtureFence(guid);
        bool refused=original && !S::BuildStoppedFinalDisposition(*original,10000u+guid);
        Check(refused,refusals[guid-1391]);
        if (!refused) return false;
    }
    auto original=NativeFinalFixtureFence(1390);
    if (!original) return false;
    auto wrong=*original; ++wrong.key.account;
    if (S::BuildStoppedFinalDisposition(wrong,11390) || S::BuildStoppedFinalDisposition(*original,11391)) return false;
    wrong=*original; ++wrong.revision;
    if (S::BuildStoppedFinalDisposition(wrong,11390)) return false;
    wrong=*original; wrong.key.token[0]='B';
    if (S::BuildStoppedFinalDisposition(wrong,11390)) return false;

    // Persisted item evidence must survive the process boundary.
    if (!Predicate(ManagedInventorySaveSql::Rows(11390,1390))) return false;
    auto itemDrift=CharacterDatabase.BeginTransaction();
    itemDrift->Append("UPDATE item_instance SET text='changed' WHERE guid=901390");
    if (!Execute(itemDrift) || S::BuildStoppedFinalDisposition(*original,11390)) return false;
    auto itemRestore=CharacterDatabase.BeginTransaction();
    itemRestore->Append("UPDATE item_instance SET text='fixture' WHERE guid=901390 AND owner_guid=1390");
    if (!Execute(itemRestore) || !Predicate(ManagedInventorySaveSql::Rows(11390,1390))) return false;

    auto stale=S::BuildStoppedFinalDisposition(*original,11390);
    if (!stale || !Predicate(stale->precondition)) return false;
    auto change=CharacterDatabase.BeginTransaction();
    change->Append("UPDATE characters SET money=739998 WHERE guid=1390 AND money=740000");
    if (!Execute(change)) return false;
    // Only this isolated test injects drift between build and execute.
    // Busy is not a successful refusal: wait only before the SQL attempt.
    auto once=[](S::StoppedFinalDisposition const& disposition)
    {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        do
        {
            auto result=CharacterDatabase.TryExclusiveIdleTransactionOnce(
                disposition.precondition,disposition.transaction,disposition.proof);
            if (result!=R::Busy) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now()<deadline);
        return R::Busy;
    };
    if (once(*stale)!=R::PreconditionRejected ||
        !Predicate("EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid=1390 AND revision=2)"
            " AND EXISTS (SELECT 1 FROM characters WHERE guid=1390 AND money=739998)"
            " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_release WHERE guid=1390)")) return false;
    auto restore=CharacterDatabase.BeginTransaction();
    restore->Append("UPDATE characters SET money=740000 WHERE guid=1390 AND money=739998");
    if (!Execute(restore)) return false;
    auto disposition=S::BuildStoppedFinalDisposition(*original,11390);
    if (!disposition || !Predicate(disposition->precondition) ||
        once(*disposition)!=R::VerifiedCommit || !Predicate(disposition->proof) ||
        S::BuildStoppedFinalDisposition(*original,11390)) return false;
    // No second mutation on replay; negative cases retain their holds.
    return Predicate("(SELECT COUNT(*) FROM cosmic_character_owner_release WHERE guid BETWEEN 1390 AND 1398)=1"
        " AND EXISTS (SELECT 1 FROM cosmic_character_owner_release WHERE guid=1390 AND final_revision=2)"
        " AND (SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 1391 AND 1398)=8"
        " AND EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1394 AND operation_id=21394)"
        " AND EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid=1397 AND resolution=0)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1390 AND account=94 AND money=740000 AND online=0)"
        " AND EXISTS (SELECT 1 FROM item_instance WHERE guid=901390 AND owner_guid=1390 AND BINARY text='fixture')"
        " AND EXISTS (SELECT 1 FROM character_inventory WHERE item=901390 AND guid=1390 AND bag=0 AND slot=23)"
        " AND EXISTS (SELECT 1 FROM cosmic_character_full_save_item WHERE save_id=11390 AND item=901390)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1395 AND money=739999)"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1396 AND online=1)");
}

int main(int argc,char** argv)
{
    if ((argc!=2 && argc!=3) || !SafeConnection(argv[1]) ||
        (argc==3 && std::string_view(argv[2])!="--reconcile-disposable-fixtures" &&
            std::string_view(argv[2])!="--seed-native-final-fixtures" &&
            std::string_view(argv[2])!="--reconcile-native-final-fixtures")) return 2;
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],2,1);
    if (CharacterDatabase.Open() || !CharacterDatabase.PrepareStatements()) return 2;
    if (!Predicate("BINARY DATABASE()=BINARY 'ip_paid_harness'"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"
        " AND NOT EXISTS (SELECT 1 FROM harness_alt_lease_active WHERE guid=1220)"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=1220)"))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }

    if (argc==3)
    {
        auto mode=std::string_view(argv[2]);
        if (mode=="--seed-native-final-fixtures")
            Check(SeedNativeFinalFixtures(),"seed isolated native final-save recovery cases");
        else if (mode=="--reconcile-native-final-fixtures")
            Check(ReconcileNativeFinalFixtures(),"fresh process native final retirement preserves gold and refuses stale/held receipts");
        else
            Check(ReconcileStoppedRealmFixtures(),"fresh process exact stopped-realm dispositions preserve balances and refuse inconsistent hold");
        CharacterDatabase.Close(); MySQL::Library_End();
        return failures?1:0;
    }

    // The session-bound retirement cases now require the reviewed
    // shared payment schema. Missing/partial optional tables must not
    // enter a native query path that aborts on missing columns.
    if (!Predicate("(SELECT COUNT(*) FROM information_schema.COLUMNS c"
        " JOIN information_schema.TABLES t ON t.TABLE_SCHEMA=c.TABLE_SCHEMA AND BINARY t.TABLE_NAME=BINARY c.TABLE_NAME"
        " WHERE c.TABLE_SCHEMA=DATABASE() AND t.TABLE_TYPE='BASE TABLE' AND t.ENGINE='InnoDB'"
        " AND BINARY c.TABLE_NAME=BINARY 'naxx_challenge_payment_attempt'"
        " AND BINARY c.COLUMN_NAME IN ('guid','open_guid','resolution'))=3"))
    {
        std::puts("FAIL final-save retirement fixture requires reviewed Challenge payment schema");
        CharacterDatabase.Close(); MySQL::Library_End(); return 2;
    }

    SessionLeases leases;
    // Synthetic fixture is exclusive apart from controlled test operations.
    // Earlier writer drain and detached-player proofs are fixture assumptions,
    // NOT assertions about a real WorldSession or production writers.
    Owner first{1220,1,"C05C0000000000000000000000000001"};
    bool const claimed=Execute(Claim(first));
    auto epoch=Epoch(first);
    SessionIdentity id{first.guid,first.account,epoch};
    SnapshotIdentity identity{id,1,1};
    auto exact=Holder(first.guid), other=Holder(first.guid);
    BoundLoginSnapshot binding;
    bool const ready=claimed && epoch && Current(first) && leases.BeginLoad(id) &&
        binding.Authorize(leases,{identity,true,true,true},exact);
    Check(ready,"durable claim authorizes exact holder before submission");
    if (!ready || !other) { CharacterDatabase.Close(); MySQL::Library_End(); return 1; }
    auto otherRead=CharacterDatabase.DelayQueryHolderSnapshotOnce(other);
    otherRead.m_future.get();
    Check(other->HasCompletedReadOnlySnapshot() && !binding.Complete(leases,*other,Current(first)),
        "different successful holder cannot activate exact binding");
    auto read=CharacterDatabase.DelayQueryHolderSnapshotOnce(exact);
    read.m_future.get();
    Check(binding.Complete(leases,*exact,Current(first)) &&
        !binding.Complete(leases,*exact,Current(first)) &&
        !leases.MayAdmitOrdinaryWork(id,1),"exact snapshot accepted once but not active during construction");
    Check(leases.BeginClose(id) && !leases.MayPrepareFinalSave(id,1),
        "failed construction cannot prepare final Player save");
    Check(Execute(Release(first,1)) && Released(first,epoch) &&
        leases.Retire({id,1,true,true,true,true}),"failed construction retires only after durable release");

    Owner second{1220,1,"C05C0000000000000000000000000002"};
    bool const secondClaim=Execute(Claim(second));
    auto nextEpoch=Epoch(second);
    SessionIdentity next{second.guid,second.account,nextEpoch};
    SnapshotIdentity nextIdentity{next,1,2};
    auto pending=Holder(second.guid);
    BoundLoginSnapshot nextBinding;
    bool const nextReady=secondClaim && nextEpoch>epoch && Current(second) &&
        leases.BeginLoad(next) && nextBinding.Authorize(leases,{nextIdentity,true,true,true},pending);
    Check(nextReady,"successor receives distinct durable epoch and query identity");
    if (!nextReady) { CharacterDatabase.Close(); MySQL::Library_End(); return 1; }
    auto pendingRead=CharacterDatabase.DelayQueryHolderSnapshotOnce(pending);
    Check(leases.BeginClose(next),"cancel while holder is in flight");
    pendingRead.m_future.get();
    Check(pending->HasCompletedReadOnlySnapshot() &&
        !nextBinding.Complete(leases,*pending,Current(second)) &&
        !leases.MayPrepareFinalSave(next,1),"late successful canceled holder cannot activate");
    Check(Execute(Release(second,1)) && Released(second,nextEpoch) &&
        leases.Retire({next,1,true,true,true,true}),"drained canceled holder releases exact lease");

    Owner third{1220,1,"C05C0000000000000000000000000003"};
    bool const thirdClaim=Execute(Claim(third));
    auto thirdEpoch=Epoch(third);
    SessionIdentity thirdId{third.guid,third.account,thirdEpoch};
    SnapshotIdentity thirdIdentity{thirdId,1,3};
    auto stale=Holder(third.guid);
    BoundLoginSnapshot staleBinding;
    bool const thirdReady=thirdClaim && thirdEpoch>nextEpoch && Current(third) &&
        leases.BeginLoad(thirdId) && staleBinding.Authorize(leases,{thirdIdentity,true,true,true},stale);
    Check(thirdReady,"third exact lease acquired");
    if (!thirdReady) { CharacterDatabase.Close(); MySQL::Library_End(); return 1; }
    auto staleRead=CharacterDatabase.DelayQueryHolderSnapshotOnce(stale);
    staleRead.m_future.get();
    // Explicit test injection: retire durable claim before delivery, so the
    // post-query fence check must reject even a successful SQL snapshot.
    Check(Execute(Release(third,1)) && Released(third,thirdEpoch),"inject retired durable fence");
    Check(stale->HasCompletedReadOnlySnapshot() && !Current(third) &&
        !staleBinding.Complete(leases,*stale,Current(third)) &&
        !leases.MayAdmitOrdinaryWork(thirdId,1),"successful snapshot with retired durable fence is rejected");
    Check(leases.BeginClose(thirdId) && leases.Retire({thirdId,1,true,true,true,true}) &&
        leases.Drained(),"exact local retirement after authoritative release");
    Check(OrderedReadWrite(),"shared read/write ordering fixture retires cleanly");
    Check(FencedSaves(),"durable ordinary save fence fixture retires cleanly");
    Check(SavePurchaseRelog(true),"combined committed TBC purchase and save lifecycle");
    Check(SavePurchaseRelog(false),"combined rejected TBC purchase and save lifecycle");
    Check(CancelUnreservedPurchase(false),"cancel unreserved purchase with positive durable fence");
    Check(CancelUnreservedPurchase(true),"reservation wins competing cancellation then is fenced without payment");
    Check(EffectWinsRejection(),"winning effect recovered as commit without second payment");
    Check(ManagedAdmission(),"candidate Core durable admission lifecycle");
    Check(ManagedOrderedLogin(),"durable claim and ordered login snapshot share exact ticket");
    Check(ManagedMoneySaveLifecycle(),"candidate Core managed money save lifecycle");
    Check(ManagedCoordinatorLifecycle(),"shared coordinator admission/save/retirement lifecycle");
    Check(SharedManagedPurchase(true),"shared Core ownership committed purchase");
    Check(SharedManagedPurchase(false),"shared Core ownership rejected purchase");
    Check(CoordinatorPurchase(true),"one coordinator commits purchase and subsequent managed save");
    Check(CoordinatorPurchase(false),"one coordinator rejects reserved purchase and subsequent managed save");
    Check(ExclusiveExpansionPurchase(false),"exclusive TBC atomic debit, receipt, replay refusal and settlement");
    Check(ExclusiveExpansionPurchase(true),"exclusive Wrath atomic debit, receipt, replay refusal and settlement");
    Check(ExclusiveFreeReference(),"free reference automatic, unlink, relink and stale replay rejection");
    Check(ExclusiveTravelPurchase(),"exclusive travel debit, reference revision fence, recovery and settlement");
    Check(ExclusiveVanillaPurchase(),"exclusive Vanilla single tier and bundle, exact price and provenance");
    Check(AuditedLegacyEligibility(),"audited legacy reference proof is distinct from earned final milestone; revoke and wrong account refused");
    Check(ExclusiveE1Passage(),"settled purchased stage7 authorizes actual TBC debit without granting stage8");
    Check(FreshEventSave(),"fresh event normal-save append, ownership, marker, duplicate and rollback checks");
    Check(NewCharacterReceipt(),"new character unpaid receipt, duplicate refusal and creation rollback");
    Check(AtomicOfflinePassage(),"atomic offline passage debit and settlement, online refusal, rollback and replay");
    Check(DurableOfflineReservation(),"durable unpaid reservation blocks admission, cancels without debit, revalidates and settles once");
    Check(AllServiceReservedDelivery(),"shared offline reservation and settlement for all five paid services including E1");
    Check(ExactDetachedReferenceSelection(),"exact detached reference selection, automatic higher candidate, stale receipt and safe cancellation");
    Check(RetainedTerminalIntegration(),"real IP retained paid/cancelled terminal and exact successor admission");
    Check(GuardedAccountTransfer(),"guarded account transfer compares original owner and preserves money");
    Check(ProtectedAllServiceDelivery(),"all five protected services retain terminal hold and admit exact successor");
    Check(ProtectedTransferScope(),"owner-approved protected history transfer refusal preserves buyer and reference records");
    Check(NaturalHistoryTransferScope(),"natural and revoked history transfer refused; clean history remains eligible");
#ifdef COSMIC_TEST_BOUND_EARNED_EVIDENCE
    Check(BoundEarnedDebitAssertions(),"bound source revocation stale hold/debit rolled back, independent legacy delivery once");
#endif
    Check(FirstLoadStaleSaveRefused(),"explicit stale pre-first-purchase save refused without balance mutation");
    Check(ActiveMarkerWriterFence(),"stale active IP marker delete refused; ordinary active quest remains neutral");
    Check(Predicate("EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"),
        "login fixtures leave exact original character gold");
    Check(SeedStoppedRealmFixtures(),"seed five prior-process recovery cases for separate disposable process");
    CharacterDatabase.Close(); MySQL::Library_End();
    return failures?1:0;
}
