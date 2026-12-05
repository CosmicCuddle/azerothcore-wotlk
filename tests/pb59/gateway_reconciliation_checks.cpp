#include "PB59GatewayReconciliation.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

constexpr RootIdentity Root{{9, 3, {29}}, {7, 13}};
constexpr ClearanceDigest AuditDigest{17}, Approval{19}, Timeline{23};
constexpr ExecutionLease Execution{{{94}, 19, 27}, {43}, Timeline};
constexpr GatewayRequest Clear{Root, Purpose::ClearRestart, Approval};
constexpr StartupFence Fence{Root.scope, Timeline, 72};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "gateway reconciliation line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct StatusSource
{
    ReviewedItemWrite original{45, 21, 31, 25, 41, 18, {71, 72, 73}};
    Materialization grant{Root, original, {83}, {101, 102}, {101}, {89}, 91};
    RecordedRestartGrantMarker marker{Root.scope, Root.root, {83}, {89}, {97}, "marker-operator"};
    std::optional<ReconciliationAttempt> attempt{
        ReconciliationAttempt{{Root, Purpose::ClearRestart, "clearer", Approval, AuditDigest, marker},
            original, {}, grant, Execution}};
    std::optional<CustodyStatusSnapshot> rows{CustodyStatusSnapshot{
        Root, Timeline, original, {}, grant, marker,
        {AuditState::Complete, Resolution::VerifiedRestartRecovered, "clearer", AuditDigest}, {}, {}}};
    bool terminal = true, loseFenceOnRead = false;
    unsigned reads = 0, fences = 0;

    std::optional<ReconciliationAttempt> ReadAuthenticatedAttempt(GatewayRequest const&) { return attempt; }
    bool ExecutionFencedAndTerminal(ReconciliationAttempt const& expected)
    {
        CHECK(expected.execution == Execution);
        ++fences;
        return terminal;
    }
    std::optional<CustodyStatusSnapshot> ReadPrimarySnapshot(ReconciliationAttempt const&)
    {
        CHECK(terminal);
        ++reads;
        if (loseFenceOnRead)
            terminal = false;
        return rows;
    }

    void Hold()
    {
        rows->audit = {AuditState::Unresolved, {}, {}, {}};
        rows->activeOwners = {45};
        rows->activeItems = {73, 71, 72};
    }
};

using Result = ReconciliationResult;
template<class Change>
void Unknown(Change change)
{
    StatusSource source;
    change(source);
    RecoveryStatusReader status(source);
    CHECK(status.Inspect(Clear) == Result::ConflictingOrUnknown);
}

void ReadOnlyOutcome()
{
    StatusSource applied;
    applied.terminal = false; // COMMIT applied, acknowledgement lost and lease not yet independently fenced.
    RecoveryStatusReader status(applied);
    CHECK(status.Inspect(Clear) == Result::ConflictingOrUnknown && !applied.reads);
    applied.terminal = true;
    CHECK(status.Inspect(Clear) == Result::MatchingDurableSuccess && applied.reads == 1);

    StatusSource retained;
    retained.Hold();
    RecoveryStatusReader held(retained);
    CHECK(held.Inspect(Clear) == Result::StillHeld && retained.fences == 2);

    auto otherRoot = Clear;
    ++otherRoot.target.root.ordinal;
    CHECK(held.Inspect(otherRoot) == Result::ConflictingOrUnknown && retained.reads == 1);
    auto otherApproval = Clear;
    ++otherApproval.approval[0];
    CHECK(held.Inspect(otherApproval) == Result::ConflictingOrUnknown && retained.reads == 1);

    Unknown([](auto& s) { s.attempt.reset(); });
    Unknown([](auto& s) { s.rows.reset(); });
    Unknown([](auto& s) { s.loseFenceOnRead = true; });
    Unknown([](auto& s) { ++s.rows->target.scope.epoch[0]; });
    Unknown([](auto& s) { ++s.rows->timeline[0]; });
    Unknown([](auto& s) { ++s.rows->original.stampRevision; });
    Unknown([](auto& s) { s.rows->journal.reset(); });
    Unknown([](auto& s) { ++s.rows->journal->planSerial; });
    Unknown([](auto& s) { ++s.rows->marker->markerApproval[0]; });
    Unknown([](auto& s) { s.rows->audit.state = AuditState::Invalid; });
    Unknown([](auto& s) { s.rows->audit.resolution = Resolution::VerifiedRecovered; });
    Unknown([](auto& s) { s.rows->audit.operatorId = "another-operator"; });
    Unknown([](auto& s) { ++s.rows->audit.reviewDigest[0]; });
    Unknown([](auto& s) { s.rows->activeItems = {71}; });
    Unknown([](auto& s) { s.Hold(); s.rows->activeItems.pop_back(); });
    Unknown([](auto& s) { s.Hold(); s.rows->audit.resolution = Resolution::VerifiedRestartRecovered; });
}

void MarkerObservation()
{
    StatusSource source;
    source.Hold();
    source.attempt->approved.purpose = Purpose::RecordRestartMarker;
    source.attempt->approved.marker.reset();
    source.rows->marker.reset();
    RecoveryStatusReader status(source);
    GatewayRequest const request{Root, Purpose::RecordRestartMarker, Approval};
    CHECK(status.Inspect(request) == Result::StillHeld);
    source.rows->marker = RecordedRestartGrantMarker{
        Root.scope, Root.root, source.grant.sealAllocator, source.grant.journalDigest, AuditDigest, "clearer"};
    CHECK(status.Inspect(request) == Result::MatchingDurableSuccess);
    ++source.rows->marker->selectionDigest[0];
    CHECK(status.Inspect(request) == Result::ConflictingOrUnknown);
}

void LegacyObservation()
{
    for (auto purpose : {Purpose::ClearUnchanged, Purpose::ClearRecovered})
    {
        StatusSource source;
        source.attempt->approved.purpose = purpose;
        source.attempt->approved.marker.reset();
        source.attempt->journal.reset();
        source.rows->marker.reset();
        source.rows->journal.reset();
        auto const recovered = purpose == Purpose::ClearRecovered;
        if (recovered)
        {
            source.attempt->child = InventoryReviewBinding::Child{
                {7, 14}, Root.root, {45, 21, 31, 23, 41, 19, {71}}, 5, 11, 28};
            source.rows->child = source.attempt->child;
        }
        source.rows->audit.resolution = recovered ? Resolution::VerifiedRecovered : Resolution::VerifiedUnchanged;
        RecoveryStatusReader status(source);
        GatewayRequest const request{Root, purpose, Approval};
        CHECK(status.Inspect(request) == Result::MatchingDurableSuccess);
        source.Hold();
        CHECK(status.Inspect(request) == Result::StillHeld);
        if (recovered)
            ++source.rows->child->saveSequence;
        else
            source.rows->journal = source.grant;
        CHECK(status.Inspect(request) == Result::ConflictingOrUnknown);
    }
}

struct BootReader
{
    std::optional<ClearanceDigest> timeline = Timeline;
    GrantIsolation grants = GrantIsolation::Accepted;
    std::optional<std::uint64_t> custody = 0;
    unsigned queries = 0, starts = 0;
    bool active = false;

    std::optional<ClearanceDigest> AttestedTimeline() noexcept { return timeline; }
    GrantIsolation CheckGrantIsolation(StoreScope const& scope) noexcept
    {
        CHECK(scope == Root.scope);
        return grants;
    }
    bool BeginReadOnlyAttested() noexcept { ++starts; active = true; return true; }
    std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const> params) noexcept
    {
        CHECK(active);
        switch (++queries)
        {
            case 1:
                CHECK(sql == Statement::CountStores && params.empty());
                return 1;
            case 2:
                CHECK(sql == Statement::ReadStore && params.size() == 4);
                return Root.root.generation;
            case 3:
                CHECK(sql == Statement::HasUnresolvedCustody && params.empty());
                return custody;
        }
        CHECK(false);
        return std::nullopt;
    }
    bool FinishReadOnly() noexcept { active = false; return true; }
    void Abandon() noexcept { active = false; }
};

struct BootAuthority
{
    BootReader& reader;
    std::optional<StartupFence> held = Fence;
    std::optional<ExecutionDisposition> disposition = ExecutionDisposition::AllReconciled;
    bool fenceLost = false, timelineMoved = false;
    unsigned reads = 0;

    std::optional<StartupFence> CurrentStartupFence() noexcept { return held; }
    std::optional<ExecutionDisposition> ReadExecutionDisposition(StartupFence const& fence) noexcept
    {
        CHECK(fence == Fence && !reader.active && reader.queries == 3);
        ++reads;
        if (fenceLost)
            held.reset();
        if (timelineMoved)
            reader.timeline = ClearanceDigest{42};
        return disposition;
    }
};

template<class Configure>
void StartupCase(Configure configure, BootStatus status, unsigned starts, unsigned authorityReads)
{
    BootReader db;
    BootAuthority authority{db};
    configure(db, authority);
    CHECK(InspectGatewayStartup(db, authority, Root.scope) == status);
    CHECK(db.starts == starts && authority.reads == authorityReads && !db.active);
}

void BeforeUpdates()
{
    StartupCase([](auto&, auto&) {}, BootStatus::Ready, 1, 1);
    // An applied clearance with the acknowledgement lost has no active keys.
    StartupCase([](auto&, auto& a) { a.disposition = ExecutionDisposition::PendingOrUnknown; },
        BootStatus::Unresolved, 1, 1);
    StartupCase([](auto& db, auto&) { db.custody = 1; }, BootStatus::Unresolved, 1, 0);
    StartupCase([](auto&, auto& a) { a.disposition.reset(); }, BootStatus::Unconfirmed, 1, 1);
    StartupCase([](auto&, auto& a) { a.fenceLost = true; }, BootStatus::Unconfirmed, 1, 1);
    StartupCase([](auto&, auto& a) { a.timelineMoved = true; }, BootStatus::Unconfirmed, 1, 1);
    StartupCase([](auto&, auto& a) { a.held.reset(); }, BootStatus::Unconfirmed, 0, 0);
    StartupCase([](auto&, auto& a) { ++a.held->scope.epoch[0]; }, BootStatus::Unconfirmed, 0, 0);
    StartupCase([](auto& db, auto&) { db.timeline = ClearanceDigest{42}; }, BootStatus::Unconfirmed, 0, 0);
    StartupCase([](auto& db, auto&) { db.grants = GrantIsolation::Refused; }, BootStatus::Unconfirmed, 0, 0);
}
}

int main()
{
    ReadOnlyOutcome();
    MarkerObservation();
    LegacyObservation();
    BeforeUpdates();
    std::cout << "gateway reconciliation and startup: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
