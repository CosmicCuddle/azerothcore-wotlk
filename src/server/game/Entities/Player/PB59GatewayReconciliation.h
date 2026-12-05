#pragma once

#include "PB59CustodyBoot.h"
#include "PB59RestartRecoveryGateway.h"

namespace PB59::Custody::RecoveryProof
{
enum class ReconciliationResult { ConflictingOrUnknown, StillHeld, MatchingDurableSuccess };
enum class AuditState { Unresolved, Complete, Invalid };

struct CustodyAudit
{
    AuditState state;
    Resolution resolution;
    std::string operatorId;
    ClearanceDigest reviewDigest;
};

struct ReconciliationAttempt
{
    ApprovalBinding approved;
    ReviewedItemWrite original;
    std::optional<InventoryReviewBinding::Child> child;
    std::optional<Materialization> journal;
    ExecutionLease execution;
};

struct CustodyStatusSnapshot
{
    RootIdentity target;
    ClearanceDigest timeline;
    ReviewedItemWrite original;
    std::optional<InventoryReviewBinding::Child> child;
    std::optional<Materialization> journal;
    std::optional<RecordedRestartGrantMarker> marker;
    CustodyAudit audit;
    std::vector<std::uint32_t> activeOwners, activeItems;
};

// Status is observational. In particular an observed marker never generates
// a witness, and a matched outcome never allocates or restores an approval.
template<class Source>
concept GatewayStatusSource = requires(Source& source, GatewayRequest const& request,
    ReconciliationAttempt const& attempt)
{
    { source.ReadAuthenticatedAttempt(request) } -> std::same_as<std::optional<ReconciliationAttempt>>;
    { source.ExecutionFencedAndTerminal(attempt) } -> std::same_as<bool>;
    { source.ReadPrimarySnapshot(attempt) } -> std::same_as<std::optional<CustodyStatusSnapshot>>;
};

template<GatewayStatusSource Source>
class RecoveryStatusReader final
{
public:
    explicit RecoveryStatusReader(Source& source) noexcept : _source(source) {}

    // The source authenticates access for the exact scope and reconciles one
    // complete read-only primary snapshot. A partial audit is Invalid.
    [[nodiscard]] ReconciliationResult Inspect(GatewayRequest const& request) noexcept
    {
        using Result = ReconciliationResult;
        if (!request.target.Valid() || !RestartGrantDetail::Nonzero(request.approval))
            return Result::ConflictingOrUnknown;
        try
        {
            auto expected = _source.ReadAuthenticatedAttempt(request);
            if (!expected || expected->approved.target != request.target ||
                expected->approved.approval != request.approval || expected->approved.purpose != request.purpose ||
                !Valid(*expected) || !_source.ExecutionFencedAndTerminal(*expected))
                return Result::ConflictingOrUnknown;

            auto const observed = _source.ReadPrimarySnapshot(*expected);
            if (!observed || !_source.ExecutionFencedAndTerminal(*expected) ||
                observed->target != expected->approved.target || observed->timeline != expected->execution.timeline ||
                observed->original != expected->original || observed->child != expected->child ||
                observed->journal != expected->journal)
                return Result::ConflictingOrUnknown;
            return Classify(*expected, *observed);
        }
        catch (...)
        {
            return Result::ConflictingOrUnknown;
        }
    }

private:
    static bool Valid(ReconciliationAttempt const& expected) noexcept
    {
        auto const& approved = expected.approved;
        auto const& original = expected.original;
        ItemWriteEvidence const writes{original.owner, original.ownerIncarnation, original.sessionIncarnation,
            original.ticket, original.stampSession, original.stampRevision, original.items};
        bool const restart = approved.purpose == Purpose::RecordRestartMarker ||
            approved.purpose == Purpose::ClearRestart;
        if (!approved.Valid() || !writes.Valid() || !expected.execution.Valid() ||
            expected.journal.has_value() != restart ||
            approved.marker.has_value() != (approved.purpose == Purpose::ClearRestart) ||
            expected.child.has_value() != (approved.purpose == Purpose::ClearRecovered))
            return false;
        if (auto const& child = expected.child; child &&
            (child->root != approved.target.root || child->attempt.generation != child->root.generation ||
                child->attempt.ordinal <= child->root.ordinal || child->writes.owner != original.owner ||
                child->writes.ownerIncarnation != original.ownerIncarnation ||
                child->writes.sessionIncarnation != original.sessionIncarnation ||
                child->receiptSlot >= 256 || !child->receiptSerial || !child->saveSequence))
            return false;
        if (auto const& journal = expected.journal; journal &&
            (!journal->Valid() || journal->target != approved.target || journal->original != original))
            return false;
        auto const& marker = approved.marker;
        return !marker || (marker->scope == approved.target.scope && marker->root == approved.target.root &&
            marker->sealAllocator == expected.journal->sealAllocator &&
            marker->selectionDigest == expected.journal->journalDigest &&
            RestartGrantDetail::Nonzero(marker->markerApproval) && marker->markerApproval != approved.reviewDigest);
    }

    static ReconciliationResult Classify(ReconciliationAttempt const& expected, CustodyStatusSnapshot const& observed)
    {
        using Result = ReconciliationResult;
        auto const& approved = expected.approved;
        auto const& audit = observed.audit;
        bool const held = observed.activeOwners.size() == 1 &&
            observed.activeOwners.front() == expected.original.owner &&
            std::ranges::is_permutation(observed.activeItems, expected.original.items);
        bool const unaudited = audit.state == AuditState::Unresolved && audit.operatorId.empty() &&
            !std::uint8_t(audit.resolution) && !RestartGrantDetail::Nonzero(audit.reviewDigest);
        if (approved.purpose == Purpose::RecordRestartMarker)
        {
            if (!held || !unaudited)
                return Result::ConflictingOrUnknown;
            if (!observed.marker)
                return Result::StillHeld;
            auto const& journal = *expected.journal;
            RecordedRestartGrantMarker const wanted{approved.target.scope, approved.target.root,
                journal.sealAllocator, journal.journalDigest, approved.reviewDigest, approved.operatorId};
            return *observed.marker == wanted ? Result::MatchingDurableSuccess : Result::ConflictingOrUnknown;
        }
        if (observed.marker != approved.marker)
            return Result::ConflictingOrUnknown;
        if (held && unaudited)
            return Result::StillHeld;

        auto const resolution = approved.purpose == Purpose::ClearRestart ? Resolution::VerifiedRestartRecovered :
            approved.purpose == Purpose::ClearRecovered ? Resolution::VerifiedRecovered : Resolution::VerifiedUnchanged;
        if (observed.activeOwners.empty() && observed.activeItems.empty() && audit.state == AuditState::Complete &&
            audit.resolution == resolution && audit.operatorId == approved.operatorId &&
            audit.reviewDigest == approved.reviewDigest)
            return Result::MatchingDurableSuccess;
        return Result::ConflictingOrUnknown;
    }

    Source& _source;
};

struct StartupFence
{
    StoreScope scope;
    ClearanceDigest timeline;
    std::uint64_t token;

    bool operator==(StartupFence const&) const = default;
};

enum class ExecutionDisposition { PendingOrUnknown, AllReconciled };

template<class Reader>
concept GatewayBootReader = StartupSession<Reader> && requires(Reader& reader)
{
    { reader.AttestedTimeline() } noexcept -> std::same_as<std::optional<ClearanceDigest>>;
};

template<class Authority>
concept GatewayBootAuthority = requires(Authority& authority, StartupFence const& fence)
{
    { authority.CurrentStartupFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { authority.ReadExecutionDisposition(fence) } noexcept -> std::same_as<std::optional<ExecutionDisposition>>;
};

// The fence is owned by startup, excludes new work on both stores, and must
// survive the loader's decision through updates and startup admission.
// AllReconciled requires a complete attested view of independent spent
// execution records, including attempts with zero active database keys.
template<GatewayBootReader Reader, GatewayBootAuthority Authority>
[[nodiscard]] BootStatus InspectGatewayStartup(Reader& reader, Authority& authority, StoreScope const& scope) noexcept
{
    auto const fence = authority.CurrentStartupFence();
    if (!scope.Valid() || !fence || fence->scope != scope || !fence->token ||
        !RestartGrantDetail::Nonzero(fence->timeline) || reader.AttestedTimeline() != fence->timeline)
        return BootStatus::Unconfirmed;
    auto const custody = InspectBeforeUpdates(reader, scope);
    if (custody != BootStatus::Ready)
        return custody;
    auto const execution = authority.ReadExecutionDisposition(*fence);
    if (authority.CurrentStartupFence() != fence || reader.AttestedTimeline() != fence->timeline)
        return BootStatus::Unconfirmed;
    if (execution == ExecutionDisposition::AllReconciled)
        return BootStatus::Ready;
    return execution == ExecutionDisposition::PendingOrUnknown ? BootStatus::Unresolved : BootStatus::Unconfirmed;
}
}
