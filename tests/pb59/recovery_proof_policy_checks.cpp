#include "PB59RecoveryProofPolicy.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

constexpr RootIdentity Root{{9, 3, {29}}, {7, 13}};
constexpr ClearanceDigest Timeline{19}, IntentId{23}, ExecutionId{29}, ApprovalId{37}, ReviewDigest{41}, MarkerId{43};
constexpr ExecutionLease Lease{{{94}, 19, 27}, {37}, Timeline};
constexpr std::uint64_t Now = 60;

RecordedRestartGrantMarker Marker()
{
    return {Root.scope, Root.root, {91}, {71}, MarkerId, "marker-operator"};
}

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "recovery proof line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct Evidence
{
    Materialization locked{Root, {45, 20, 21, 22, 23, 24, {17, 18}}, {91},
        {101, 102, 103}, {101, 103}, {71}, 77};
    std::optional<ClaimedIntent> intent{ClaimedIntent{locked, IntentId, ExecutionId, Timeline, 10, 20, 30}};
    std::optional<CommitWitness> witness{
        CommitWitness{locked, IntentId, ExecutionId, Timeline, CommitOutcome::Acknowledged, 25}};

    bool Matches() const
    {
        return MatchesMaterialization(locked, Timeline, Now, intent, witness);
    }
};

template<class Change>
void RefusesGrantSubstitution(Change change)
{
    Evidence evidence;
    change(evidence.locked);
    CHECK(!evidence.Matches());

    evidence = Evidence{};
    change(evidence.intent->grant);
    CHECK(!evidence.Matches());

    evidence = Evidence{};
    change(evidence.witness->grant);
    CHECK(!evidence.Matches());
}

void MaterializationProof()
{
    Evidence evidence;
    CHECK(evidence.Matches()); // Intent was claimed in time. Later recovery may occur after its expiry.
    RefusesGrantSubstitution([](auto& grant) { ++grant.target.scope.installation; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.target.scope.realm; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.target.scope.epoch[0]; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.target.root.generation; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.target.root.ordinal; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.original.owner; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.original.stampRevision; });
    RefusesGrantSubstitution([](auto& grant) { std::ranges::reverse(grant.original.items); });
    RefusesGrantSubstitution([](auto& grant) { ++grant.sealAllocator[0]; });
    RefusesGrantSubstitution([](auto& grant) { ++grant.planSerial; });
    RefusesGrantSubstitution([](auto& grant) { grant.selected = {102}; });
    RefusesGrantSubstitution([](auto& grant) { grant.sealed.push_back(104); });
    RefusesGrantSubstitution([](auto& grant) { ++grant.journalDigest[0]; });

    Evidence forged;
    forged.locked.journalDigest[0] = 72;
    forged.locked.selected = {102, 103};
    CHECK(forged.locked.Valid() && !forged.Matches());
    forged.intent.reset();
    forged.witness.reset();
    CHECK(!forged.Matches());

    for (auto cases : {0u, 1u, 2u, 3u})
    {
        Evidence inconsistent;
        if (cases == 0)
            inconsistent.locked.planSerial = 0;
        else if (cases == 1)
            inconsistent.locked.selected = {101, 104};
        else if (cases == 2)
            inconsistent.locked.selected = {101, 101};
        else
            inconsistent.locked.sealed.insert(inconsistent.locked.sealed.begin(), 17);
        inconsistent.intent->grant = inconsistent.witness->grant = inconsistent.locked;
        CHECK(!inconsistent.Matches());
    }
}

void CommitEvidence()
{
    using Change = void(*)(Evidence&);
    for (auto change : std::array{
        Change([](auto& e) { e.intent.reset(); }),
        Change([](auto& e) { e.witness.reset(); }),
        Change([](auto& e) { e.witness->outcome = CommitOutcome::Unknown; }),
        Change([](auto& e) { ++e.witness->intentId[0]; }),
        Change([](auto& e) { ++e.witness->executionId[0]; }),
        Change([](auto& e) { ++e.witness->timeline[0]; }),
        Change([](auto& e) { ++e.intent->timeline[0]; }),
        Change([](auto& e) { e.intent->intentId = e.witness->intentId = {}; }),
        Change([](auto& e) { e.intent->executionId = e.witness->executionId = {}; }),
        Change([](auto& e) { e.intent->claimedAt = e.intent->expiresAt; }),
        Change([](auto& e) { e.intent->claimedAt = e.intent->issuedAt - 1; }),
        Change([](auto& e) { e.witness->observedAt = e.intent->claimedAt - 1; }),
        Change([](auto& e) { e.witness->observedAt = Now + 1; })})
    {
        Evidence evidence;
        change(evidence);
        CHECK(!evidence.Matches());
    }
    Evidence evidence;
    CHECK(!MatchesMaterialization(evidence.locked, {20}, Now, evidence.intent, evidence.witness));
}

class ApprovalStoreFixture
{
public:
    explicit ApprovalStoreFixture(ApprovalBinding binding) : _approved(std::move(binding)) {}

    std::optional<SpentApproval> Take(ApprovalBinding const& request, ExecutionLease const& lease)
    {
        if (request != _approved || std::exchange(_spent, true))
            return std::nullopt;
        return SpentApproval{_approved, lease, 41, 50, 80};
    }

private:
    ApprovalBinding _approved;
    bool _spent = false;
};

void ApprovalBindingAndReplay()
{
    for (auto purpose : {Purpose::RecordRestartMarker, Purpose::ClearRestart, Purpose::ClearUnchanged,
        Purpose::ClearRecovered})
    {
        auto const marker = purpose == Purpose::ClearRestart ? std::optional(Marker()) : std::nullopt;
        ApprovalBinding const request{Root, purpose, "reviewed-operator", ApprovalId, ReviewDigest, marker};
        ApprovalStoreFixture store(request);
        auto const receipt = store.Take(request, Lease);
        CHECK(MatchesSpentApproval(request, Lease, Now, marker, receipt));
        CHECK(!MatchesSpentApproval(request, Lease, Now, marker, store.Take(request, Lease)));

        ExecutionLease reopened = Lease;
        ++reopened.transaction.serial;
        CHECK(!MatchesSpentApproval(request, reopened, Now, marker, receipt));
        CHECK(!MatchesSpentApproval(request, reopened, Now, marker, store.Take(request, reopened)));
        reopened = Lease;
        ++reopened.timeline[0];
        CHECK(!MatchesSpentApproval(request, reopened, Now, marker, receipt));
        reopened = Lease;
        ++reopened.executor[0];
        CHECK(!MatchesSpentApproval(request, reopened, Now, marker, receipt));

        ApprovalBinding wrong = request;
        ++wrong.target.root.ordinal;
        CHECK(!MatchesSpentApproval(wrong, Lease, Now, marker, receipt));
        wrong = request;
        ++wrong.target.scope.epoch[0];
        CHECK(!MatchesSpentApproval(wrong, Lease, Now, marker, receipt));
        wrong = request;
        wrong.operatorId = "another-operator";
        CHECK(!MatchesSpentApproval(wrong, Lease, Now, marker, receipt));
        wrong = request;
        ++wrong.reviewDigest[0];
        CHECK(!MatchesSpentApproval(wrong, Lease, Now, marker, receipt));
        wrong = request;
        wrong.purpose = purpose == Purpose::ClearUnchanged ? Purpose::ClearRecovered : Purpose::ClearUnchanged;
        CHECK(!MatchesSpentApproval(wrong, Lease, Now, marker, receipt));
        CHECK(!MatchesSpentApproval(request, Lease, 49, marker, receipt));
        CHECK(!MatchesSpentApproval(request, Lease, 80, marker, receipt));
    }

    ApprovalBinding const clearance{Root, Purpose::ClearRestart, "reviewed-operator",
        ApprovalId, ReviewDigest, Marker()};
    ApprovalStoreFixture store(clearance);
    auto const receipt = store.Take(clearance, Lease);
    CHECK(!MatchesSpentApproval(clearance, Lease, Now, std::nullopt, receipt));

    auto changed = Marker();
    ++changed.selectionDigest[0];
    CHECK(!MatchesSpentApproval(clearance, Lease, Now, changed, receipt));
    changed = Marker();
    ++changed.root.ordinal;
    CHECK(!MatchesSpentApproval(clearance, Lease, Now, changed, receipt));
    auto crossRoot = clearance;
    crossRoot.marker = changed;
    ApprovalStoreFixture crossRootStore(crossRoot);
    CHECK(!MatchesSpentApproval(crossRoot, Lease, Now, changed, crossRootStore.Take(crossRoot, Lease)));

    auto reused = clearance;
    reused.approval = reused.marker->markerApproval;
    ApprovalStoreFixture reusedStore(reused);
    CHECK(!MatchesSpentApproval(reused, Lease, Now, reused.marker, reusedStore.Take(reused, Lease)));

    // A failed attempt keeps the separate spend even when no witness exists.
    Evidence ambiguous;
    ambiguous.witness.reset();
    CHECK(!ambiguous.Matches());
    CHECK(!MatchesSpentApproval(clearance, Lease, Now, clearance.marker, store.Take(clearance, Lease)));
}
}

int main()
{
    MaterializationProof();
    CommitEvidence();
    ApprovalBindingAndReplay();
    std::cout << "recovery proof policy: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
