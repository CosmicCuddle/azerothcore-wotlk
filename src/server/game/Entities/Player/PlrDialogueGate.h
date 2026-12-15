// CosmicCuddle — independent regional pilgrimage dialogue receipts.
#ifndef PLR_DIALOGUE_GATE_H
#define PLR_DIALOGUE_GATE_H
#include <cstdint>
namespace PlrDialogueGate
{
constexpr std::uint32_t TrialBit(std::uint32_t questId)
{
    return questId >= 91004 && questId <= 91006 ? 1u << (questId - 91004) : 0u;
}
constexpr bool IsUnlocked(std::uint32_t flags, std::uint32_t questId)
{
    auto const bit = TrialBit(questId);
    return bit && (flags & bit) != 0;
}
}
#endif
