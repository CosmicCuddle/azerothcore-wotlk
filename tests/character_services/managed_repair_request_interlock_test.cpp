#include "ManagedRepairRequestInterlock.h"
#include <cassert>
#include <cstdio>
#include <thread>
#include <atomic>

using Acore::CharacterWriteOrdering::ManagedRepairRequestInterlock;
int main()
{
    ManagedRepairRequestInterlock gate,other;
    ManagedRepairRequestInterlock::LegacyScope refused;
    assert(!refused);
    assert(!gate.TryHold(0,1));
    assert(!gate.TryHold(1,0));
    {
        auto first=gate.TryEnterLegacy();
        auto second=gate.TryEnterLegacy();
        assert(first && second);
        assert(!gate.TryHold(11,2));
    }
    assert(gate.TryHold(11,2));
    assert(gate.Matches(11,2));
    unsigned calls=0;
    auto freeRepair=[&]()->std::uint32_t { ++calls; return 0; };
    assert(!gate.TryRunLegacyRepair(freeRepair) && calls==0);
    assert(!gate.TryHold(12,2));
    assert(!gate.Release(12,2));
    assert(!gate.Release(11,3));
    std::thread competing([&]{auto blocked=gate.TryEnterLegacy(); assert(!blocked);});
    competing.join();
    { auto independent=other.TryEnterLegacy(); assert(independent); }
    assert(gate.Release(11,2));
    assert(!gate.Release(11,2));
    auto freeResult=gate.TryRunLegacyRepair(freeRepair);
    assert(freeResult.has_value() && *freeResult==0 && calls==1);
    auto batch=gate.TryRunLegacyRepair([&]()->std::uint32_t {
        assert(!gate.TryHold(14,2)); // entire batch admitted
        ++calls;
        return 123;
    });
    assert(batch && *batch==123 && calls==2);
    try { (void)gate.TryRunLegacyRepair([]()->std::uint32_t { throw 1; }); }
    catch (int) {}
    assert(gate.TryHold(15,2));
    assert(gate.Release(15,2));
    std::atomic<bool> entered=false,finish=false;
    std::thread active([&]{
        auto scope=gate.TryEnterLegacy();
        assert(scope);
        entered=true;
        while (!finish.load()) std::this_thread::yield();
    });
    while (!entered.load()) std::this_thread::yield();
    assert(!gate.TryHold(13,2));
    finish=true;
    active.join();
    assert(gate.TryHold(13,2));
    assert(!gate.TryEnterLegacy());
    assert(gate.Release(13,2));
    assert(gate.TryEnterLegacy());
    std::puts("PASS native repair request interlock excludes active legacy scopes and refuses new requests during exact managed hold");
}
