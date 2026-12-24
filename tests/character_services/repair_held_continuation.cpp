#include "../../src/server/database/Database/CharacterWriteOrdering.h"
#include <cassert>
using namespace Acore::CharacterWriteOrdering;
int main()
{
    Queue q;
    auto a=q.Admit({42,43}).value();
    auto b=q.Admit({43}).value();
    auto c=q.Admit({44}).value();
    assert(q.TryStart(a));
    assert(!q.ContinueHeldDelivery(a));
    assert(q.DatabaseFinished(a,DatabaseOutcome::Unknown));
    assert(!q.ContinueHeldDelivery(a));
    assert(q.Reconciled(a,ReconciledOutcome::VerifiedCommit));
    assert(!q.TryStart(b));
    assert(q.ContinueHeldDelivery(a));
    assert(q.State(a)==Phase::Running);
    assert(!q.ContinueHeldDelivery(a));
    assert(!q.TryStart(b));
    assert(q.TryStart(c));
    assert(q.DatabaseFinished(a,DatabaseOutcome::Unknown));
    assert(!q.TryStart(b));
    assert(!q.Drained());
    Queue rejected;
    auto d=rejected.Admit({42}).value();
    assert(rejected.TryStart(d));
    assert(rejected.DatabaseFinished(d,DatabaseOutcome::NotCommitted));
    assert(!rejected.ContinueHeldDelivery(d));
}
