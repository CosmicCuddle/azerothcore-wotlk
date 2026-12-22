// CosmicCuddle: finite owner-thread settlement adapter candidate.
// No native hook or authority grant. Only the reviewed original owner
// may construct the trusted request. Earlier durable source proof is
// deliberately excluded until its native acknowledgement is available.
#pragma once
#include "AltProgressionRewardDirtySnapshot.h"
#include "AltProgressionTrustedSaveSql.h"
#include "DatabaseEnv.h"

namespace Acore::AltProgressionRewardDirty
{
    using Pool=decltype(CharacterDatabase);
    using Result=Pool::ExclusiveIdleResult;
    struct SettlementResult
    {
        Result outcome=Result::Unavailable;
        Tracker::Acknowledged acknowledged{};
    };

    // Capture the EXACT request's finite dirty rows immediately before
    // the synchronous protected submission. Do not accept an externally
    // supplied outcome or a replacement snapshot after submission.
    // Caller must own the actual Player thread and its native dirty map.
    inline SettlementResult SubmitNewRewards(Tracker& tracker,Owner owner,
        Pool::CharacterWriteToken token,AltProgressionTrustedSave::NativeSourceMarkerSave const& request)
    {
        auto const& start=request.settlement.credit.start;
        auto const& occurrence=start.occurrence;
        if (!owner.Valid() || token.guid!=owner.guid || token.epoch!=owner.epoch ||
            start.guid!=owner.guid || start.account!=owner.account || start.epoch!=owner.epoch ||
            request.sourceAlreadyPersisted || occurrence.stage<1 || occurrence.stage>18 ||
            occurrence.kind>1)
            return {};
        std::optional<std::uint32_t> source;
        if (occurrence.kind==1) source=occurrence.eventId;
        auto snapshot=tracker.Capture(owner,66000u+occurrence.stage,source);
        if (!snapshot || !tracker.Current(owner,*snapshot))
            return {};
        auto result=CharacterDatabase.TrySettleTrustedRecipientOnce(token,request);
        if (result!=Result::VerifiedCommit)
            return {result,{}};
        // Only the result of the exact original request can acknowledge.
        // Caller applies these IDs to matching native dirty entries on
        // the same owner thread; no other quest entries are consumed.
        return {result,tracker.Acknowledge(owner,*snapshot,SaveOutcome::VerifiedCommit)};
    }
}
