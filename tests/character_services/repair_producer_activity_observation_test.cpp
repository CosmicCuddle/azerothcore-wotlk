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
    std::puts("PASS selected producer observation is dormant until armed, monotonic across repeated changes and concurrent records; not a lock");
}
