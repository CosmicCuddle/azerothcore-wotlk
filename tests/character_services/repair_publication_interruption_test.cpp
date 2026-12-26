#include "RepairPublicationInterruption.h"
#include <cassert>
#include <cstdio>
#include <barrier>
#include <thread>
#include <type_traits>

using Gate=Acore::CharacterWriteOrdering::RepairPublicationInterruption;
using Phase=Gate::Phase;
using Boundary=Gate::Boundary;
int main()
{
    static_assert(!std::is_copy_constructible_v<Gate>);
    static_assert(!std::is_move_constructible_v<Gate>);
    Gate invalid(0,1);
    assert(!invalid.TryClaim(0,1,Phase::Reservation));
    assert(!invalid.Interrupt(0,1));
    Gate before(10,2);
    assert(!before.Interrupt(11,2));
    assert(!before.Interrupt(10,3));
    assert(!before.TryClaim(10,3,Phase::Reservation));
    assert(!before.TryClaim(10,2,Phase::Effect));
    assert(before.Interrupt(10,2)==Boundary::BeforeReservationClaim);
    assert(before.Interrupt(10,2)==Boundary::BeforeReservationClaim);
    assert(!before.TryClaim(10,2,Phase::Reservation));
    Gate reserved(11,2);
    assert(reserved.TryClaim(11,2,Phase::Reservation));
    assert(!reserved.TryClaim(11,2,Phase::Reservation));
    assert(reserved.Interrupt(11,2)==Boundary::AfterReservationClaim);
    assert(!reserved.TryClaim(11,2,Phase::Effect));
    Gate paid(12,2);
    assert(paid.TryClaim(12,2,Phase::Reservation));
    assert(paid.TryClaim(12,2,Phase::Effect));
    assert(!paid.TryClaim(12,2,Phase::Effect));
    assert(paid.Interrupt(12,2)==Boundary::AfterEffectClaim);
    assert(paid.Interrupt(12,2)==Boundary::AfterEffectClaim);
    Gate successor(12,3);
    assert(!successor.Interrupt(12,2));
    assert(successor.TryClaim(12,3,Phase::Reservation));
    assert(successor.TryClaim(12,3,Phase::Effect));

    // Race each claim against an interruption. A single linearized winner
    // is required, not a particular scheduler ordering or SQL outcome.
    for (auto phase:{Phase::Reservation,Phase::Effect})
    {
        for (unsigned i=0;i<128;++i)
        {
            Gate race(100+i,4);
            if (phase==Phase::Effect)
                assert(race.TryClaim(100+i,4,Phase::Reservation));
            std::barrier start(2);
            bool claimed=false;
            std::thread submit([&]{start.arrive_and_wait(); claimed=race.TryClaim(100+i,4,phase);});
            start.arrive_and_wait();
            auto interrupted=race.Interrupt(100+i,4);
            submit.join();
            assert(interrupted);
            if (phase==Phase::Reservation)
            {
                assert(*interrupted==(claimed?Boundary::AfterReservationClaim:Boundary::BeforeReservationClaim));
                assert(!race.TryClaim(100+i,4,Phase::Effect));
            }
            else
                assert(*interrupted==(claimed?Boundary::AfterEffectClaim:Boundary::AfterReservationClaim));
            assert(!race.TryClaim(100+i,4,phase));
            assert(race.Interrupt(100+i,4)==interrupted);
        }
    }
    std::puts("PASS exact interruption identity, irreversible claims, and 256 concurrent claim/interrupt races");
}
