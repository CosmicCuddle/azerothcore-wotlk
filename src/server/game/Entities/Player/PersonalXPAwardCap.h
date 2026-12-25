// CosmicCuddle - personal XP award cap and bounded legacy level loop.
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>

namespace Acore::PersonalXPAwardCap
{
    // Compose two independent award ceilings without letting a later hook
    // raise the earlier realm/trial/Individual Progression restriction.
    // Quest-money compensation remains a separate IP policy.
    template<class PersonalCap,class ChallengeCap>
    std::uint32_t Compose(std::uint32_t realmOrTrialCap,PersonalCap personal,ChallengeCap challenge)
    {
        auto const personalLimit=std::min(realmOrTrialCap,personal(realmOrTrialCap));
        auto challengeLimit=personalLimit;
        challenge(challengeLimit);
        return std::min(personalLimit,challengeLimit);
    }

    // The client XP packet stores a 32-bit total. Keep the award
    // arithmetic wide and cap only the displayed bonus on this path.
    constexpr std::uint64_t RecruitBonus(std::uint32_t award)
    {
        return std::uint64_t(award)*2;
    }
    constexpr std::uint32_t DisplayBonus(std::uint32_t award,std::uint64_t bonus)
    {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(
            bonus,std::numeric_limits<std::uint32_t>::max()-award));
    }
    inline std::uint32_t ClampFavoredAward(float award)
    {
        if (!(award>0)) return 0;
        if (double(award)>=double(std::numeric_limits<std::uint32_t>::max()))
            return std::numeric_limits<std::uint32_t>::max();
        return static_cast<std::uint32_t>(award);
    }

    // Preserve the unreduced path's existing uint32 total, initial hook
    // level, normal level progression and remainder at the realm cap.
    // Only malformed zero thresholds or a non-advancing grant stop early.
    // Retain unspent XP up to the current level's last valid XP point;
    // never repeatedly fire a vetoed GiveLevel or subtract a zero threshold.
    template<class ReadLevel,class ReadThreshold,class GrantLevel>
    std::uint32_t ApplyLegacyBounded(std::uint32_t remaining,std::uint32_t initialLevel,
        std::uint32_t cap,ReadLevel level,ReadThreshold threshold,GrantLevel grant)
    {
        auto current=initialLevel;
        while (current<cap)
        {
            auto const required=threshold();
            if (!required) return 0;
            if (remaining<required) break;
            auto const before=level();
            grant(current+1);
            auto const after=level();
            if (after<=before || after<=current)
                return std::min(remaining,required-1u);
            remaining-=required;
            current=after;
        }
        return remaining;
    }

    // Level/threshold reads reflect the actual Player after each grant.
    // No stored XP carries over when the character reaches the cap.
    template<class ReadLevel,class ReadThreshold,class GrantLevel>
    std::uint32_t Apply(std::uint32_t currentXP,std::uint32_t award,std::uint64_t bonus,
        std::uint32_t cap,ReadLevel level,ReadThreshold threshold,GrantLevel grant)
    {
        std::uint64_t remaining=std::uint64_t(currentXP)+award+bonus;
        while (level()<cap)
        {
            auto const required=threshold();
            if (!required) return 0;
            if (remaining<required) return static_cast<std::uint32_t>(remaining);
            auto const previous=level();
            remaining-=required;
            grant(previous+1);
            if (level()<=previous)
                return static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining+required,required-1));
        }
        return 0;
    }
}
