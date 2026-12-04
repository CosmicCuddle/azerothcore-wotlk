#include "PB59ProtectedGrantWriter.h"
#include <iostream>
#include <type_traits>

class Item
{
public:
    static bool Use(PB59::Custody::GrantCreationPermit& permit, std::uint32_t guid,
        PB59::Custody::GrantActorIdentity const& actor)
    {
        return permit.Consume(guid, actor.owner, actor.ownerIncarnation, actor.sessionIncarnation);
    }
};

namespace
{
using namespace PB59::Custody;
using Scalar = std::optional<std::uint64_t>;

constexpr StoreScope Scope{9, 4, {17}};
constexpr Attempt Root{1, 1};
constexpr AllocatorIncarnation Allocator{49, 51};
constexpr std::array Originals{71u, 95u};
constexpr ItemWriteEvidence Original{45, 17, 31, 14, 56, 26, Originals};
constexpr std::array Candidates{201u, 207u};
constexpr InventoryWriterTransaction Transaction{{2}, 61, 25, Root.generation};
constexpr GrantActorIdentity Actor{45, 17, 31, 14, 56, 26};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "protected grant line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct SealSession
{
    std::uint64_t generation = 0;
    bool BeginAttested() noexcept { return true; }
    bool BeginGrantCapture() noexcept { return true; }
    std::optional<AllocatorIncarnation> CurrentAllocator() noexcept { return Allocator; }
    bool CommitDurably() noexcept { return true; }
    void Abandon() noexcept { CHECK(false); }

    Scalar ReadInteger(std::string_view sql, std::span<Parameter const> params) noexcept
    {
        if (sql == Statement::LockStore)
            return generation;
        if (sql == GrantStatement::LockRoot)
            return Root.ordinal;
        if (sql == GrantStatement::CountOriginals || sql == GrantStatement::CountActiveOriginals)
            return Originals.size();
        if (sql == GrantStatement::LockOriginalAt)
            return Originals[std::get<std::uint64_t>(params.back())];
        return 0;
    }

    Scalar Execute(std::string_view sql, std::span<Parameter const>) noexcept
    {
        if (sql == Statement::AdvanceGeneration)
            ++generation;
        return 1;
    }
};

GrantSealReceipt Seal()
{
    SealSession session;
    Writer writer(session, Scope);
    CHECK(writer.AllocateGeneration() == Root.generation);
    auto reservation = writer.ReserveForwardAttempt();
    CHECK(reservation && reservation->ReservedAttempt() == Root);
    CHECK(writer.InsertForward(std::move(reservation.value()), Original).status == WriteStatus::InsertedDurably);
    auto grant = writer.SealGrants({Scope, Root, Original, Allocator, Candidates});
    CHECK(grant.status == WriteStatus::InsertedDurably && grant.receipt);
    return std::move(grant.receipt).value();
}

enum class Fault
{
    None, Open, ScopeLock, MissingRoot, MissingOriginal, MissingSeal, Count, Member, Inspect, ReconnectDuringRead,
    OwnerChangesDuringCallback, ReplanAfterAttach, AllocatorChangesAfterSave, Callback, Attach, Save, Commit, AckLost,
    UnspentPermit
};

struct Session
{
    InventoryWriterTransaction current = Transaction;
    GrantMaterializationAuthority authority{Scope, Root, Allocator, Actor, GrantActorKind::RandomBot, 28};
    DetachedGrantPlan plan{28, {207, 201}};
    Fault fault = Fault::None;
    std::vector<std::uint64_t> catalogue{201, 207};
    std::optional<std::uint32_t> blockedOriginal;
    std::vector<std::string_view> events;
    unsigned inspected = 0, callbacks = 0, attachments = 0, saves = 0, commits = 0, retains = 0, abandons = 0;
    bool running = false, locked = false, durable = false;
    std::uint32_t* mutateOriginal = nullptr;

    std::optional<InventoryWriterTransaction> OpenGrantMaterialization(StoreScope const& scope) noexcept
    {
        CHECK(scope == Scope);
        events.push_back("open");
        if (mutateOriginal)
            *mutateOriginal = 400;
        if (fault == Fault::Open)
            return std::nullopt;
        running = true;
        return current;
    }

    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() noexcept
    {
        return running ? std::optional(current) : std::nullopt;
    }

    std::optional<GrantMaterializationAuthority> CurrentGrantAuthority(InventoryWriterTransaction const&) noexcept
    {
        return running ? std::optional(authority) : std::nullopt;
    }

    Scalar ReadInteger(InventoryWriterTransaction const& transaction, std::string_view sql,
        std::span<Parameter const> params) noexcept
    {
        CHECK(running && transaction == current);
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(params.size()));
        CHECK(std::get<std::uint64_t>(params[0]) == Scope.installation);
        CHECK(std::get<std::uint64_t>(params[1]) == Scope.realm);
        events.push_back(sql);
        if (sql == InventoryWriterStatement::LockGeneration)
        {
            CHECK(std::get<std::uint64_t>(params[2]) == Format && std::get<RestoreEpoch>(params[3]) == Scope.epoch);
            if (fault == Fault::ScopeLock)
                return std::nullopt;
            locked = true;
            return Root.generation;
        }

        CHECK(locked && !callbacks && !attachments && !saves);
        if (sql == GrantStatement::IsActiveOriginal)
        {
            CHECK(inspected == 1);
            return blockedOriginal == std::get<std::uint64_t>(params.back());
        }

        CHECK(!inspected && std::get<std::uint64_t>(params[2]) == Root.generation);
        CHECK(std::get<std::uint64_t>(params[3]) == Root.ordinal);
        if (sql == GrantStatement::LockRoot)
        {
            CHECK(std::ranges::equal(params.subspan(4), std::array{Parameter(45u), Parameter(17u), Parameter(31u),
                Parameter(14u), Parameter(56u), Parameter(26u), Parameter(2u)}));
            return fault == Fault::MissingRoot ? std::nullopt : Scalar(Root.ordinal);
        }

        if (sql == GrantStatement::CountOriginals || sql == GrantStatement::CountActiveOriginals)
            return Originals.size();
        if (sql == GrantStatement::LockOriginalAt)
            return fault == Fault::MissingOriginal ? std::nullopt
                : Scalar(Originals[std::get<std::uint64_t>(params.back())]);
        if (sql == GrantStatement::LockSet)
        {
            CHECK(std::get<AllocatorIncarnation>(params.back()) == Allocator);
            return fault == Fault::MissingSeal ? std::nullopt : Scalar(Candidates.size());
        }
        if (sql == GrantStatement::CountCandidates)
            return fault == Fault::Count ? 1 : catalogue.size();

        CHECK(sql == GrantStatement::LockCandidateAt);
        auto const position = std::get<std::uint64_t>(params.back());
        if (fault == Fault::ReconnectDuringRead)
            ++current.sequence;
        return fault == Fault::Member ? std::nullopt : Scalar(catalogue.at(position));
    }

    std::optional<DetachedGrantPlan> InspectDetachedGrants(InventoryWriterTransaction const& transaction,
        std::uint64_t serial) noexcept
    {
        CHECK(locked && transaction == current && serial == authority.planSerial);
        ++inspected;
        events.push_back("inspect");
        if (fault == Fault::Inspect)
            return std::nullopt;
        return plan;
    }

    void CheckAction(InventoryWriterTransaction const& transaction, std::uint64_t serial,
        std::size_t position, std::uint32_t item)
    {
        CHECK(locked && transaction == current && serial == authority.planSerial);
        CHECK(position < plan.items.size() && plan.items[position] == item);
    }

    bool NotifyGrantCreation(InventoryWriterTransaction const& tx, std::uint64_t serial,
        std::size_t position, std::uint32_t item, GrantCreationPermit& permit) noexcept
    {
        CheckAction(tx, serial, position, item);
        CHECK(callbacks == position && attachments == position && saves == position);
        CHECK(std::ranges::count(events, GrantStatement::IsActiveOriginal) ==
            static_cast<std::ptrdiff_t>(plan.items.size()));
        ++callbacks;
        events.push_back("notify");
        if (fault == Fault::UnspentPermit)
            return true;
        CHECK(!Item::Use(permit, item + 1, authority.actor));
        CHECK(Item::Use(permit, item, authority.actor));
        CHECK(!Item::Use(permit, item, authority.actor));
        if (fault == Fault::OwnerChangesDuringCallback)
            ++authority.actor.sessionIncarnation;
        return fault != Fault::Callback;
    }

    bool AttachGrant(InventoryWriterTransaction const& tx, std::uint64_t serial,
        std::size_t position, std::uint32_t item) noexcept
    {
        CheckAction(tx, serial, position, item);
        CHECK(callbacks == position + 1 && attachments == position && saves == position);
        ++attachments;
        events.push_back("attach");
        if (fault == Fault::ReplanAfterAttach)
            ++authority.planSerial;
        return fault != Fault::Attach;
    }

    bool StageGrantSave(InventoryWriterTransaction const& tx, std::uint64_t serial,
        std::size_t position, std::uint32_t item) noexcept
    {
        CheckAction(tx, serial, position, item);
        CHECK(callbacks == position + 1 && attachments == position + 1 && saves == position);
        ++saves;
        events.push_back("save");
        if (fault == Fault::AllocatorChangesAfterSave)
            ++authority.allocator.front();
        return fault != Fault::Save;
    }

    bool CommitDurably(InventoryWriterTransaction const& transaction) noexcept
    {
        CHECK(locked && transaction == current && saves == plan.items.size());
        ++commits;
        events.push_back("commit");
        if (fault == Fault::Commit)
            return false;
        durable = true;
        running = locked = false;
        return fault != Fault::AckLost;
    }

    void RetainGrantCustody(std::uint64_t serial) noexcept
    {
        CHECK(serial == plan.serial && callbacks && !abandons);
        ++retains;
        events.push_back("retain");
    }

    void Abandon() noexcept
    {
        if (callbacks)
            CHECK(retains == 1);
        ++abandons;
        events.push_back("abandon");
        running = locked = false;
    }
};

static_assert(ProtectedGrantSession<Session>);

GrantMaterializationStatus Run(Session& session)
{
    ProtectedGrantWriter writer(session);
    auto originals = Originals;
    auto request = GrantMaterializationRequest{Scope, Root, Allocator, Original};
    request.original.items = originals;
    session.mutateOriginal = &originals.front();
    auto const result = writer.Run(request, Seal());
    auto const eventCount = session.events.size();
    CHECK(writer.Run(request, Seal()) == GrantMaterializationStatus::Refused && session.events.size() == eventCount);
    CHECK(!session.running && !session.locked && originals.front() == 400);
    return result;
}

void Success()
{
    Session session;
    CHECK(Run(session) == GrantMaterializationStatus::Committed);
    CHECK(session.callbacks == 2 && session.attachments == 2 && session.saves == 2 && session.commits == 1);
    CHECK(!session.retains && !session.abandons && session.durable && session.events.back() == "commit");

    Session subset;
    subset.plan.items.pop_back();
    CHECK(Run(subset) == GrantMaterializationStatus::Committed && subset.saves == 1);
}

template<class Configure>
void Refused(Configure configure)
{
    Session session;
    configure(session);
    CHECK(Run(session) == GrantMaterializationStatus::Refused);
    CHECK(!session.callbacks && !session.attachments && !session.saves && !session.commits);
    CHECK(!session.retains && session.abandons == 1 && !session.durable);
}

void Preflight()
{
    for (auto fault : {Fault::Open, Fault::ScopeLock, Fault::MissingRoot, Fault::MissingOriginal, Fault::MissingSeal,
            Fault::Count, Fault::Member, Fault::Inspect, Fault::ReconnectDuringRead})
        Refused([fault](auto& s) { s.fault = fault; });

    for (auto kind : {GrantActorKind::Human, GrantActorKind::Altbot, GrantActorKind::Unknown})
        Refused([kind](auto& s) { s.authority.kind = kind; });

    Refused([](auto& s) { ++s.authority.scope.epoch.front(); });
    Refused([](auto& s) { ++s.authority.root.ordinal; });
    Refused([](auto& s) { ++s.authority.allocator.front(); });
    Refused([](auto& s) { ++s.authority.actor.ownerIncarnation; });
    Refused([](auto& s) { ++s.authority.actor.ticket; });
    Refused([](auto& s) { ++s.current.generation; });
    Refused([](auto& s) { ++s.plan.serial; });
    Refused([](auto& s) { s.catalogue.back() = 208; });
    Refused([](auto& s) { s.plan.items.clear(); });
    Refused([](auto& s) { s.plan.items.back() = 0; });
    Refused([](auto& s) { s.plan.items.back() = 209; });
    Refused([](auto& s) { s.plan.items.back() = 207; });
    Refused([](auto& s) { s.blockedOriginal = 201; });

    Session spent;
    ProtectedGrantWriter writer(spent);
    auto receipt = Seal();
    CHECK(receipt.Claim(Scope, Root, Allocator, Original, 201));
    CHECK(writer.Run({Scope, Root, Allocator, Original}, std::move(receipt)) == GrantMaterializationStatus::Refused);
    CHECK(!spent.callbacks && spent.abandons == 1);
}

void RequireRecovery()
{
    for (auto [fault, callbacks, attaches, saves, commits] : {
            std::tuple{Fault::OwnerChangesDuringCallback, 1u, 0u, 0u, 0u},
            std::tuple{Fault::ReplanAfterAttach, 1u, 1u, 0u, 0u},
            std::tuple{Fault::AllocatorChangesAfterSave, 1u, 1u, 1u, 0u},
            std::tuple{Fault::UnspentPermit, 1u, 0u, 0u, 0u},
            std::tuple{Fault::Callback, 1u, 0u, 0u, 0u},
            std::tuple{Fault::Attach, 1u, 1u, 0u, 0u},
            std::tuple{Fault::Save, 1u, 1u, 1u, 0u},
            std::tuple{Fault::Commit, 2u, 2u, 2u, 1u},
            std::tuple{Fault::AckLost, 2u, 2u, 2u, 1u}})
    {
        Session session;
        session.fault = fault;
        CHECK(Run(session) == GrantMaterializationStatus::Unconfirmed);
        CHECK(session.callbacks == callbacks && session.attachments == attaches && session.saves == saves);
        CHECK(session.commits == commits && session.retains == 1 && session.abandons == 1);
        CHECK(session.durable == (fault == Fault::AckLost));
        CHECK(session.events[session.events.size() - 2] == "retain" && session.events.back() == "abandon");
    }
}
}

int main()
{
    Success();
    Preflight();
    RequireRecovery();
    std::cout << "protected grants: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
