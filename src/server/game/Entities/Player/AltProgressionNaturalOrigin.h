// CosmicCuddle: typed origin observations; these are NOT earned authority.
#pragma once
#include <cstdint>

#define COSMIC_ALT_NATURAL_ORIGIN_API_VERSION 1

namespace Acore::AltProgressionNaturalOrigin
{
    enum class Path : std::uint8_t
    {
        Unknown, ClientQuestTurnIn, AdministrativeQuestReward, RewardedCreatureKill, AdministrativeKill
    };
    enum class Kind : std::uint8_t { Quest, Encounter };
    struct Observation
    {
        Path path=Path::Unknown;
        Kind kind=Kind::Quest;
        std::uint32_t guid=0,account=0,milestoneId=0;
        std::uint64_t sourceGuid=0;
        std::uint32_t map=0,instance=0;
        bool normalRecipient=false,recipientEligible=false;
    };
    constexpr bool IsQuestMilestone(std::uint32_t id)
    {
        return id==8743 || id==108743 || id==108744 || id==10259;
    }
    // This is only an observation of the immediate path, not proof of how
    // objectives were completed or the encounter was created/modified.
    constexpr bool IsOrdinaryPathCandidate(Observation const& o)
    {
        if (!o.guid || !o.account || !o.milestoneId || !o.sourceGuid ||
            !o.normalRecipient || !o.recipientEligible) return false;
        if (o.kind==Kind::Quest)
            return o.path==Path::ClientQuestTurnIn && IsQuestMilestone(o.milestoneId);
        return o.kind==Kind::Encounter && o.path==Path::RewardedCreatureKill;
    }
    // A path observation has no durable objective/encounter provenance.
    // No caller can promote it to earned authority, even after restart.
    constexpr bool MayCertify(Observation const&) { return false; }
}
