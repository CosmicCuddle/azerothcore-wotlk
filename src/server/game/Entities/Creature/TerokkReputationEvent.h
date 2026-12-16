// REP: value-only observation of the delayed Terokk event, not eligibility.
#pragma once
#include <cstdint>

namespace TerokkReputation
{
// The altar is observed before the native menu clear/despawn. No extra gate.
struct AltarObservation
{
    std::uint64_t caster = 0, altarGuid = 0;
    std::uint32_t entry = 0, map = 0, zone = 0;
    bool selectedNativeMenu = false, offeringPresent = false;
};

constexpr AltarObservation ObserveAltar(std::uint64_t caster, std::uint64_t altarGuid,
    std::uint32_t entry, std::uint32_t map, std::uint32_t zone,
    bool sameLiveMap, bool selectedNativeMenu)
{
    if (!caster || !altarGuid || entry != 185928 || map != 530 || zone != 3519 || !sameLiveMap)
        return {};
    return {caster, altarGuid, entry, map, zone, selectedNativeMenu, false};
}

constexpr bool MatchesAltar(AltarObservation const& altar, std::uint64_t caster, std::uint32_t map)
{
    return caster && altar.caster == caster && altar.altarGuid && altar.entry == 185928 &&
        altar.map == map && map == 530 && altar.zone == 3519;
}

struct CastEvent
{
    std::uint64_t caster = 0;
    std::uint32_t spell = 0, event = 0, map = 0;
    std::uint8_t effect = 255;
    AltarObservation altar{};
};

constexpr CastEvent ObserveCast(std::uint32_t spell, std::uint32_t event,
    std::uint32_t map, std::uint8_t effect, std::uint64_t caster,
    bool livePlayer, bool normalCostPath, AltarObservation const& altar = {})
{
    if (spell != 41004 || event != 15014 || map != 530 || effect != 0 ||
        !caster || !livePlayer || !normalCostPath)
        return {};
    return {caster, spell, event, map, effect, MatchesAltar(altar, caster, map) ? altar : AltarObservation{}};
}

struct ScheduledEvent
{
    CastEvent cast{};
    std::uint32_t delay = 0, entry = 0, duration = 0;
};

constexpr ScheduledEvent ObserveSchedule(CastEvent const& cast,
    std::uint64_t source, std::uint32_t map, std::uint32_t event,
    std::uint32_t delay, std::uint32_t command, std::uint32_t entry,
    std::uint32_t duration, std::uint32_t checkExists, bool exactEventTable,
    bool singleRow)
{
    if (!ObserveCast(cast.spell, cast.event, cast.map, cast.effect, cast.caster, true, true).caster ||
        source != cast.caster || map != cast.map || event != cast.event ||
        delay != 4 || command != 10 || entry != 21838 || duration != 600000 ||
        checkExists != 1 || !exactEventTable || !singleRow)
        return {};
    return {cast, delay, entry, duration};
}

struct SpawnEvent
{
    ScheduledEvent scheduled{};
    std::uint32_t birthZone = 0;
};

constexpr SpawnEvent ObserveSpawn(ScheduledEvent const& action,
    std::uint64_t source, std::uint64_t summoner, std::uint32_t map,
    std::uint32_t entry, std::uint32_t zone, std::uint64_t spawnId,
    bool liveSourceOnQueueMap, bool liveSummonOnQueueMap)
{
    if (!action.cast.caster || action.entry != 21838 || action.delay != 4 ||
        action.duration != 600000 || source != action.cast.caster ||
        summoner != source || map != action.cast.map || entry != action.entry ||
        spawnId || !liveSourceOnQueueMap || !liveSummonOnQueueMap)
        return {};
    return {action, zone};
}

// Copy only the actual delayed summon record on matching native kill credit.
constexpr SpawnEvent ForNativeKill(SpawnEvent const& origin, bool nativeKill,
    std::uint32_t sourceEntry, std::uint32_t victimEntry, std::uint32_t map,
    std::uint64_t spawnId, std::uint64_t summoner)
{
    auto const& action = origin.scheduled;
    auto const& cast = action.cast;
    if (!nativeKill || spawnId || sourceEntry != 21838 || victimEntry != sourceEntry ||
        action.entry != sourceEntry || action.delay != 4 || action.duration != 600000 ||
        !cast.caster || cast.caster != summoner || cast.spell != 41004 || cast.event != 15014 ||
        cast.map != map || map != 530 || cast.effect != 0)
        return {};
    return origin;
}

constexpr bool SameObservation(SpawnEvent const& a, SpawnEvent const& b)
{
    auto const& x = a.scheduled;
    auto const& y = b.scheduled;
    auto const& m = x.cast.altar;
    auto const& n = y.cast.altar;
    return a.birthZone == b.birthZone && x.delay == y.delay && x.entry == y.entry &&
        x.duration == y.duration && x.cast.caster == y.cast.caster && x.cast.spell == y.cast.spell &&
        x.cast.event == y.cast.event && x.cast.map == y.cast.map && x.cast.effect == y.cast.effect &&
        m.caster == n.caster && m.altarGuid == n.altarGuid && m.entry == n.entry && m.map == n.map &&
        m.zone == n.zone && m.selectedNativeMenu == n.selectedNativeMenu && m.offeringPresent == n.offeringPresent;
}
}
