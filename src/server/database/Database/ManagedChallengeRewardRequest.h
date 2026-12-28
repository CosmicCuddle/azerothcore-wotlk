// CosmicCuddle - value-only generic challenge milestone and completion contract.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace Acore::CharacterWriteOrdering
{
    enum class ChallengeRewardBatchKind : std::uint8_t { NonItem, Completion };
    enum class ChallengeRuleLife : std::uint8_t { Active, Failed, Completed };
    enum class ChallengeMilestoneKind : std::uint8_t { Title, Talent, Item, Achievement };
    struct ChallengeRewardRule
    {
        std::string id;
        std::uint32_t handler=0,xpBits=0,disableLevel=0,itemRewardAmount=0;
        ChallengeRuleLife status=ChallengeRuleLife::Active;
        std::uint64_t endedAt=0;
        bool operator==(ChallengeRewardRule const&) const=default;
    };
    struct ChallengeRewardMilestone
    {
        std::string rule;
        std::uint32_t level=0;
        ChallengeMilestoneKind kind=ChallengeMilestoneKind::Title;
        std::uint32_t value=0;
        // Zero is absent. Every original claim, including item claims,
        // must be supplied; the database verifies the complete set.
        std::uint64_t claimedAt=0;
        bool operator==(ChallengeRewardMilestone const&) const=default;
    };
    struct ChallengeRewardRequest
    {
        ChallengeRewardBatchKind kind=ChallengeRewardBatchKind::NonItem;
        std::uint64_t activated=0,requestedAt=0;
        std::uint32_t schema=0,observedLevel=0,durableLevel=0;
        std::vector<ChallengeRewardRule> rules;
        std::vector<ChallengeRewardMilestone> milestones;
        bool operator==(ChallengeRewardRequest const&) const=default;
    };
}
