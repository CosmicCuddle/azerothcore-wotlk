// REP: value-only observation of the delayed Terokk event, not eligibility.
#pragma once
#include <cstdint>

namespace TerokkReputation
{
struct CastEvent
{
    std::uint64_t caster = 0;
    std::uint32_t spell = 0, event = 0, map = 0;
    std::uint8_t effect = 255;
};

constexpr CastEvent ObserveCast(std::uint32_t spell, std::uint32_t event,
    std::uint32_t map, std::uint8_t effect, std::uint64_t caster,
    bool livePlayer, bool normalCostPath)
{
    if (spell != 41004 || event != 15014 || map != 530 || effect != 0 ||
        !caster || !livePlayer || !normalCostPath)
        return {};
    return {caster, spell, event, map, effect};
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
}
