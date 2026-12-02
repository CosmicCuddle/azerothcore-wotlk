#include "PB59CustodyClearance.h"
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace
{
using namespace PB59::Custody;
namespace Sql = ClearanceStatement;

unsigned checks = 0, failures = 0;
void Check(bool ok, char const* expression, int line)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::cerr << "custody clearance line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

constexpr StoreScope Scope{9, 3, {11}};
constexpr Attempt Root{7, 13}, Child{7, 16};
constexpr std::string_view OperatorId = "clearance-test-operator";
constexpr ClearanceDigest Digest{17, 19, 23};
using U64 = std::uint64_t;

struct Fixture
{
    std::array<std::uint32_t, MaximumMembers + 1> originals{};
    std::array<std::uint32_t, 2> recovered{72, 71};
    std::string actor{OperatorId};

    Fixture()
    {
        for (std::size_t index = 0; index < originals.size(); ++index)
            originals[index] = static_cast<std::uint32_t>(71 + index);
    }

    ClearanceRequest Request(std::size_t size, bool linked)
    {
        ClearanceRequest request{Scope, Root, {45, 21, 31, 25, 41, 18, std::span(originals).first(size)},
            {}, actor, Resolution::VerifiedUnchanged, Digest};
        if (linked)
        {
            request.resolution = Resolution::VerifiedRecovered;
            request.recovery.emplace(ClearanceRecovery{Child, {Root, {45, 21, 31, 38, 41, 44, recovered}, 4, 6, 52}});
        }
        return request;
    }
};

enum class Phase { Begin, Read, Verify, Write, Commit };
struct Step
{
    Phase phase;
    std::string_view sql{};
    U64 result = 1;
    std::vector<ClearanceParameter> parameters{};
};

template<class... Args>
Step StatementStep(Phase phase, std::string_view sql, U64 result, Args... args)
{
    return {phase, sql, result, {ClearanceParameter(args)...}};
}

std::vector<Step> Steps(std::size_t size, bool linked, Resolution reason)
{
    using enum Phase;
    std::vector<Step> steps{
        {Begin}, StatementStep(Read, Statement::LockStore, 7, 9u, 3u, Format, Scope.epoch),
        StatementStep(Read, Sql::LockRoot, 1, 9u, 3u, 7u, 13u, 45u, 21u, 31u, 25u, 41u, 18u, size),
        StatementStep(Read, Sql::CountChildren, linked, 9u, 3u, 7u, 13u)};
    if (linked)
    {
        steps.push_back(StatementStep(Read, Sql::LockChild, 1, 9u, 3u, 7u, 16u, 45u, 21u, 31u, 38u,
            41u, 44u, 2u, 7u, 13u, 4u, 6u, 52u));
        steps.push_back(StatementStep(Read, Sql::CountActiveOwners, 0, 9u, 3u, 7u, 16u));
        steps.push_back(StatementStep(Read, Sql::CountActiveItems, 0, 9u, 3u, 7u, 16u));
        steps.push_back(StatementStep(Read, Sql::CountMembers, 2, 9u, 3u, 7u, 16u));
        steps.push_back(StatementStep(Read, Sql::LockChildMember, 72, 9u, 3u, 7u, 16u, 0u));
        steps.push_back(StatementStep(Read, Sql::LockChildMember, 71, 9u, 3u, 7u, 16u, 1u));
    }
    steps.push_back(StatementStep(Read, Sql::LockActiveOwner, 45, 9u, 3u, 7u, 13u));
    steps.push_back(StatementStep(Read, Sql::CountActiveItems, size, 9u, 3u, 7u, 13u));
    steps.push_back(StatementStep(Read, Sql::CountMembers, size, 9u, 3u, 7u, 13u));
    for (std::size_t index = 0; index < size; ++index)
        steps.push_back(StatementStep(Read, Sql::LockRootMember, 71 + index, 9u, 3u, 7u, 13u, index));
    steps.push_back({Verify});
    steps.push_back(StatementStep(Write, Sql::RecordClearance, 1, OperatorId, U64(reason), Digest, 9u, 3u,
        7u, 13u, 45u, 21u, 31u));
    steps.push_back(StatementStep(Write, Sql::ReleaseItems, size, 9u, 3u, 7u, 13u));
    steps.push_back(StatementStep(Write, Sql::ReleaseOwner, 1, 9u, 3u, 7u, 13u, 45u));
    steps.push_back({Commit});
    return steps;
}

struct Image
{
    bool unresolved = true;
    bool activeOwner = true;
    std::size_t activeItems = 0;
    bool unrelatedOwner = true;
    bool operator==(Image const&) const = default;
};

struct Session
{
    explicit Session(std::size_t size, bool linked, Resolution reason = Resolution::VerifiedRecovered)
        : script(Steps(size, linked, linked ? reason : Resolution::VerifiedUnchanged)),
          persistent{true, true, size, true}, size(size), linked(linked),
          reason(linked ? reason : Resolution::VerifiedUnchanged) {}

    std::vector<Step> script;
    Image persistent, staged;
    std::size_t size;
    bool linked;
    Resolution reason;
    std::size_t seen = 0, faultAt = 0;
    std::optional<U64> faultReply;
    unsigned writes = 0, commits = 0, abandons = 0;
    bool verified = false, commitDespiteLostAck = false, refusedStep = false;
    std::function<void()> beforeBegin;

    std::optional<U64> Next(Phase phase, std::string_view sql = {},
        std::span<ClearanceParameter const> parameters = {}) noexcept
    {
        if (refusedStep || seen >= script.size())
        {
            CHECK(false);
            return std::nullopt;
        }
        auto const& expected = script[seen++];
        CHECK(expected.phase == phase && expected.sql == sql);
        CHECK(std::ranges::equal(expected.parameters, parameters));
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(parameters.size()));
        if (seen == faultAt)
        {
            refusedStep = true;
            return faultReply;
        }
        return expected.result;
    }

    bool BeginOperatorReconciliation(StoreScope const& scope) noexcept
    {
        CHECK(scope == Scope);
        if (beforeBegin)
            beforeBegin();
        staged = persistent;
        return Next(Phase::Begin) == 1;
    }

    std::optional<U64> ReadInteger(std::string_view sql, std::span<ClearanceParameter const> params) noexcept
    {
        return Next(Phase::Read, sql, params);
    }

    bool VerifyWholeInventory(ClearanceRequest const& request) noexcept
    {
        CHECK(request.scope == Scope && request.root == Root && request.operatorId == OperatorId);
        CHECK(request.evidenceDigest == Digest && request.resolution == reason);
        CHECK(request.original.items.size() == size && request.recovery.has_value() == linked);
        for (std::size_t index = 0; index < request.original.items.size(); ++index)
            CHECK(request.original.items[index] == 71 + index);
        if (request.recovery)
        {
            CHECK(request.recovery->attempt == Child && request.recovery->evidence.root == Root);
            CHECK(std::ranges::equal(request.recovery->evidence.writes.items, std::array{72u, 71u}));
        }
        verified = Next(Phase::Verify) == 1;
        return verified;
    }

    std::optional<U64> Execute(std::string_view sql, std::span<ClearanceParameter const> params) noexcept
    {
        CHECK(verified);
        ++writes;
        auto const result = Next(Phase::Write, sql, params);
        if (sql == Sql::RecordClearance)
            staged.unresolved = false;
        else if (sql == Sql::ReleaseItems)
            staged.activeItems = 0;
        else if (sql == Sql::ReleaseOwner)
            staged.activeOwner = false;
        return result;
    }

    bool CommitDurably() noexcept
    {
        ++commits;
        bool const ack = Next(Phase::Commit) == 1;
        if (ack || commitDespiteLostAck)
            persistent = staged;
        return ack;
    }

    void Abandon() noexcept { ++abandons; staged = persistent; }
};

void CheckSuccess()
{
    CHECK(Sql::ReleaseItems == "DELETE FROM pb59_custody_active_item WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ?");
    CHECK(Sql::ReleaseOwner == "DELETE FROM pb59_custody_active_owner WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND owner_guid = ?");
    CHECK(Sql::RecordClearance.ends_with("WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? AND kind = 1 AND owner_guid = ? AND owner_incarnation = ? "
        "AND session_incarnation = ? AND cleared_at IS NULL"));
    for (auto size : {0u, 1u, 64u})
    {
        for (bool linked : {false, true})
        {
            if (linked && size < 2)
                continue;
            Fixture fixture;
            Session session(size, linked);
            OperatorClearance clearance(session, Scope);
            CHECK(clearance.Clear(fixture.Request(size, linked)) == ClearanceStatus::ClearedDurably);
            CHECK(session.persistent == Image{false, false, 0, true});
            CHECK(session.seen == session.script.size() && session.commits == 1 && !session.abandons);
            CHECK(clearance.Clear(fixture.Request(size, linked)) == ClearanceStatus::Refused);
            CHECK(session.commits == 1 && session.writes == 3);
        }
    }
    Fixture fixture;
    Session session(2, true, Resolution::VerifiedUnchanged);
    auto request = fixture.Request(2, true);
    request.resolution = Resolution::VerifiedUnchanged;
    session.beforeBegin = [&]
    {
        fixture.originals.fill(7);
        fixture.recovered.fill(3);
        std::ranges::fill(fixture.actor, 'x');
    };
    OperatorClearance clearance(session, Scope);
    CHECK(clearance.Clear(request) == ClearanceStatus::ClearedDurably);
}

void CheckInvalidInput()
{
    using Mutate = void (*)(ClearanceRequest&, Fixture&);
    for (auto mutate : std::array<Mutate, 18>{
        [](auto& request, auto&) { ++request.scope.epoch[0]; },
        [](auto& request, auto&) { request.root.ordinal = 0; },
        [](auto& request, auto&) { request.original.ownerGuid = 0; },
        [](auto& request, auto& fixture) { request.original.items = fixture.originals; },
        [](auto&, auto& fixture) { fixture.originals[1] = fixture.originals[0]; },
        [](auto& request, auto&) { request.operatorId = {}; },
        [](auto& request, auto&) { request.operatorId = std::string_view("a\0b", 3); },
        [](auto& request, auto&) { request.evidenceDigest = {}; },
        [](auto& request, auto&) { request.resolution = static_cast<Resolution>(255); },
        [](auto& request, auto&) { request.recovery.reset(); },
        [](auto& request, auto&) { ++request.recovery->evidence.root.ordinal; },
        [](auto& request, auto&) { ++request.recovery->attempt.generation; },
        [](auto& request, auto&) { request.recovery->attempt.ordinal = Root.ordinal; },
        [](auto& request, auto&) { ++request.recovery->evidence.writes.ownerGuid; },
        [](auto& request, auto&) { ++request.recovery->evidence.writes.ownerIncarnation; },
        [](auto& request, auto&) { ++request.recovery->evidence.writes.sessionIncarnation; },
        [](auto& request, auto&) { request.recovery->evidence.receiptSlot = 256; },
        [](auto&, auto& fixture) { fixture.recovered[1] = 99; }
    })
    {
        Fixture fixture;
        Session session(2, true);
        auto request = fixture.Request(2, true);
        mutate(request, fixture);
        OperatorClearance clearance(session, Scope);
        CHECK(clearance.Clear(request) == ClearanceStatus::Refused);
        CHECK(!session.seen && !session.writes && !session.commits && !session.abandons);
    }
}

void CheckFailure()
{
    Fixture fixture;
    auto const request = fixture.Request(2, true);
    auto const steps = Steps(2, true, Resolution::VerifiedRecovered);
    for (std::size_t index = 0; index < steps.size(); ++index)
    {
        for (bool wrong : {false, true})
        {
            Session session(2, true);
            session.faultAt = index + 1;
            if (wrong)
                session.faultReply = steps[index].phase == Phase::Read || steps[index].phase == Phase::Write ?
                    steps[index].result + 1 : 0;
            auto const before = session.persistent;
            OperatorClearance clearance(session, Scope);
            CHECK(clearance.Clear(request) == ClearanceStatus::Unconfirmed);
            CHECK(session.persistent == before && session.staged == before);
            CHECK(session.seen == index + 1 && session.abandons == 1);
            CHECK(clearance.Clear(request) == ClearanceStatus::Refused && session.seen == index + 1);
        }
    }
    Session session(2, true);
    session.faultAt = steps.size();
    session.commitDespiteLostAck = true;
    OperatorClearance clearance(session, Scope);
    CHECK(clearance.Clear(request) == ClearanceStatus::Unconfirmed);
    CHECK(session.persistent == Image{false, false, 0, true} && session.commits == 1 && session.abandons == 1);
    CHECK(clearance.Clear(request) == ClearanceStatus::Refused && session.commits == 1);
}
}

int main()
{
    CheckSuccess();
    CheckInvalidInput();
    CheckFailure();
    std::cout << checks << " custody clearance checks\n";
    return failures ? 1 : 0;
}
