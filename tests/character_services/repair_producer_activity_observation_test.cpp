#include "RepairProducerActivityObservation.h"
#include <cassert>
#include <cstdio>
#include <thread>

using Acore::CharacterWriteOrdering::RepairProducerActivityObservation;
int main()
{
    RepairProducerActivityObservation a,b;
    assert(!a.Unchanged(0));
    a.Record(); // dormant, no armed operation
    auto first=a.Arm();
    assert(first==1 && a.Unchanged(first));
    b.Record();
    assert(a.Unchanged(first));
    a.Record();
    a.Record(); // even if the value is restored, activity remains visible
    assert(!a.Unchanged(first));
    auto second=a.Arm();
    assert(second==3 && a.Unchanged(second));
    std::thread one([&]{ for (int i=0;i<1000;++i) a.Record(); });
    std::thread two([&]{ for (int i=0;i<1000;++i) a.Record(); });
    one.join(); two.join();
    assert(!a.Unchanged(second));
    assert(a.Arm()==2003);
    assert(b.Arm()==1);
    assert(a.Unchanged(2003));
    using namespace Acore::CharacterWriteOrdering;
    using Gate=RepairPublicationInterruption;
    using Signal=RepairProducerInterruptionSignal;
    auto token=std::make_shared<Gate>(100,2);
    auto signal=std::make_shared<Signal const>(token,100,2);
    auto wrong=std::make_shared<Signal const>(token,100,3);
    auto stamp=a.Arm();
    assert(!a.BindMandatoryInterruption(wrong,100,3));
    assert(a.BindMandatoryInterruption(signal,100,2));
    assert(!a.BindMandatoryInterruption(signal,100,2));
    assert(a.MatchesMandatoryInterruption(signal));
    assert(token->TryClaim(100,2,Gate::Phase::Reservation));
    std::thread producer([&]{a.RecordMandatory();});
    producer.join();
    assert(!a.Unchanged(stamp));
    assert(!token->TryClaim(100,2,Gate::Phase::Effect));
    assert(!a.UnbindMandatoryInterruption(wrong));
    assert(a.UnbindMandatoryInterruption(signal));
    auto successor=std::make_shared<Gate>(101,3);
    auto next=std::make_shared<Signal const>(successor,101,3);
    assert(a.BindMandatoryInterruption(next,101,3));
    assert(signal->Interrupt()==Gate::Boundary::AfterReservationClaim);
    assert(successor->TryClaim(101,3,Gate::Phase::Reservation));
    assert(!a.UnbindMandatoryInterruption(signal));
    assert(successor->TryClaim(101,3,Gate::Phase::Effect));
    a.RecordMandatory();
    assert(next->Interrupt()==Gate::Boundary::AfterEffectClaim);
    assert(a.UnbindMandatoryInterruption(next));
    token.reset();
    assert(signal->Interrupt()==Gate::Boundary::AfterReservationClaim);
    std::puts("PASS selected producer observation is dormant until armed, monotonic across repeated changes and concurrent records; not a lock");
}
