// CosmicCuddle - immutable creature-death penalty evidence, value-only.
#pragma once
#include <cstdint>
#include <array>

namespace Acore::CharacterWriteOrdering
{
    struct ChallengeSemiPenaltyRequest
    {
        struct Worn
        {
            std::uint32_t item=0,entry=0,count=0;
            bool operator==(Worn const&) const=default;
        };
        std::uint64_t activated=0,diedAt=0;
        std::uint32_t schema=0,handler=0,xpBits=0,disableLevel=0,itemRewardAmount=0,deathLevel=0,money=0;
        // Exact complete original equipment slots 0..18; zero item means empty.
        std::array<Worn,19> worn{};
        bool operator==(ChallengeSemiPenaltyRequest const&) const=default;
    };

}
