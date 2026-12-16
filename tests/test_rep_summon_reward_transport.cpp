#include "CreatureSummonReputationOrigin.h"
#include <cassert>
#include <iostream>
using namespace CreatureSummonReputation;

int main()
{
    constexpr std::uint32_t spells[] = {40632, 40642, 40640, 40644};
    constexpr std::uint32_t entries[] = {23163, 23161, 23165, 23162};
    unsigned checks = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        for (unsigned flags = 0; flags < 1024; ++flags)
        {
            Origin o = Capture(spells[i], entries[i], 64, 530, 3519, 0, true, true, true);
            if (flags & 1) o.reagents.Begin();
            if (flags & 2) o.reagents.Record(32620, 10, 20, 10);
            if (flags & 4) o.skullPile = ObserveSkullPile(spells[i], 185913, 530, 3519, 7,
                static_cast<std::uint8_t>(i + 1), true, flags & 8, flags & 16);
            auto source = flags & 32 ? entries[i] : entries[(i + 1) % 4];
            auto victim = flags & 64 ? entries[i] : entries[(i + 1) % 4];
            auto map = flags & 128 ? 530u : 0u;
            auto spawn = flags & 256 ? 0u : 1u;
            bool native = flags & 512;
            auto copy = ForNativeKill(o, native, source, victim, map, spawn);
            bool expected = (flags & 992) == 992;
            assert(SameObservation(copy, expected ? o : Origin{})); ++checks;
            assert((copy.spell != 0) == expected); ++checks;
            // Changing the original after transport cannot alter the copy.
            if (expected) { o.reagents.before++; assert(!SameObservation(o, copy)); ++checks; }
        }
        Origin o = Capture(spells[i], entries[i], 64, 530, 3519, 0, true, true, true);
        assert(SameObservation(ForNativeKill({}, true, entries[i], entries[i], 530, 0), {})); ++checks;
        auto b = o; b.spell = 41004; assert(SameObservation(ForNativeKill(b, true, entries[i], entries[i], 530, 0), {})); ++checks;
        b = o; b.properties++; assert(SameObservation(ForNativeKill(b, true, entries[i], entries[i], 530, 0), {})); ++checks;
        b = o; b.zone++; assert(SameObservation(ForNativeKill(b, true, entries[i], entries[i], 530, 0), {})); ++checks;
        b = o; b.effect++; assert(SameObservation(ForNativeKill(b, true, entries[i], entries[i], 530, 0), {})); ++checks;
#define CHECK_FIELD(field, value) b = o; b.field = value; assert(!SameObservation(o, b)); assert(!SameObservation(b, o)); checks += 2
        CHECK_FIELD(spell, 1); CHECK_FIELD(entry, 1); CHECK_FIELD(properties, 1);
        CHECK_FIELD(map, 1); CHECK_FIELD(zone, 1); CHECK_FIELD(effect, 1);
        CHECK_FIELD(reagents.started, true); CHECK_FIELD(reagents.seen, true);
        CHECK_FIELD(reagents.ambiguous, true); CHECK_FIELD(reagents.before, 1); CHECK_FIELD(reagents.after, 1);
        CHECK_FIELD(skullPile.spell, 1); CHECK_FIELD(skullPile.entry, 1); CHECK_FIELD(skullPile.map, 1);
        CHECK_FIELD(skullPile.zone, 1); CHECK_FIELD(skullPile.altarGuid, 1); CHECK_FIELD(skullPile.action, 1);
        CHECK_FIELD(skullPile.questIncomplete, true); CHECK_FIELD(skullPile.questRewarded, true);
#undef CHECK_FIELD
    }
    std::cout << checks << " assertions passed\n";
}
