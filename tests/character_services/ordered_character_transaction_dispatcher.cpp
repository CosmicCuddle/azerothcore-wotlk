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
}
