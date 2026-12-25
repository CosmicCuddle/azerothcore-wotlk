#include "ManagedRepairQuotePrice.h"
#include <cassert>
#include <cstdio>
#include <limits>
int main()
{
    using namespace Acore::ManagedRepairQuotePrice;
    constexpr std::uint32_t cap=2147483646u;
    assert(NativeCopper(25,100,3,1.5,0.9f,1.0f,cap)==303);
    assert(NativeCopper(99,100,1,0.1,0.0f,1.0f,cap)==1);
    assert(!NativeCopper(100,100,3,1,1,1,cap));
    assert(!NativeCopper(101,100,3,1,1,1,cap));
    assert(!NativeCopper(0,65535,65535,1,1,1,cap));
    assert(!NativeCopper(0,100,3,-1,1,1,cap));
    assert(!NativeCopper(0,100,3,1,-1,1,cap));
    assert(!NativeCopper(0,100,3,1,1,std::numeric_limits<float>::infinity(),cap));
    assert(!NativeCopper(0,100,3,1,1,10000000.0f,cap));
    assert(NeutralProfileCopper(303,8,cap)==606);
    assert(NeutralProfileCopper(3,5,cap)==3);
    assert(!NeutralProfileCopper(cap,20,cap));
    assert(!NeutralProfileCopper(303,3,cap));
    assert(!NeutralProfileCopper(303,21,cap));
    assert(!NeutralProfileCopper(0,8,cap));
    assert(Matches(303,8,606,606,606,cap));
    assert(!Matches(303,8,605,606,606,cap));
    assert(!Matches(303,8,606,605,606,cap));
    assert(!Matches(303,8,606,606,605,cap));
    assert(!Matches(303,8,1212,1212,2000,cap));
    std::puts("PASS managed repair native truncation, minimum, neutral profile and exact quote/funds refusal");
}
