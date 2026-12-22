// Deferred source tests; no native compilation authorized.
#include "../../src/server/database/Database/OrderedCharacterTransactionDispatcher.h"

#include <cassert>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace Acore::CharacterWriteOrdering;

struct FakeTransaction
{
    std::size_t count = 0;
    std::size_t GetSize() const { return count; }
};

struct FakePool
{
    struct Result { std::future<bool> m_future; };
    std::vector<std::promise<bool>> promises;
    bool throwOnSubmit = false;
    std::shared_ptr<FakeTransaction> BeginTransaction()
    {
        return std::make_shared<FakeTransaction>();
    }
    Result AsyncCommitTransactionOnce(std::shared_ptr<FakeTransaction> tx)
    {
        assert(tx && tx->count);
        if (throwOnSubmit)
            throw std::runtime_error("simulated ambiguous submission");
        promises.emplace_back();
        return {promises.back().get_future()};
    }
};

int main()
{
    FakePool pool;
    TransactionDispatcher<FakePool> d(pool,9001,8,4,2);
    unsigned built = 0;
    auto build = [&](auto& tx) { ++built; tx->count = 1; return true; };
    auto a = d.Admit({10},100,build);
    auto b = d.Admit({10,20},101,build);
    auto c = d.Admit({20},102,build);
    auto independent = d.Admit({30},103,build);
    assert(a && b && c && independent && !d.Admit({40},100,build));
    assert(built == 0);
    assert(d.Pump() && built == 2 && pool.promises.size() == 2);
    assert(!d.Recovery(*a) && !d.TakeDelivery(*a));
    pool.promises[0].set_value(false);
    pool.promises[1].set_value(true);
    assert(d.Pump() && built == 2);
    auto unknown = d.Recovery(*a), acknowledged = d.Recovery(*independent);
    assert(unknown && unknown->observation == Observation::MissingAcknowledgement);
    assert(acknowledged && acknowledged->observation == Observation::Acknowledged);
    assert(!d.TakeDelivery(*independent)); // true is not durable proof
    auto wrongEpoch = *unknown; ++wrongEpoch.dispatcherEpoch;
    assert(!d.AcceptVerifiedOutcome(wrongEpoch,ReconciledOutcome::VerifiedCommit));
    auto wrong = *unknown; ++wrong.operationId;
    assert(!d.AcceptVerifiedOutcome(wrong,ReconciledOutcome::VerifiedCommit));
    assert(d.AcceptVerifiedOutcome(*acknowledged,ReconciledOutcome::VerifiedCommit));
    auto delivery = d.TakeDelivery(*independent);
    assert(delivery && !d.TakeDelivery(*independent));
    assert(d.CompleteDelivery(*delivery,true));
    assert(d.AcceptVerifiedOutcome(*unknown,ReconciledOutcome::VerifiedNoEffect));
    delivery = d.TakeDelivery(*a);
    assert(delivery && d.CompleteDelivery(*delivery,false));
    assert(!d.AcceptVerifiedOutcome(*unknown,ReconciledOutcome::VerifiedCommit));
    assert(!d.CompleteDelivery(*delivery,true));
    auto fresh = d.Recovery(*a);
    assert(fresh && fresh->generation != unknown->generation);
    assert(d.AcceptVerifiedOutcome(*fresh,ReconciledOutcome::VerifiedNoEffect));
    assert(d.CompleteDelivery(*d.TakeDelivery(*a),true));
    assert(d.Pump() && built == 3);
    pool.promises[2].set_value(true);
    assert(d.Pump() && built == 3);
    assert(d.AcceptVerifiedOutcome(*d.Recovery(*b),ReconciledOutcome::VerifiedCommit));
    assert(d.CompleteDelivery(*d.TakeDelivery(*b),true));
    assert(d.Pump() && built == 4);
    pool.promises[3].set_value(true);
    assert(d.Pump());
    assert(d.AcceptVerifiedOutcome(*d.Recovery(*c),ReconciledOutcome::VerifiedCommit));
    assert(d.CompleteDelivery(*d.TakeDelivery(*c),true));
    auto empty = d.Admit({10},104,[](auto&) { return true; });
    auto oversized = d.Admit({20},105,[](auto& tx) { tx->count=3; return true; });
    auto throwing = d.Admit({30},106,[](auto&) -> bool { throw std::runtime_error("build"); });
    assert(empty && oversized && throwing && d.Pump());
    for (auto ticket : {*empty,*oversized,*throwing})
    {
        auto recovery = d.Recovery(ticket);
        assert(recovery && recovery->observation == Observation::NeverSubmitted);
        assert(!d.AcceptVerifiedOutcome(*recovery,ReconciledOutcome::VerifiedCommit));
        assert(d.AcceptVerifiedOutcome(*recovery,ReconciledOutcome::VerifiedNoEffect));
        assert(d.CompleteDelivery(*d.TakeDelivery(ticket),true));
    }
    pool.throwOnSubmit = true;
    auto uncertainSubmit = d.Admit({10},107,build);
    assert(uncertainSubmit && d.Pump());
    assert(d.Recovery(*uncertainSubmit)->observation == Observation::MissingAcknowledgement);
    assert(d.CloseAdmission() && !d.Drained() && !d.Admit({90},108,build));
    assert(d.AcceptVerifiedOutcome(*d.Recovery(*uncertainSubmit),ReconciledOutcome::VerifiedNoEffect));
    assert(d.CompleteDelivery(*d.TakeDelivery(*uncertainSubmit),true));
    assert(d.Drained());
    bool refused = false;
    std::thread outsider([&] { refused = !d.Pump(); });
    outsider.join();
    assert(refused);

    // Reads and writes use ONE queue; acknowledgement alone cannot let
    // either a snapshot or subsequent writer overtake owner reconciliation.
    FakePool mixedPool;
    TransactionDispatcher<FakePool> mixed(mixedPool,9002);
    std::promise<void> snapshotPromise;
    unsigned submitted=0;
    auto prior=mixed.Admit({10,20},200,build);
    auto read=mixed.AdmitSnapshot(10,201,[&](Ticket ticket)
    {
        assert(ticket!=0);
        ++submitted;
        return snapshotPromise.get_future();
    });
    auto later=mixed.Admit({10},202,build);
    auto independentWrite=mixed.Admit({30},203,build);
    assert(prior && read && later && independentWrite && mixed.Pump());
    assert(mixedPool.promises.size()==2 && submitted==0);
    mixedPool.promises[0].set_value(true);
    mixedPool.promises[1].set_value(true);
    assert(mixed.Pump() && submitted==0);
    assert(mixed.AcceptVerifiedOutcome(*mixed.Recovery(*prior),ReconciledOutcome::VerifiedCommit));
    auto priorDelivery=mixed.TakeDelivery(*prior);
    assert(priorDelivery && mixed.Pump() && submitted==0);
    assert(mixed.CompleteDelivery(*priorDelivery,true));
    assert(mixed.Pump() && submitted==1 && mixedPool.promises.size()==2);
    snapshotPromise.set_value();
    assert(mixed.Pump() && mixedPool.promises.size()==2);
    auto readProof=mixed.Recovery(*read);
    assert(readProof && readProof->snapshot && readProof->observation==Observation::SnapshotFutureReady);
    assert(!mixed.AcceptVerifiedOutcome(*readProof,ReconciledOutcome::VerifiedNoEffect));
    assert(!mixed.AcceptVerifiedSnapshot(*readProof,SnapshotDisposition::ReadyForOwner,false,true));
    assert(!mixed.AcceptVerifiedSnapshot(*readProof,SnapshotDisposition::ReadyForOwner,true,false));
    assert(mixed.AcceptVerifiedSnapshot(*readProof,SnapshotDisposition::ReadyForOwner,true,true));
    assert(!mixed.TakeDelivery(*read));
    auto snapshotDelivery=mixed.TakeSnapshotDelivery(*read);
    assert(snapshotDelivery && !mixed.TakeSnapshotDelivery(*read));
    assert(mixed.Pump() && mixedPool.promises.size()==2);
    assert(mixed.CompleteSnapshotDelivery(*snapshotDelivery,false));
    assert(!mixed.CompleteSnapshotDelivery(*snapshotDelivery,true));
    assert(mixed.Pump() && mixedPool.promises.size()==2);
    auto retry=mixed.Recovery(*read);
    assert(retry && retry->generation!=readProof->generation);
    assert(!mixed.AcceptVerifiedSnapshot(*readProof,SnapshotDisposition::Discarded,true,false));
    assert(!mixed.AcceptVerifiedSnapshot(*retry,SnapshotDisposition::ReadyForOwner,true,true));
    assert(mixed.AcceptVerifiedSnapshot(*retry,SnapshotDisposition::Discarded,true,false));
    assert(mixed.CompleteSnapshotDelivery(*mixed.TakeSnapshotDelivery(*read),true));
    assert(mixed.Pump() && mixedPool.promises.size()==3);
    mixedPool.promises[2].set_value(true);
    assert(mixed.Pump());
    for (auto ticket:{*later,*independentWrite})
    {
        assert(mixed.AcceptVerifiedOutcome(*mixed.Recovery(ticket),ReconciledOutcome::VerifiedCommit));
        assert(mixed.CompleteDelivery(*mixed.TakeDelivery(ticket),true));
    }
    auto broken=mixed.AdmitSnapshot(10,204,[](Ticket)
    {
        std::promise<void> promise;
        return promise.get_future();
    });
    assert(broken && mixed.Pump() && mixed.Pump());
    auto brokenProof=mixed.Recovery(*broken);
    assert(brokenProof && brokenProof->observation==Observation::MissingAcknowledgement);
    assert(!mixed.AcceptVerifiedSnapshot(*brokenProof,SnapshotDisposition::ReadyForOwner,true,true));
    assert(!mixed.AcceptVerifiedSnapshot(*brokenProof,SnapshotDisposition::Discarded,false,false));
    assert(mixed.AcceptVerifiedSnapshot(*brokenProof,SnapshotDisposition::Discarded,true,false));
    assert(mixed.CompleteSnapshotDelivery(*mixed.TakeSnapshotDelivery(*broken),true));
    assert(mixed.CloseAdmission() && mixed.Drained());

    // A save producer must acquire the lane before clearing dirty state,
    // changing gold or collecting its SQL preimage. No stale deferred SQL.
    FakePool prepPool;
    TransactionDispatcher<FakePool> prep(prepPool,9004,8,4,2);
    auto permit=prep.TryReservePreparation({10,20},300);
    assert(permit && !prep.TryReservePreparation({20},301));
    std::promise<void> queuedRead;
    auto blocked=prep.AdmitSnapshot(20,302,[&](Ticket){ return queuedRead.get_future(); });
    auto independentPermit=prep.TryReservePreparation({30},303);
    assert(blocked && independentPermit && prep.Pump() && prepPool.promises.empty());
    assert(!prep.TryReservePreparation({10},304));
    auto bad=*permit; ++bad.dispatcherEpoch;
    assert(!prep.AbandonPreparation(bad));
    bool wrongOwner=false;
    std::thread otherOwner([&] { wrongOwner=!prep.AbandonPreparation(*permit); });
    otherOwner.join();
    assert(wrongOwner);
    auto prepared=prepPool.BeginTransaction();
    prepared->count=1;
    assert(prep.SubmitPrepared(*permit,std::move(prepared)));
    assert(!prep.AbandonPreparation(*permit));
    assert(!prep.SubmitPrepared(*permit,prepPool.BeginTransaction()));
    assert(prepPool.promises.size()==1);
    assert(prep.AbandonPreparation(*independentPermit));
    auto noSubmit=prep.Recovery(independentPermit->ticket);
    assert(noSubmit && noSubmit->observation==Observation::NeverSubmitted);
    assert(!prep.AcceptVerifiedOutcome(*noSubmit,ReconciledOutcome::VerifiedCommit));
    assert(prep.AcceptVerifiedOutcome(*noSubmit,ReconciledOutcome::VerifiedNoEffect));
    assert(prep.CompleteDelivery(*prep.TakeDelivery(independentPermit->ticket),true));
    prepPool.promises[0].set_value(true);
    assert(prep.Pump() && !prep.TryReservePreparation({20},305));
    assert(prep.AcceptVerifiedOutcome(*prep.Recovery(permit->ticket),ReconciledOutcome::VerifiedCommit));
    auto saveDelivery=prep.TakeDelivery(permit->ticket);
    assert(saveDelivery && prep.Pump() && !prep.TryReservePreparation({20},306));
    assert(prep.CompleteDelivery(*saveDelivery,true));
    // Older queued snapshot still blocks the new producer, even after
    // the earlier save is completely reconciled.
    assert(!prep.TryReservePreparation({20},307));
    assert(prep.Pump());
    queuedRead.set_value();
    assert(prep.Pump());
    assert(prep.AcceptVerifiedSnapshot(*prep.Recovery(*blocked),SnapshotDisposition::Discarded,true,false));
    assert(prep.CompleteSnapshotDelivery(*prep.TakeSnapshotDelivery(*blocked),true));
    assert(prep.CloseAdmission() && prep.Drained());

    // Same ticket across reservation/effect/settlement. Old phase permits
    // and observations cannot submit or release later phases.
    FakePool purchasePool;
    TransactionDispatcher<FakePool> purchases(purchasePool,9006);
    auto reserve=purchases.TryReservePurchasePreparation({10},600);
    auto laterPurchase=purchases.Admit({10},601,build);
    auto phaseTx=[&] { auto tx=purchasePool.BeginTransaction(); tx->count=1; return tx; };
    assert(reserve && laterPurchase && purchases.SubmitPrepared(*reserve,phaseTx()));
    assert(purchases.Pump() && purchasePool.promises.size()==1);
    purchasePool.promises[0].set_value(true);
    assert(purchases.Pump());
    auto reserved=purchases.Recovery(reserve->ticket);
    assert(reserved && !purchases.AcceptVerifiedOutcome(*reserved,ReconciledOutcome::VerifiedCommit));
    assert(!purchases.AdvancePurchasePhase(*reserved,PurchasePhaseProof::EffectObservedCommit));
    auto readyProof=[] { return [] { return std::optional<bool>(true); }; };
    assert(!purchases.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified));
    assert(!purchases.StartPurchaseReadback(*reserved,PurchasePhaseProof::SettlementCommit,readyProof));
    assert(purchases.StartPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified,[] { return [] { return std::optional<bool>(false); }; }));
    assert(purchases.Pump() && !purchases.HasVerifiedPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified));
    std::optional<bool> delayedProof;
    assert(purchases.StartPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified,[&] { return [&] { return delayedProof; }; }));
    assert(!purchases.StartPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified,readyProof));
    assert(purchases.Pump() && !purchases.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified));
    delayedProof=true;
    assert(purchases.Pump() && purchases.HasVerifiedPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified));
    auto effect=purchases.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified);
    assert(effect && effect->ticket==reserve->ticket && !purchases.SubmitPrepared(*reserve,phaseTx()));
    assert(!purchases.AdvancePurchasePhase(*reserved,PurchasePhaseProof::ReservationVerified));
    assert(purchases.SubmitPrepared(*effect,phaseTx()));
    purchasePool.promises[1].set_value(false);
    assert(purchases.Pump() && purchasePool.promises.size()==2);
    auto observed=purchases.Recovery(effect->ticket);
    assert(observed && !purchases.AcceptVerifiedOutcome(*observed,ReconciledOutcome::VerifiedNoEffect));
    assert(!purchases.StartPurchaseReadback(*reserved,PurchasePhaseProof::ReservationVerified,readyProof));
    assert(purchases.StartPurchaseReadback(*observed,PurchasePhaseProof::EffectNoEffectCandidate,readyProof) && purchases.Pump());
    auto fence=purchases.AdvancePurchasePhase(*observed,PurchasePhaseProof::EffectNoEffectCandidate);
    assert(fence && fence->purchasePhase==PurchasePhase::RejectionFence && !purchases.SubmitPrepared(*effect,phaseTx()));
    assert(purchases.SubmitPrepared(*fence,phaseTx()));
    purchasePool.promises[2].set_value(true);
    assert(purchases.Pump() && purchasePool.promises.size()==3);
    auto fenced=purchases.Recovery(fence->ticket);
    assert(fenced && !purchases.AcceptVerifiedOutcome(*fenced,ReconciledOutcome::VerifiedNoEffect));
    assert(!purchases.AdvancePurchasePhase(*fenced,PurchasePhaseProof::RejectionFenced));
    assert(purchases.StartPurchaseReadback(*fenced,PurchasePhaseProof::RejectionFenced,readyProof) && purchases.Pump());
    auto settle=purchases.AdvancePurchasePhase(*fenced,PurchasePhaseProof::RejectionFenced);
    assert(settle && settle->purchasePhase==PurchasePhase::Settlement && !purchases.SubmitPrepared(*fence,phaseTx()));
    assert(purchases.SubmitPrepared(*settle,phaseTx()));
    purchasePool.promises[3].set_value(true);
    assert(purchases.Pump() && purchasePool.promises.size()==4);
    auto settled=purchases.Recovery(settle->ticket);
    assert(settled && !purchases.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedCommit));
    assert(!purchases.AcceptVerifiedOutcome(*observed,ReconciledOutcome::VerifiedNoEffect));
    assert(!purchases.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedNoEffect));
    assert(!purchases.StartPurchaseReadback(*settled,PurchasePhaseProof::SettlementCommit,readyProof));
    assert(purchases.StartPurchaseReadback(*settled,PurchasePhaseProof::SettlementNoEffect,readyProof) && purchases.Pump());
    assert(purchases.AcceptVerifiedOutcome(*settled,ReconciledOutcome::VerifiedNoEffect));
    assert(purchases.CompleteDelivery(*purchases.TakeDelivery(settle->ticket),true));
    assert(purchases.Pump() && purchasePool.promises.size()==5);
    purchasePool.promises[4].set_value(true);
    assert(purchases.Pump());
    assert(purchases.AcceptVerifiedOutcome(*purchases.Recovery(*laterPurchase),ReconciledOutcome::VerifiedCommit));
    assert(purchases.CompleteDelivery(*purchases.TakeDelivery(*laterPurchase),true));
    assert(purchases.CloseAdmission() && purchases.Drained());

    FakePool aliasPool;
    TransactionDispatcher<FakePool> aliases(aliasPool,9005);
    auto aliasPermit=aliases.TryReservePreparation({10},400);
    auto tx=aliasPool.BeginTransaction();
    tx->count=1;
    auto retained=tx;
    assert(aliasPermit && !aliases.SubmitPrepared(*aliasPermit,std::move(tx)));
    assert(aliasPool.promises.empty());
    auto aliasProof=aliases.Recovery(aliasPermit->ticket);
    assert(aliasProof && aliasProof->observation==Observation::NeverSubmitted);
    assert(aliases.AcceptVerifiedOutcome(*aliasProof,ReconciledOutcome::VerifiedNoEffect));
    assert(aliases.CompleteDelivery(*aliases.TakeDelivery(aliasPermit->ticket),true));
    auto shutdownPermit=aliases.TryReservePreparation({10},401);
    assert(shutdownPermit && aliases.CloseAdmission() && !aliases.Drained());
    assert(!aliases.TryReservePreparation({20},402));
    assert(aliases.AbandonPreparation(*shutdownPermit));
    assert(aliases.AcceptVerifiedOutcome(*aliases.Recovery(shutdownPermit->ticket),ReconciledOutcome::VerifiedNoEffect));
    assert(aliases.CompleteDelivery(*aliases.TakeDelivery(shutdownPermit->ticket),true));
    assert(aliases.Drained());
}
