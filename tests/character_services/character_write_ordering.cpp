// Deferred C++ source tests; no native build authorized.
#include "../../src/server/database/Database/CharacterWriteOrdering.h"
#include <cassert>
#include <atomic>
#include <thread>
using namespace Acore::CharacterWriteOrdering;

int main()
{
    Queue q(8,4);
    assert(!q.Admit({}) && !q.Admit({0}) && !q.Admit({1,2,3,4,5}));
    auto a = q.Admit({10});
    auto b = q.Admit({20,10,10});
    auto c = q.Admit({20});
    auto d = q.Admit({30});
    assert(a && b && c && d);
    assert(q.TakeReady() == a);
    assert(q.TakeReady() == d);
    assert(!q.TakeReady());
    assert(q.DatabaseFinished(*a,DatabaseOutcome::Unknown));
    assert(q.State(*a) == Phase::Uncertain);
    assert(!q.Delivered(*a,true));
    assert(!q.DatabaseFinished(*a,DatabaseOutcome::Committed));
    assert(q.DatabaseFinished(*d,DatabaseOutcome::Committed));
    assert(q.Delivered(*d,true));
    assert(!q.TakeReady());
    assert(q.Reconciled(*a,ReconciledOutcome::VerifiedCommit));
    assert(!q.TakeReady()); // delivery still holds
    assert(q.Delivered(*a,false));
    assert(q.State(*a) == Phase::Uncertain && !q.TakeReady());
    assert(q.Reconciled(*a,ReconciledOutcome::VerifiedCommit));
    assert(q.Delivered(*a,true));
    assert(q.TakeReady() == b && !q.TakeReady());
    assert(q.DatabaseFinished(*b,DatabaseOutcome::NotCommitted));
    assert(q.Delivered(*b,true));
    assert(q.TakeReady() == c);
    q.CloseAdmission();
    assert(!q.Admit({50}) && !q.Drained());
    assert(q.DatabaseFinished(*c,DatabaseOutcome::Committed));
    assert(q.Delivered(*c,true) && q.Drained());
    assert(!q.Delivered(*c,true));
    Queue capped(1,1);
    assert(capped.Admit({1}) && !capped.Admit({2}));
    // Competing consumers cannot dispatch a shared key simultaneously.
    Queue concurrent(4,2);
    auto x = concurrent.Admit({1,2}), y = concurrent.Admit({2});
    std::atomic<unsigned> dispatched{0};
    auto claim = [&] { if (concurrent.TakeReady()) ++dispatched; };
    std::thread one(claim), two(claim);
    one.join(); two.join();
    assert(dispatched == 1 && concurrent.State(*x) == Phase::Running);
    assert(concurrent.State(*y) == Phase::Queued);
}
