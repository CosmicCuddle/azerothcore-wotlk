#include "PB59CustodyWriter.h"
#include <iostream>
#include <vector>

namespace
{
using namespace PB59::Custody;
using U64 = std::uint64_t;

constexpr StoreScope Scope{9, 4, {17}};
constexpr Attempt Root{1, 1};
constexpr AllocatorIncarnation Allocator{49, 51};
constexpr std::array Originals{71u, 95u};
constexpr ItemWriteEvidence Evidence{45, 17, 31, 14, 56, 26, Originals};
constexpr std::array Candidates{207u, 201u};
constexpr std::array SortedCandidates{201u, 207u};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "grant capture line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct Step
{
    std::string_view sql;
    std::vector<Parameter> parameters;
    U64 result = 1;
};

template<class... Args>
Step Call(std::string_view sql, U64 result, Args const&... args)
{
    return {sql, {Parameter(args)...}, result};
}

std::vector<Step> Capture(std::span<std::uint32_t const> candidates = SortedCandidates)
{
    std::vector<Step> steps{
        Call("begin", 1), Call(Statement::LockStore, 1, 9u, 4u, Format, Scope.epoch),
        Call(GrantStatement::LockRoot, 1, 9u, 4u, 1u, 1u, 45u, 17u, 31u, 14u, 56u, 26u, 2u),
        Call(GrantStatement::CountOriginals, 2, 9u, 4u, 1u, 1u),
        Call(GrantStatement::CountActiveOriginals, 2, 9u, 4u, 1u, 1u),
        Call(GrantStatement::LockOriginalAt, 71, 9u, 4u, 1u, 1u, 0u),
        Call(GrantStatement::LockOriginalAt, 95, 9u, 4u, 1u, 1u, 1u)};
    for (auto item : candidates)
        steps.push_back(Call(GrantStatement::IsActiveOriginal, 0, 9u, 4u, item));
    steps.push_back(Call(GrantStatement::InsertSet, 1, 9u, 4u, 1u, 1u, Allocator, candidates.size()));
    for (std::size_t position = 0; position < candidates.size(); ++position)
        steps.push_back(Call(GrantStatement::InsertCandidate, 1, 9u, 4u, 1u, 1u, position, candidates[position]));
    steps.push_back(Call("commit", 1));
    return steps;
}

struct Session
{
    std::optional<AllocatorIncarnation> allocator = Allocator;
    U64 generation = 0;
    bool recording = false, sealed = false, stagedSeal = false;
    bool rolloverBeforeCommit = false, rolloverAfterCommit = false, loseAckAfterCommit = false;
    unsigned abandons = 0, commits = 0, writes = 0;
    std::size_t step = 0, fault = 0;
    std::optional<U64> faultResult;
    std::vector<Step> script;
    std::vector<std::uint32_t> staged, persisted;
    std::uint32_t* mutateCandidate = nullptr;

    std::optional<AllocatorIncarnation> CurrentAllocator() noexcept
    {
        if ((rolloverBeforeCommit && step == script.size() - 1) ||
            (rolloverAfterCommit && step == script.size()))
            return AllocatorIncarnation{52};
        return allocator;
    }

    std::optional<U64> Next(std::string_view sql, std::span<Parameter const> parameters = {}) noexcept
    {
        CHECK(step < script.size());
        if (step >= script.size())
            return std::nullopt;
        auto const& expected = script[step++];
        CHECK(expected.sql == sql && std::ranges::equal(expected.parameters, parameters));
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(parameters.size()));
        return step == fault ? faultResult : std::optional(expected.result);
    }

    bool BeginAttested() noexcept
    {
        return !recording;
    }

    bool BeginGrantCapture() noexcept
    {
        if (mutateCandidate)
            *mutateCandidate = 500;
        staged.clear();
        stagedSeal = false;
        return recording && Next("begin") == 1;
    }

    std::optional<U64> ReadInteger(std::string_view sql, std::span<Parameter const> parameters) noexcept
    {
        if (recording)
            return Next(sql, parameters);
        if (sql == Statement::LockStore)
            return generation;
        return 0;
    }

    std::optional<U64> Execute(std::string_view sql, std::span<Parameter const> parameters) noexcept
    {
        if (!recording)
        {
            if (sql == Statement::AdvanceGeneration)
                generation = std::get<U64>(parameters.front());
            return 1;
        }
        auto affected = Next(sql, parameters);
        ++writes;
        if (sql == GrantStatement::InsertSet)
        {
            if (sealed)
                return std::nullopt;
            stagedSeal = true;
        }
        if (sql == GrantStatement::InsertCandidate)
            staged.push_back(static_cast<std::uint32_t>(std::get<U64>(parameters.back())));
        return affected;
    }

    bool CommitDurably() noexcept
    {
        if (!recording)
            return true;
        ++commits;
        if (Next("commit") != 1)
            return false;
        sealed = stagedSeal;
        persisted = staged;
        return !loseAckAfterCommit;
    }

    void Abandon() noexcept
    {
        ++abandons;
        staged.clear();
        stagedSeal = false;
    }
};

struct Fixture
{
    Session session;
    Writer<Session> writer{session, Scope};

    explicit Fixture(bool empty = false)
    {
        CHECK(writer.AllocateGeneration() == Root.generation);
        auto reserved = writer.ReserveForwardAttempt();
        CHECK(reserved && reserved->ReservedAttempt() == Root);
        if (reserved)
            CHECK(writer.InsertForward(std::move(*reserved), Evidence).status == WriteStatus::InsertedDurably);
        session.recording = true;
        session.script = empty ? Capture({}) : Capture();
    }

    GrantCaptureRequest Request() const { return {Scope, Root, Evidence, Allocator, Candidates}; }
};

void SuccessfulSeal()
{
    static_assert(!std::copy_constructible<GrantSealReceipt>);
    static_assert(!std::default_initializable<GrantSealReceipt>);

    Fixture fixture;
    auto supplied = Candidates;
    auto request = fixture.Request();
    request.candidates = supplied;
    fixture.session.mutateCandidate = &supplied[0];
    auto result = fixture.writer.SealGrants(request);
    CHECK(result.status == WriteStatus::InsertedDurably && result.receipt);
    CHECK(fixture.session.sealed && fixture.session.commits == 1 && fixture.session.abandons == 0);
    CHECK(fixture.session.persisted == std::vector<std::uint32_t>({201, 207}));
    CHECK(supplied[0] == 500);
    if (!result.receipt)
        return;
    auto& receipt = *result.receipt;
    CHECK(!receipt.Claim(Scope, Root, Allocator, Evidence, 500));
    auto scope = Scope;
    ++scope.epoch[0];
    CHECK(!receipt.Claim(scope, Root, Allocator, Evidence, 201));
    CHECK(!receipt.Claim(Scope, {Root.generation, Root.ordinal + 1}, Allocator, Evidence, 201));
    CHECK(!receipt.Claim(Scope, Root, {7}, Evidence, 201));
    auto actor = Evidence;
    ++actor.sessionIncarnation;
    CHECK(!receipt.Claim(Scope, Root, Allocator, actor, 201));
    std::array const reordered{95u, 71u};
    actor = Evidence;
    actor.items = reordered;
    CHECK(!receipt.Claim(Scope, Root, Allocator, actor, 201));

    CHECK(receipt.Claim(Scope, Root, Allocator, Evidence, 201));
    CHECK(!receipt.Claim(Scope, Root, Allocator, Evidence, 201));
    auto moved = std::move(receipt);
    CHECK(!receipt.Claim(Scope, Root, Allocator, Evidence, 207));
    CHECK(!moved.Claim(Scope, Root, Allocator, Evidence, 201));
    CHECK(moved.Claim(Scope, Root, Allocator, Evidence, 207));

    fixture.session.step = 0;
    fixture.session.mutateCandidate = nullptr;
    auto replay = fixture.writer.SealGrants(fixture.Request());
    CHECK(replay.status == WriteStatus::Unconfirmed && !replay.receipt && fixture.session.commits == 1);
    CHECK(fixture.session.persisted == std::vector<std::uint32_t>({201, 207}));
}

void EmptyAndInvalid()
{
    Fixture empty(true);
    auto request = empty.Request();
    request.candidates = {};
    auto outcome = empty.writer.SealGrants(request);
    CHECK(outcome.status == WriteStatus::InsertedDurably && outcome.receipt && empty.session.sealed);
    CHECK(empty.session.persisted.empty());
    if (outcome.receipt)
        CHECK(!outcome.receipt->Claim(Scope, Root, Allocator, Evidence, 201));

    Fixture fixture;
    auto refuse = [&](GrantCaptureRequest bad)
    {
        auto const result = fixture.writer.SealGrants(bad);
        CHECK(result.status == WriteStatus::Refused && !result.receipt && fixture.session.step == 0);
    };
    for (auto const& invalid : {std::array{0u, 201u}, std::array{201u, 201u}, std::array{71u, 201u}})
    {
        auto bad = fixture.Request();
        bad.candidates = invalid;
        refuse(bad);
    }
    std::vector<std::uint32_t> oversized(MaximumGrantCandidates + 1, 201);
    auto bad = fixture.Request();
    bad.candidates = oversized;
    refuse(bad);
    bad = fixture.Request();
    ++bad.scope.epoch[0];
    refuse(bad);
    bad = fixture.Request();
    ++bad.root.generation;
    refuse(bad);
    bad = fixture.Request();
    ++bad.root.ordinal;
    refuse(bad);
    bad = fixture.Request();
    bad.allocator = {};
    refuse(bad);
    bad = fixture.Request();
    ++bad.allocator[0];
    refuse(bad);
    fixture.session.allocator.reset();
    refuse(fixture.Request());
}

void FullSeal()
{
    Fixture fixture;
    std::array<std::uint32_t, MaximumGrantCandidates> keys{};
    for (std::size_t i = 0; i < keys.size(); ++i)
        keys[i] = static_cast<std::uint32_t>(2000 + i);
    fixture.session.script = Capture(keys);
    auto request = fixture.Request();
    request.candidates = keys;
    auto result = fixture.writer.SealGrants(request);
    CHECK(result.status == WriteStatus::InsertedDurably && result.receipt);
    CHECK(std::ranges::equal(fixture.session.persisted, keys));
    if (result.receipt)
        CHECK(result.receipt->Claim(Scope, Root, Allocator, Evidence, keys.back()));
}

void Faults()
{
    auto verifyFailure = [](Fixture& f, bool durable = false)
    {
        auto result = f.writer.SealGrants(f.Request());
        CHECK(result.status == WriteStatus::Unconfirmed && !result.receipt && f.session.abandons == 1);
        CHECK(f.session.sealed == durable);
        CHECK(!f.writer.ReserveForwardAttempt());
    };

    for (std::size_t fault = 1; fault <= Capture().size(); ++fault)
    {
        Fixture fixture;
        fixture.session.fault = fault;
        verifyFailure(fixture);
        CHECK(fixture.session.step == fault);
    }

    for (auto [position, value] : {std::pair{2u, 2u}, {3u, 2u}, {4u, 3u}, {5u, 1u}, {6u, 95u},
            {7u, 71u}, {8u, 1u}, {9u, 1u}, {10u, 2u}, {11u, 0u}, {12u, 2u}})
    {
        Fixture fixture;
        fixture.session.fault = position;
        fixture.session.faultResult = value;
        verifyFailure(fixture);
        CHECK(fixture.session.step == position && fixture.session.commits == 0);
    }

    Fixture stale;
    stale.session.rolloverBeforeCommit = true;
    verifyFailure(stale);
    CHECK(!stale.session.commits);

    Fixture committed;
    committed.session.rolloverAfterCommit = true;
    verifyFailure(committed, true);
    CHECK(committed.session.commits == 1);

    Fixture lost;
    lost.session.loseAckAfterCommit = true;
    verifyFailure(lost, true);
    CHECK(lost.session.commits == 1 && lost.session.persisted.size() == 2);
}
}

int main()
{
    SuccessfulSeal();
    EmptyAndInvalid();
    FullSeal();
    Faults();
    std::cout << "grant capture: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
