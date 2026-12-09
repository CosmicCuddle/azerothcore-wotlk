#include "PB59DurableRecoveryStatus.h"
#include "fixtures/PB59Ed25519Fixture.h"
#include <charconv>
#include <cstdlib>
#include <iostream>

using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

namespace
{
constexpr ReviewIssuer Issuer{{51}, 5};

constexpr SpentApproval MakeCandidate(std::uint8_t id, std::string_view variant)
{
    SpentApproval candidate{{{{9, 3, {29}}, {7, 13}}, Purpose::ClearUnchanged, "fixture-operator", {id}, {67}, {}},
        {{{69}, 71, 73}, {75}, {19}}, 31, 32, 40};
    if (variant == "purpose")
        candidate.binding.purpose = Purpose::ClearRecovered;
    else if (variant == "root")
        ++candidate.binding.target.root.ordinal;
    else if (variant == "timeline")
        ++candidate.lease.timeline[0];
    else if (variant == "lease")
        ++candidate.lease.transaction.connection;
    else if (variant == "expired")
        candidate.expiresAt = candidate.spentAt;
    return candidate;
}

int OrderedClearance(DurableApprovalLedger const& ledger, SpentApproval clear, std::string_view action,
    std::string_view variant)
{
    auto marker = MakeCandidate(20, "exact");
    marker.binding.purpose = Purpose::RecordRestartMarker;
    marker.binding.reviewDigest = {89};
    if (variant == "different-root")
    {
        marker.binding.approval = {30};
        ++marker.binding.target.root.ordinal;
        clear.binding.target = marker.binding.target;
    }
    auto const& target = marker.binding.target;
    AcknowledgedMarker const prior{{target.scope, target.root, {55}, {57}, marker.binding.reviewDigest,
        marker.binding.operatorId}, marker.binding.approval, marker.lease.timeline};
    clear.binding.purpose = Purpose::ClearRestart;
    clear.binding.marker = prior.marker;
    ++clear.lease.transaction.serial;
    if (variant == "other-timeline")
        ++marker.lease.timeline[0];
    if (variant == "other-receipt")
        ++marker.expiresAt;

    if (action == "ordered-read")
        std::cout << static_cast<int>(ledger.Read(clear, Issuer)) << '\n';
    else if (action == "ordered-marker")
        std::cout << static_cast<int>(ledger.TrySpend(marker, Issuer)) << '\n';
    else if (action == "ordered-no-prerequisite")
        std::cout << static_cast<int>(ledger.TrySpend(clear, Issuer)) << '\n';
    else
    {
        if (action == "ordered-wait" && std::cin.get() != 'x')
            return 1;
        auto const result = ledger.TrySpendRestartClearance(clear, Issuer, prior, marker);
        if (action == "ordered-exit")
            std::_Exit(result == ApprovalSpend::Committed ? 91 : 1);
        std::cout << static_cast<int>(result) << '\n';
    }
    return 0;
}

ReviewedItemWrite const Original{43, 45, 47, 49, 51, 53, {71}};

AuthorityEvidenceSignature SignStatusRecord(Test::Ed25519Fixture const& signer,
    std::optional<std::string> const& bytes)
{
    if (!bytes)
        return {};
    return {Issuer, signer.Sign(*bytes), EvidenceDigest(*bytes).value_or(ClearanceDigest{})};
}

SignedStatusEvidence MakeSignedEvidence(SpentApproval& spent, Test::Ed25519Fixture const& reviewer,
    Test::Ed25519Fixture const& spender, Test::Ed25519Fixture const& materializer, bool restart)
{
    auto const& target = spent.binding.target;
    InventoryReviewBinding bound{target.scope, target.root, Original, {}, spent.binding.operatorId,
        Resolution::VerifiedUnchanged, spent.binding.reviewDigest};
    if (restart)
    {
        spent.binding.purpose = Purpose::RecordRestartMarker;
        bound.resolution = Resolution::VerifiedRecovered;
        Materialization const grant{target, Original, {55}, {101, 102}, {101}, {57}, 59};
        ReviewedRestartGrant review{bound, grant.sealAllocator, grant.sealed,
            grant.journalDigest, {}, grant.planSerial};
        auto const signature = SignStatusRecord(reviewer, EncodeRestartReview(spent.binding, review, Issuer));
        review.binding.digest = spent.binding.reviewDigest = signature.digest;
        auto const& timeline = spent.lease.timeline;
        ClaimedIntent const intent{grant, {21}, {23}, timeline, 10, 20, 30};
        CommitWitness const witness{grant, {21}, {23}, timeline, CommitOutcome::Acknowledged, 25};
        return SignedRestartStatusEvidence{
            {spent, std::move(review), Issuer, signature.bytes, intent, witness, {}},
            {SignStatusRecord(spender, EncodeSpentApproval(spent, Issuer)),
                SignStatusRecord(materializer, EncodeClaimedIntent(intent, Issuer)),
                SignStatusRecord(materializer, EncodeCommitWitness(witness, Issuer)), {}}};
    }

    WholeInventoryReview review{bound, {}, {}, {}};
    auto const signature = SignStatusRecord(reviewer, EncodeLegacyReview(spent.binding, review, Issuer));
    review.binding.digest = spent.binding.reviewDigest = signature.digest;
    return SignedLegacyStatusEvidence{{spent, std::move(review), Issuer, signature.bytes, {}},
        {SignStatusRecord(spender, EncodeSpentApproval(spent, Issuer)), {}}};
}

struct SignedStatusOwner
{
    std::optional<StartupFence> fence;
    SignedStatusEvidence evidence;
    std::string_view variant;
    unsigned evidenceReads = 0, terminalChecks = 0, snapshotReads = 0;

    std::optional<StartupFence> CurrentStatusFence() noexcept { return fence; }

    std::optional<SignedStatusEvidence> ReadAuthorizedStatusEvidence(GatewayRequest const&, StartupFence const&)
    {
        ++evidenceReads;
        if (variant == "fence-at-evidence")
            ++fence->token;
        return variant == "unauthorized" ? std::nullopt : std::optional(evidence);
    }

    bool ConfirmStatusExecutionTerminated(SpentApproval const&, ReviewIssuer const&, StartupFence const&)
    {
        ++terminalChecks;
        if (variant == "fence-after-snapshot" && terminalChecks == 2)
            ++fence->token;
        return variant != "live-execution" && (variant != "terminal-lost" || terminalChecks == 1);
    }

    std::optional<CustodyStatusSnapshot> ReadPrimaryStatusSnapshot(ReconciliationAttempt const& attempt,
        StartupFence const&)
    {
        ++snapshotReads;
        if (variant == "fence-at-snapshot")
            ++fence->token;
        auto const& approval = attempt.approved;
        CustodyStatusSnapshot snapshot{approval.target, attempt.execution.timeline, Original, {}, attempt.journal, {},
            {AuditState::Unresolved, {}, {}, {}}, {Original.owner}, Original.items};
        if (variant == "legacy-applied")
        {
            snapshot.audit = {AuditState::Complete, Resolution::VerifiedUnchanged,
                approval.operatorId, approval.reviewDigest};
            snapshot.activeOwners.clear();
            snapshot.activeItems.clear();
        }
        if (attempt.journal)
        {
            snapshot.marker = RecordedRestartGrantMarker{approval.target.scope, approval.target.root,
                attempt.journal->sealAllocator, attempt.journal->journalDigest, approval.reviewDigest,
                approval.operatorId};
        }
        return snapshot;
    }
};

int SignedStatus(DurableApprovalLedger const& ledger, SpentApproval candidate, std::string_view action,
    std::string_view variant)
{
    Test::Ed25519Fixture const reviewer(21), spender(22), materializer(23);
    auto const reviewKey = reviewer.Pinned(Issuer);
    auto const spendKey = spender.Pinned(Issuer);
    auto const materializationKey = materializer.Pinned(Issuer);
    if (!reviewKey || !spendKey || !materializationKey)
        return 1;
    AuthorityEvidenceKeys const keys{*spendKey, *materializationKey, *materializationKey, {}, {}};
    if (variant == "different-signed-time")
        ++candidate.expiresAt;
    auto evidence = MakeSignedEvidence(candidate, reviewer, spender, materializer, variant == "restart");
    if (action == "signed-spend")
    {
        std::cout << static_cast<int>(ledger.TrySpend(candidate, Issuer)) << '\n';
        return 0;
    }

    if (variant == "bad-signature")
        std::visit([](auto& bundle) { bundle.signatures.spentApproval.bytes.clear(); }, evidence);
    auto const& binding = candidate.binding;
    StartupFence fence{binding.target.scope, candidate.lease.timeline, 42};
    if (variant == "wrong-timeline")
        ++fence.timeline[0];
    SignedStatusOwner owner{fence, std::move(evidence), variant};
    auto const purpose = variant == "wrong-purpose" ? Purpose::ClearRestart : binding.purpose;
    DurableRecoveryStatusSource source(owner, ledger, fence, purpose, *reviewKey, keys);
    RecoveryStatusReader reader(source);
    GatewayRequest const request{binding.target, binding.purpose, binding.approval};
    auto const result = reader.Inspect(request);
    if (variant == "reuse" && reader.Inspect(request) != ReconciliationResult::ConflictingOrUnknown)
        return 1;
    std::cout << static_cast<unsigned>(result) << ' ' << owner.evidenceReads << ' ' << owner.terminalChecks <<
        ' ' << owner.snapshotReads << '\n';
    return 0;
}

template<class Ledger, class Reader>
concept PublicSettlement = requires(Ledger const& ledger, SpentApproval const& spend, Reader& reader)
{
    ledger.Reconcile(spend, Issuer, reader);
};

static_assert(!PublicSettlement<DurableApprovalLedger,
    RecoveryStatusReader<DurableRecoveryStatusSource<SignedStatusOwner>>>);

struct StartupOwner
{
    std::optional<StartupFence> fence;
    std::optional<StartupFence> CurrentStartupFence() noexcept { return fence; }
};

struct StartupReader
{
    StartupFence const& fence;
    bool unresolved;

    std::optional<ClearanceDigest> AttestedTimeline() noexcept { return fence.timeline; }
    GrantIsolation CheckGrantIsolation(StoreScope const& scope) noexcept
    {
        return scope == fence.scope ? GrantIsolation::Accepted : GrantIsolation::Refused;
    }
    bool BeginReadOnlyAttested() noexcept { return true; }
    bool FinishReadOnly() noexcept { return true; }
    void Abandon() noexcept {}
    std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const>) noexcept
    {
        if (sql == Statement::CountStores || sql == Statement::ReadStore)
            return 1;
        if (sql == Statement::HasUnresolvedCustody)
            return unresolved;
        return std::nullopt;
    }
};
}

int main(int argc, char** argv)
{
    if (argc != 5)
        return 1;
    std::string_view const action = argv[1], variant = argv[4];
    std::string_view const idText = argv[3];
    unsigned id = 0;
    auto const parsed = std::from_chars(idText.data(), idText.data() + idText.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != idText.data() + idText.size() || id > 255)
        return 1;
    DurableApprovalLedger const ledger(argv[2], {61});
    auto const candidate = MakeCandidate(static_cast<std::uint8_t>(id), variant);
    if (action.starts_with("ordered-"))
        return OrderedClearance(ledger, candidate, action, variant);
    if (action.starts_with("signed-"))
        return SignedStatus(ledger, candidate, action, variant);
    if (action == "disposition" || action == "admit" || action == "admit-held")
    {
        StartupFence const fence{candidate.binding.target.scope, candidate.lease.timeline, 42};
        StartupOwner owner{fence};
        if (variant == "lost-fence")
            owner.fence.reset();
        LedgerBootAuthority authority(owner, ledger);
        if (action == "disposition")
        {
            auto const state = authority.ReadExecutionDisposition(fence);
            std::cout << (state ? static_cast<int>(*state) : 2) << '\n';
        }
        else
        {
            StartupReader reader{fence, action == "admit-held"};
            std::cout << static_cast<int>(InspectGatewayStartup(reader, authority, fence.scope)) << '\n';
        }
        return 0;
    }
    if (action == "read")
    {
        std::cout << static_cast<int>(ledger.Read(candidate, Issuer)) << '\n';
        return 0;
    }
    if (action == "wait-spend" && std::cin.get() != 'x')
        return 1;
    if (action != "spend" && action != "wait-spend" && action != "exit-after-spend")
        return 1;
    auto const result = ledger.TrySpend(candidate, Issuer);
    if (action == "exit-after-spend")
        std::_Exit(result == ApprovalSpend::Committed ? 91 : 1);
    std::cout << static_cast<int>(result) << '\n';
}
