#include "ManagedRepairRequestInterlock.h"
#include <cassert>
#include <cstdio>
#include <thread>
#include <atomic>
#include <memory>
#include <new>
#include <type_traits>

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
    static_assert(!std::is_copy_constructible_v<ManagedRepairRequestInterlock>);
    static_assert(!std::is_move_constructible_v<ManagedRepairRequestInterlock>);
    static_assert(!std::is_copy_constructible_v<ManagedRepairRequestInterlock::LegacyScope>);
    static_assert(!std::is_move_constructible_v<ManagedRepairRequestInterlock::LegacyScope>);
    // Cleanup must not dereference a destroyed interlock (or its session).
    // This deliberately tests cleanup only; continuing gameplay after
    // session destruction is still forbidden.
    {
        auto old=std::make_unique<ManagedRepairRequestInterlock>();
        auto scope=old->TryEnterLegacy();
        assert(scope);
        old.reset();
    }
    // Reuse the exact same storage. Retiring the old scope must not
    // decrement the successor session's independent managed marker.
    alignas(ManagedRepairRequestInterlock) unsigned char storage[sizeof(ManagedRepairRequestInterlock)];
    auto* successor=static_cast<ManagedRepairRequestInterlock*>(nullptr);
    {
        auto* old=::new (static_cast<void*>(storage)) ManagedRepairRequestInterlock;
        auto scope=old->TryEnterLegacy();
        assert(scope);
        old->~ManagedRepairRequestInterlock();
        successor=::new (static_cast<void*>(storage)) ManagedRepairRequestInterlock;
        assert(successor->TryHold(99,3));
    }
    assert(successor->Matches(99,3));
    assert(!successor->TryEnterLegacy());
    assert(successor->Release(99,3));
    successor->~ManagedRepairRequestInterlock();

    // The scope may finish on the original producer thread after the
    // owner is retired elsewhere. Synchronize admission before teardown;
    // no concurrent call into a destroyed interlock is allowed.
    auto retiring=std::make_unique<ManagedRepairRequestInterlock>();
    auto* borrowed=retiring.get();
    entered=false;
    finish=false;
    std::thread retiringProducer([&]{
        auto scope=borrowed->TryEnterLegacy();
        assert(scope);
        entered=true;
        while (!finish.load()) std::this_thread::yield();
    });
    while (!entered.load()) std::this_thread::yield();
    retiring.reset();
    finish=true;
    retiringProducer.join();
    std::puts("PASS native repair request interlock excludes active legacy scopes and refuses new requests during exact managed hold");
    std::puts("PASS retired admission cleanup and exact storage reuse cannot access retired session or successor marker");
}
