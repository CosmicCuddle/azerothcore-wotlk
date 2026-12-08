#pragma once

#include "PB59RestartGrantClearance.h"

namespace PB59::Custody::RecoveryProof
{
enum class Purpose : std::uint8_t { RecordRestartMarker = 1, ClearRestart, ClearUnchanged, ClearRecovered };
enum class CommitOutcome : std::uint8_t { Unknown, Acknowledged };

struct RootIdentity
{
    StoreScope scope;
    Attempt root;

    bool operator==(RootIdentity const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return scope.Valid() && root.generation && root.ordinal;
    }
};

struct Materialization
{
    RootIdentity target;
    ReviewedItemWrite original;
    AllocatorIncarnation sealAllocator;
    std::vector<std::uint32_t> sealed, selected;
    ClearanceDigest journalDigest;
    std::uint64_t planSerial;

    bool operator==(Materialization const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        using RestartGrantDetail::Nonzero;
        auto const validItems = [](std::span<std::uint32_t const> items)
        {
            return !items.empty() && items.size() <= MaximumGrantCandidates && items.front() &&
                std::ranges::is_sorted(items) && std::ranges::adjacent_find(items) == items.end();
        };
        ItemWriteEvidence const writes{original.owner, original.ownerIncarnation, original.sessionIncarnation,
            original.ticket, original.stampSession, original.stampRevision, original.items};
        return target.Valid() && writes.Valid() && Nonzero(sealAllocator) && Nonzero(journalDigest) && planSerial &&
            validItems(sealed) && validItems(selected) && std::ranges::includes(sealed, selected) &&
            std::ranges::none_of(original.items, [&](auto item) { return std::ranges::binary_search(sealed, item); });
    }
};

struct ClaimedIntent
{
    Materialization grant;
    ClearanceDigest intentId, executionId, timeline;
    std::uint64_t issuedAt, claimedAt, expiresAt;
};

struct CommitWitness
{
    Materialization grant;
    ClearanceDigest intentId, executionId, timeline;
    CommitOutcome outcome;
    std::uint64_t observedAt;
};

// Reuse the canonical digest from the exact locked journal. The independent
// authority must authenticate these records, their record kinds and issuers
// before supplying them. This policy only checks their evidence and has no
// access to the writer, signer, authority store, or database.
[[nodiscard]] inline bool MatchesMaterialization(Materialization const& locked, ClearanceDigest const& timeline,
    std::uint64_t now, std::optional<ClaimedIntent> const& intent,
    std::optional<CommitWitness> const& witness) noexcept
{
    using RestartGrantDetail::Nonzero;
    return locked.Valid() && Nonzero(timeline) && intent && witness &&
        intent->grant == locked && witness->grant == locked &&
        intent->timeline == timeline && witness->timeline == timeline &&
        Nonzero(intent->intentId) && intent->intentId == witness->intentId &&
        Nonzero(intent->executionId) && intent->executionId == witness->executionId &&
        intent->issuedAt && intent->issuedAt <= intent->claimedAt && intent->claimedAt < intent->expiresAt &&
        witness->outcome == CommitOutcome::Acknowledged && intent->claimedAt <= witness->observedAt &&
        witness->observedAt <= now;
}

struct ApprovalBinding
{
    RootIdentity target;
    Purpose purpose;
    std::string operatorId;
    ClearanceDigest approval, reviewDigest;
    std::optional<RecordedRestartGrantMarker> marker;

    bool operator==(ApprovalBinding const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        using RestartGrantDetail::Nonzero;
        return target.Valid() && purpose >= Purpose::RecordRestartMarker && purpose <= Purpose::ClearRecovered &&
            !operatorId.empty() && operatorId.size() <= 128 && operatorId.find('\0') == std::string::npos &&
            Nonzero(approval) && Nonzero(reviewDigest);
    }
};

struct ExecutionLease
{
    ClearanceTransaction transaction;
    ClearanceDigest executor, timeline;

    bool operator==(ExecutionLease const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        using RestartGrantDetail::Nonzero;
        return transaction.Valid() && Nonzero(executor) && Nonzero(timeline);
    }
};

struct SpentApproval
{
    ApprovalBinding binding;
    ExecutionLease lease;
    std::uint64_t issuedAt, spentAt, expiresAt;

    bool operator==(SpentApproval const&) const = default;
};

// The independent store atomically hands out this receipt once. The
// trusted boundary must own the attempted lease and reject a repeated
// receipt even on that lease. This comparison does not claim or spend it.
// The restart caller supplies the marker read on the locked proof lease.
[[nodiscard]] inline bool MatchesSpentApproval(ApprovalBinding const& requested, ExecutionLease const& lease,
    std::uint64_t now, std::optional<RecordedRestartGrantMarker> const& lockedMarker,
    std::optional<SpentApproval> const& spent) noexcept
{
    using RestartGrantDetail::Nonzero;
    if (!requested.Valid() || !lease.Valid() || !spent || spent->binding != requested ||
        spent->lease != lease || !spent->issuedAt || spent->issuedAt > spent->spentAt ||
        spent->spentAt > now || now >= spent->expiresAt || requested.marker != lockedMarker)
        return false;
    if (requested.purpose == Purpose::ClearRestart)
        return lockedMarker && lockedMarker->scope == requested.target.scope &&
            lockedMarker->root == requested.target.root &&
            Nonzero(lockedMarker->sealAllocator) && Nonzero(lockedMarker->selectionDigest) &&
            Nonzero(lockedMarker->markerApproval) && lockedMarker->markerApproval != requested.approval &&
            !lockedMarker->operatorId.empty() && lockedMarker->operatorId.size() <= 128 &&
            lockedMarker->operatorId.find('\0') == std::string::npos;
    return !lockedMarker;
}
}
