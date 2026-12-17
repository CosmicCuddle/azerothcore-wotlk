// CosmicCuddle - personal XP award cap, used only for a reduced ceiling.
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>

namespace Acore::PersonalXPAwardCap
{
    // Level/threshold reads reflect the actual Player after each grant.
    // No stored XP carries over when the character reaches the cap.
    template<class ReadLevel,class ReadThreshold,class GrantLevel>
    std::uint32_t Apply(std::uint32_t currentXP,std::uint32_t award,std::uint32_t bonus,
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
