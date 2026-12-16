// REP Balance & Gates: observational provenance, not reward eligibility.
#pragma once
#include <cstdint>
#include "CreatureSummonReputationEncounter.h"

namespace CreatureSummonReputation
{
constexpr bool IsReviewedSpell(std::uint32_t spell)
{
    return spell == 40632 || spell == 40640 || spell == 40642 || spell == 40644;
}

// Observation of the native removal loop, not a payment or access decision.
// A second removal pass or another reagent row makes the evidence ambiguous.
struct ReagentObservation
{
    bool started = false, seen = false, ambiguous = false;
    std::uint32_t before = 0, after = 0;

    constexpr void Begin()
    {
        if (started)
            ambiguous = true;
        started = true;
    }

    constexpr void Record(std::uint32_t item, std::uint32_t requested,
        std::uint32_t previous, std::uint32_t remaining)
    {
        if (!started || seen || item != 32620 || requested != 10)
        {
            ambiguous = true;
            return;
        }
        seen = true;
        before = previous;
        after = remaining;
    }

    constexpr bool ExactDelta() const
    {
        return started && seen && !ambiguous && before >= after && before - after == 10;
    }
};

struct Origin
{
    std::uint32_t spell = 0, entry = 0, properties = 0, map = 0, zone = 0;
    std::uint8_t effect = 255;
    ReagentObservation reagents{};
    SkullPileObservation skullPile{};
};

constexpr bool IsReviewedPair(std::uint32_t spell, std::uint32_t entry)
{
    return (spell == 40632 && entry == 23163) ||
           (spell == 40640 && entry == 23165) ||
           (spell == 40642 && entry == 23161) ||
           (spell == 40644 && entry == 23162);
}

// Called only after the actual wild summon returned successfully.
// This does not establish altar interaction, payment or recipient access.
constexpr Origin Capture(std::uint32_t spell, std::uint32_t entry,
    std::uint32_t properties, std::uint32_t map, std::uint32_t zone,
    std::uint8_t effect, bool selfPlayerCast, bool normalCostPath,
    bool exactTemporarySummon)
{
    if (!IsReviewedPair(spell, entry) || effect != 0 || properties != 64 ||
        map != 530 || zone != 3519 || !selfPlayerCast || !normalCostPath ||
        !exactTemporarySummon)
        return {};
    return {spell, entry, properties, map, zone, effect, {}, {}};
}

// Transport a copy of the actual victim's observation only on native kill credit.
// Neither this copy nor a matching record establishes recipient access or payment.
constexpr Origin ForNativeKill(Origin const& origin, bool nativeKillCredit,
    std::uint32_t sourceEntry, std::uint32_t victimEntry,
    std::uint32_t map, std::uint64_t spawnId)
{
    if (!nativeKillCredit || spawnId || !IsReviewedPair(origin.spell, origin.entry) ||
        origin.entry != sourceEntry || origin.entry != victimEntry ||
        origin.map != map || map != 530 || origin.zone != 3519 ||
        origin.properties != 64 || origin.effect != 0)
        return {};
    return origin;
}

constexpr bool SameObservation(Origin const& a, Origin const& b)
{
    return a.spell == b.spell && a.entry == b.entry && a.properties == b.properties &&
        a.map == b.map && a.zone == b.zone && a.effect == b.effect &&
        a.reagents.started == b.reagents.started && a.reagents.seen == b.reagents.seen &&
        a.reagents.ambiguous == b.reagents.ambiguous && a.reagents.before == b.reagents.before &&
        a.reagents.after == b.reagents.after &&
        a.skullPile.spell == b.skullPile.spell && a.skullPile.entry == b.skullPile.entry &&
        a.skullPile.map == b.skullPile.map && a.skullPile.zone == b.skullPile.zone &&
        a.skullPile.altarGuid == b.skullPile.altarGuid && a.skullPile.action == b.skullPile.action &&
        a.skullPile.questIncomplete == b.skullPile.questIncomplete &&
        a.skullPile.questRewarded == b.skullPile.questRewarded &&
        a.skullPile.selectedNativeMenu == b.skullPile.selectedNativeMenu;
}
}
