#include "TerokkReputationEvent.h"
#include <cassert>
#include <iostream>
using namespace TerokkReputation;
int main()
{
    unsigned checks = 0;
    for (unsigned f = 0; f < 8192; ++f)
    {
        auto altar = ObserveAltar(f&1 ? 7 : 8, f&2 ? 9 : 0, f&4 ? 185928 : 185913,
            f&8 ? 530 : 0, f&16 ? 3519 : 0, f&32, f&64);
        altar.offeringPresent = f&128;
        auto cast = ObserveCast(41004,15014,530,0,7,true,true,altar);
        bool matched = (f & 63) == 63;
        assert(bool(cast.altar.altarGuid) == matched); ++checks;
        assert(cast.altar.selectedNativeMenu == (matched && bool(f&64))); ++checks;
        assert(cast.altar.offeringPresent == (matched && bool(f&128))); ++checks;
        auto action = ObserveSchedule(cast,7,530,15014,4,10,21838,600000,1,true,true);
        auto origin = ObserveSpawn(action,7,7,530,21838,3519,0,true,true);
        auto transported = ForNativeKill(origin, f&256, f&512 ? 21838 : 23163,
            f&1024 ? 21838 : 23163, f&2048 ? 530 : 0, f&4096 ? 0 : 1, 7);
        bool native = (f&7936) == 7936;
        assert(bool(transported.scheduled.cast.caster) == native); ++checks;
        assert(SameObservation(transported, native ? origin : SpawnEvent{})); ++checks;
        assert(!ForNativeKill(origin,true,21838,21838,530,0,8).scheduled.cast.caster); ++checks;
    }
    auto altar = ObserveAltar(7,9,185928,530,3519,true,true);
    auto cast = ObserveCast(41004,15014,530,0,7,true,true,altar);
    auto a = ObserveSchedule(cast,7,530,15014,4,10,21838,600000,1,true,true);
    auto origin = ObserveSpawn(a,7,7,530,21838,3519,0,true,true);
    auto b = origin;
#define CHECK_FIELD(field, val) b = origin; b.field = val; assert(!SameObservation(origin,b)); assert(!SameObservation(b,origin)); checks += 2
    CHECK_FIELD(birthZone, 0); CHECK_FIELD(scheduled.delay, 0); CHECK_FIELD(scheduled.entry, 0);
    CHECK_FIELD(scheduled.duration, 0); CHECK_FIELD(scheduled.cast.caster, 0); CHECK_FIELD(scheduled.cast.spell, 0);
    CHECK_FIELD(scheduled.cast.event, 0); CHECK_FIELD(scheduled.cast.map, 0); CHECK_FIELD(scheduled.cast.effect, 1);
    CHECK_FIELD(scheduled.cast.altar.caster, 0); CHECK_FIELD(scheduled.cast.altar.altarGuid, 0);
    CHECK_FIELD(scheduled.cast.altar.entry, 0); CHECK_FIELD(scheduled.cast.altar.map, 0);
    CHECK_FIELD(scheduled.cast.altar.zone, 0); CHECK_FIELD(scheduled.cast.altar.selectedNativeMenu, false);
    CHECK_FIELD(scheduled.cast.altar.offeringPresent, true);
#undef CHECK_FIELD
    assert(SameObservation(ForNativeKill(origin,true,21838,21838,530,0,7),origin)); ++checks;
    std::cout << checks << " assertions passed\n";
}
