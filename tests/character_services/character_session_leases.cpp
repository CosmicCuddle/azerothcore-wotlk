// Deferred source cases. No native build approved.
#include "../../src/server/database/Database/CharacterSessionLeases.h"
#include <cassert>
using namespace Acore::CharacterWriteOrdering;
int main()
{
    SessionLeases leases(2);
    SessionIdentity a{10,42,100}, next{10,42,101}, b{20,42,102};
    assert(leases.BeginLoad(a) && !leases.BeginLoad(next));
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    AdmissionEvidence proof{a,1,true,true,false,true};
    assert(!leases.Admit(proof)); // pending purchase on restart
    proof.unresolvedSlotClear = true;
    assert(leases.Admit(proof));
    assert(leases.MayAdmitOrdinaryWork(a,1));
    assert(!leases.MayAdmitOrdinaryWork(next,1));
    assert(leases.HoldPurchase(a,1,700));
    assert(!leases.HoldPurchase(a,1,701));
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    assert(leases.BeginLoad(b));
    assert(leases.Admit({b,2,true,true,true,true}));
    assert(leases.MayAdmitOrdinaryWork(b,2));
    assert(leases.BeginClose(a) && !leases.BeginLoad(next));
    assert(!leases.MayPrepareFinalSave(a,1));
    assert(!leases.Retire({a,1,true,true,true}));
    assert(!leases.ResolvePurchase({next,1,700,true,true,true}));
    assert(!leases.ResolvePurchase({a,2,700,true,true,true}));
    assert(!leases.ResolvePurchase({a,1,701,true,true,true}));
    assert(!leases.ResolvePurchase({a,1,700,true,false,true}));
    assert(leases.ResolvePurchase({a,1,700,true,true,true}));
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    assert(leases.MayPrepareFinalSave(a,1));
    assert(!leases.Retire({a,1,false,true,true}));
    assert(leases.Retire({a,1,true,true,true}));
    assert(leases.BeginLoad(next));
    assert(!leases.Admit(proof)); // old holder callback
    assert(leases.BeginClose(next));
    assert(!leases.Retire({next,0,true,true,false}));
    assert(leases.Retire({next,0,true,true,true}));
    assert(leases.CloseAdmission() && !leases.Drained());
    assert(!leases.BeginLoad(a));
    assert(!leases.MayAdmitOrdinaryWork(b,2));
    assert(leases.BeginClose(b));
    assert(leases.Retire({b,2,true,true,true}) && leases.Drained());
}
