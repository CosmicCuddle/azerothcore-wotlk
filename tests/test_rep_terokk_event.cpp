#include "TerokkReputationEvent.h"
#include <cassert>
#include <iostream>
using namespace TerokkReputation;
int main()
{
    unsigned checks = 0;
    for (unsigned f = 0; f < 128; ++f)
    {
        auto c = ObserveCast(f&1 ? 41004 : 41003, f&2 ? 15014 : 1,
            f&4 ? 530 : 0, f&8 ? 0 : 1, f&16 ? 7 : 0, f&32, f&64);
        assert(bool(c.caster) == (f == 127)); ++checks;
    }
    auto c = ObserveCast(41004, 15014, 530, 0, 7, true, true);
    for (unsigned f = 0; f < 1024; ++f)
    {
        auto a = ObserveSchedule(c, f&1 ? 7 : 8, f&2 ? 530 : 0, f&4 ? 15014 : 1,
            f&8 ? 4 : 0, f&16 ? 10 : 15, f&32 ? 21838 : 23163,
            f&64 ? 600000 : 1, f&128 ? 1 : 0, f&256, f&512);
        assert(bool(a.cast.caster) == (f == 1023)); ++checks;
    }
    auto a = ObserveSchedule(c, 7, 530, 15014, 4, 10, 21838, 600000, 1, true, true);
    auto b = ObserveSchedule(ObserveCast(41004,15014,530,0,8,true,true),8,530,15014,4,10,21838,600000,1,true,true);
    for (unsigned f = 0; f < 128; ++f)
    {
        auto spawned = ObserveSpawn(a, f&1 ? 7 : 8, f&2 ? 7 : 8, f&4 ? 530 : 0,
            f&8 ? 21838 : 23163, 3519, f&16 ? 0 : 1, f&32, f&64);
        assert(bool(spawned.scheduled.cast.caster) == (f == 127)); ++checks;
    }
    assert(!ObserveSpawn(b,7,7,530,21838,3519,0,true,true).scheduled.cast.caster); ++checks;
    assert(!ObserveSpawn({},7,7,530,21838,3519,0,true,true).scheduled.cast.caster); ++checks;
    auto spawn = ObserveSpawn(a,7,7,530,21838,3520,0,true,true);
    assert(spawn.birthZone == 3520 && spawn.scheduled.cast.caster == 7); ++checks;
    c.caster = 9;
    assert(a.cast.caster == 7 && b.cast.caster == 8); ++checks;
    std::cout << checks << " assertions passed\n";
}
