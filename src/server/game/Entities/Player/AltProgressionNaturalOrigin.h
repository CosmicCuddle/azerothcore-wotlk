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
    constexpr bool IsBossMilestone(std::uint32_t id)
    {
        switch (id)
        {
            case 11502: case 301000: case 11583: case 15727: case 351019:
            case 15690: case 19622: case 22917: case 25315: case 15990:
            case 33288: case 34564: case 36597: case 39863: return true;
            default: return false;
        }
    }
    // Scoped immediate-path context; never persistent evidence. Nested kills
    // replace/restore the context; exact victim and reward leader must match.
    inline thread_local bool administrativeKill=false;
    class AdministrativeKillScope
    {
        bool const previous=administrativeKill;
    public:
        AdministrativeKillScope() { administrativeKill=true; }
        ~AdministrativeKillScope() { administrativeKill=previous; }
        AdministrativeKillScope(AdministrativeKillScope const&)=delete;
        AdministrativeKillScope& operator=(AdministrativeKillScope const&)=delete;
    };
    class RewardScope
    {
        inline static thread_local RewardScope const* current=nullptr;
        RewardScope const* const previous=current;
        void const* const victim;
        void const* const leader;
        Path const path;
    public:
        RewardScope(void const* v,void const* l,bool normalActor,bool privilegedActor)
            : victim(v),leader(l),path(administrativeKill || privilegedActor ? Path::AdministrativeKill :
                normalActor ? Path::RewardedCreatureKill : Path::Unknown) { current=this; }
        ~RewardScope() { current=previous; }
        RewardScope(RewardScope const&)=delete;
        RewardScope& operator=(RewardScope const&)=delete;
        static Path Match(void const* v,void const* l)
        {
            return current && v && l && current->victim==v && current->leader==l ? current->path : Path::Unknown;
        }
    };
    // This is only an observation of the immediate path, not proof of how
    // objectives were completed or the encounter was created/modified.
    constexpr bool IsOrdinaryPathCandidate(Observation const& o)
    {
        if (!o.guid || !o.account || !o.milestoneId || !o.sourceGuid ||
            !o.normalRecipient || !o.recipientEligible) return false;
        if (o.kind==Kind::Quest)
            return o.path==Path::ClientQuestTurnIn && IsQuestMilestone(o.milestoneId);
        return o.kind==Kind::Encounter && o.path==Path::RewardedCreatureKill && IsBossMilestone(o.milestoneId);
    }
    // A path observation has no durable objective/encounter provenance.
    // No caller can promote it to earned authority, even after restart.
    constexpr bool MayCertify(Observation const&) { return false; }
}
