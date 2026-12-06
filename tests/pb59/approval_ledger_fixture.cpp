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
    if (action == "signed-reconcile")
    {
        std::cout << static_cast<int>(ledger.Reconcile(candidate, Issuer, reader)) << '\n';
        return 0;
    }

    GatewayRequest const request{binding.target, binding.purpose, binding.approval};
    auto const result = reader.Inspect(request);
    if (variant == "reuse" && reader.Inspect(request) != ReconciliationResult::ConflictingOrUnknown)
        return 1;
    std::cout << static_cast<unsigned>(result) << ' ' << owner.evidenceReads << ' ' << owner.terminalChecks <<
        ' ' << owner.snapshotReads << '\n';
    return 0;
}

struct StatusSource
{
    SpentApproval const& candidate;
    std::string_view action;

    std::optional<ReconciliationAttempt> ReadAuthenticatedAttempt(GatewayRequest const&)
    {
        auto lease = candidate.lease;
        if (action == "reconcile-other-lease")
            ++lease.transaction.serial;
        return ReconciliationAttempt{candidate.binding, Original, {}, {}, lease};
    }

    bool ExecutionFencedAndTerminal(ReconciliationAttempt const&) { return action != "reconcile-live"; }

    std::optional<CustodyStatusSnapshot> ReadPrimarySnapshot(ReconciliationAttempt const&)
    {
        CustodyStatusSnapshot snapshot{candidate.binding.target, candidate.lease.timeline,
            Original, {}, {}, {}, {AuditState::Unresolved, {}, {}, {}}, {Original.owner}, Original.items};
        if (action == "reconcile-success")
        {
            snapshot.audit = {AuditState::Complete, Resolution::VerifiedUnchanged,
                candidate.binding.operatorId, candidate.binding.reviewDigest};
            snapshot.activeOwners.clear();
            snapshot.activeItems.clear();
        }
        return snapshot;
    }
};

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
    if (action.starts_with("reconcile-"))
    {
        StatusSource source{candidate, action};
        RecoveryStatusReader reader(source);
        std::cout << static_cast<int>(ledger.Reconcile(candidate, Issuer, reader)) << '\n';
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
