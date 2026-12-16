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
}
