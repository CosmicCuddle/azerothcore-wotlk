// REP: observe exact custom Totem of Kar'dash ambush summons, not eligibility.
#pragma once
#include <cstdint>

namespace MurkbloodReputation
{
struct Encounter
{
    std::uint64_t captiveGuid = 0, starterGuid = 0, captiveSpawn = 0;
    std::uint32_t captive = 0, quest = 0, wave = 0, map = 0;
};

constexpr bool MatchesEncounter(Encounter const& e)
{
    if (!e.captiveGuid || !e.starterGuid || e.map != 530)
        return false;
    return (e.captive == 18210 && e.captiveSpawn == 65108 && e.quest == 9868 && (e.wave == 0 || e.wave == 6)) ||
        (e.captive == 18209 && e.captiveSpawn == 84459 && e.quest == 9879 && (e.wave == 0 || e.wave == 9));
}

constexpr bool MatchesWave(Encounter const& e, std::uint32_t entry, std::uint32_t duration)
{
    if (!MatchesEncounter(e))
        return false;
    if (e.quest == 9868 && e.wave == 0)
        return duration == 25000 && (entry == 18202 || entry == 18203 || entry == 18211);
    if (e.quest == 9868 && e.wave == 6)
        return duration == 25000 && (entry == 18202 || entry == 18207);
    if (e.quest == 9879 && e.wave == 0)
        return duration == 50000 && (entry == 18203 || entry == 18207 || entry == 18211);
    return duration == 25000 && (entry == 18202 || entry == 18211);
}

struct Origin
{
    Encounter encounter{};
    std::uint32_t entry = 0, duration = 0, birthZone = 0;
};

constexpr Origin Capture(Encounter const& e, std::uint32_t requestedEntry,
    std::uint32_t actualEntry, std::uint32_t duration, std::uint32_t birthZone,
    std::uint64_t actualSummoner, std::uint64_t spawnId, bool observedEscort,
    bool sameLiveMap, bool normalSummon)
{
    if (!observedEscort || !sameLiveMap || !normalSummon || spawnId ||
        actualSummoner != e.captiveGuid || requestedEntry != actualEntry ||
        birthZone != 3518 || !MatchesWave(e, actualEntry, duration))
        return {};
    return {e, actualEntry, duration, birthZone};
}

// Preserve only the actual temporary victim's reviewed encounter record.
constexpr Origin ForNativeKill(Origin const& o, bool nativeKill, std::uint32_t source,
    std::uint32_t victim, std::uint32_t map, std::uint64_t spawn,
    std::uint32_t summonerEntry, std::uint64_t summonerGuid)
{
    if (!nativeKill || spawn || source != victim || source != o.entry ||
        map != o.encounter.map || summonerEntry != o.encounter.captive ||
        summonerGuid != o.encounter.captiveGuid || o.birthZone != 3518 ||
        !MatchesWave(o.encounter, o.entry, o.duration))
        return {};
    return o;
}

constexpr bool SameObservation(Origin const& a, Origin const& b)
{
    auto const& x = a.encounter;
    auto const& y = b.encounter;
    return x.captiveGuid == y.captiveGuid && x.starterGuid == y.starterGuid &&
        x.captiveSpawn == y.captiveSpawn && x.captive == y.captive && x.quest == y.quest &&
        x.wave == y.wave && x.map == y.map && a.entry == b.entry &&
        a.duration == b.duration && a.birthZone == b.birthZone;
}
}
