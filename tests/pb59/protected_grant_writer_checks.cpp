#ifdef PB59_TEST_MYSQL_GRANT
#include "PB59MySqlGrantTransaction.h"
#include <limits>
#else
#include "PB59ProtectedGrantWriter.h"
#endif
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

#ifndef PB59_TEST_MYSQL_GRANT
class PB59::Custody::MySqlGrantTransaction
{
public:
    static bool Use(GrantSavePermit& permit, InventoryWriterTransaction const& transaction,
        std::uint32_t owner, std::uint32_t item)
    {
        return permit.Consume(transaction, owner, item);
    }
};
#endif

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
    UnspentPermit, UnspentSave, Journal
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

#ifndef PB59_TEST_MYSQL_GRANT
    bool StageGrantSave(InventoryWriterTransaction const& tx, std::uint64_t serial,
        std::size_t position, std::uint32_t item, GrantSavePermit& permit) noexcept
    {
        CheckAction(tx, serial, position, item);
        CHECK(callbacks == position + 1 && attachments == position + 1 && saves == position);
        ++saves;
        events.push_back("save");
        if (fault == Fault::UnspentSave)
            return true;
        auto different = tx;
        ++different.sequence;
        CHECK(!MySqlGrantTransaction::Use(permit, different, authority.actor.owner, item));
        CHECK(!MySqlGrantTransaction::Use(permit, tx, authority.actor.owner + 1, item));
        CHECK(!MySqlGrantTransaction::Use(permit, tx, authority.actor.owner, item + 1));
        CHECK(MySqlGrantTransaction::Use(permit, tx, authority.actor.owner, item));
        CHECK(!MySqlGrantTransaction::Use(permit, tx, authority.actor.owner, item));
        if (fault == Fault::AllocatorChangesAfterSave)
            ++authority.allocator.front();
        return fault != Fault::Save;
    }
#endif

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

    bool StageSelectedGrantJournal(InventoryWriterTransaction const& tx, GrantMaterializationAuthority const& bound,
        std::span<std::uint32_t const> selected) noexcept
    {
        CHECK(tx == current && bound == authority && std::ranges::equal(selected, plan.items));
        CHECK(saves == plan.items.size() && !commits);
        return fault != Fault::Journal;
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

#ifndef PB59_TEST_MYSQL_GRANT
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
            std::tuple{Fault::UnspentSave, 1u, 1u, 1u, 0u},
            std::tuple{Fault::Journal, 2u, 2u, 2u, 0u},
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

#else
struct NativeSession : Session
{
    MYSQL connection;
    MySqlGrantTransaction writer{MySqlGrantTransaction::Connection(&connection)};
    MySqlCustodySessionSettings settings{"test_custody", "test_characters", "fixture_writer@localhost",
        "fixture_write_role", 3, 5};
    bool changeOwner = false;
    bool resetTimeoutsBeforeCommit = false;

    std::optional<InventoryWriterTransaction> OpenGrantMaterialization(StoreScope const& scope) noexcept
    {
        auto const opened = Session::OpenGrantMaterialization(scope);
        if (!opened || !writer.Begin(*opened, settings))
            return std::nullopt;
        return opened;
    }

    auto CurrentInventoryWrite() noexcept { return writer.CurrentInventoryWrite(); }

    Scalar ReadInteger(InventoryWriterTransaction const& tx, std::string_view sql,
        std::span<Parameter const> params) noexcept
    {
        auto result = Session::ReadInteger(tx, sql, params);
        CHECK(result.has_value());
        connection.value = result.value_or(0);
        return writer.ReadInteger(tx, sql, params);
    }

    bool StageGrantSave(InventoryWriterTransaction const& tx, std::uint64_t serial, std::size_t position,
        std::uint32_t item, GrantSavePermit& permit) noexcept
    {
        CheckAction(tx, serial, position, item);
        CHECK(callbacks == position + 1 && attachments == position + 1 && saves == position);
        ++saves;
        GrantStorageRow row;
        row.owner = Actor.owner + changeOwner;
        row.bag = 19;
        row.slot = static_cast<std::uint8_t>(position + 5);
        row.item = item;
        row.entry = 93;
        row.duration = 700;
        row.flags = 17;
        row.durability = 57;
        row.randomProperty = -78;
        row.charges = "-1 0 0 0 0 ";
        row.enchantments = "0 0 0 ";
        return writer.InsertGrant(tx, permit, row);
    }

    bool StageSelectedGrantJournal(InventoryWriterTransaction const& tx, GrantMaterializationAuthority const& bound,
        std::span<std::uint32_t const> selected) noexcept
    {
        return Session::StageSelectedGrantJournal(tx, bound, selected) &&
            writer.StageSelectedGrantJournal(tx, bound, selected);
    }

    bool CommitDurably(InventoryWriterTransaction const& tx) noexcept
    {
        CHECK(saves == plan.items.size() && connection.pendingRows == 7);
        if (resetTimeoutsBeforeCommit)
        {
            connection.metadataWait = 31536000;
            connection.rowWait = 50;
        }
        return writer.CommitDurably(tx);
    }

    void Abandon() noexcept
    {
        Session::Abandon();
        writer.Abandon();
    }
};

void NativeTransactions()
{
    using NativeFault = MYSQL::Fault;
    for (auto const fault : {NativeFault::None, NativeFault::Begin, NativeFault::ReadNull, NativeFault::ReadMultiple,
        NativeFault::ReadTruncated, NativeFault::DuplicateInstance, NativeFault::DuplicateSlot,
        NativeFault::ReconnectAfterInstance, NativeFault::ImplicitCommit, NativeFault::InsertWarning,
        NativeFault::ZeroAffected, NativeFault::JournalMember, NativeFault::StoredGrantChanged,
        NativeFault::CommitLost, NativeFault::ConnectionId})
    {
        NativeSession session;
        auto& db = session.connection;
        db.fault = fault;
        ProtectedGrantWriter writer(session);
        auto const result = writer.Run({Scope, Root, Allocator, Original}, Seal());
        bool const beforeEffects = fault == NativeFault::Begin || fault == NativeFault::ReadNull ||
            fault == NativeFault::ReadMultiple || fault == NativeFault::ReadTruncated;
        bool const committed = fault == NativeFault::None;
        bool const ackLost = fault == NativeFault::CommitLost;
        CHECK(result == (beforeEffects ? GrantMaterializationStatus::Refused :
            (committed ? GrantMaterializationStatus::Committed : GrantMaterializationStatus::Unconfirmed)));
        CHECK(db.starts == 1 && db.closes == 1 && db.pendingRows == 0 && !session.CurrentInventoryWrite());
        CHECK(db.commits == unsigned(committed || ackLost));
        CHECK(db.durableRows == ((committed || ackLost) ? 7 : 0));
        CHECK(session.retains == unsigned(!beforeEffects && !committed));
        CHECK(!session.writer.Begin(Transaction, session.settings));
        if (beforeEffects)
            CHECK(db.inserts.empty() && session.callbacks == 0);
        else if (committed)
        {
            CHECK(db.inserts.size() == 7 && db.identityReads == 2 && session.callbacks == 2);
            CHECK(db.settingsReads == 2);
            CHECK(db.storedGrantChecks == 4);
            CHECK(db.journalHeaderReads == 1 && db.journalCountReads == 1 && db.journalMemberReads == 2);
            CHECK(db.inserts[0].starts_with("INSERT INTO `test_characters`.item_instance "));
            CHECK(db.inserts[1].starts_with("INSERT INTO `test_characters`.character_inventory "));
            CHECK((db.parameters[0] == std::vector<std::string>{
                "93", "45", "0", "0", "1", "700", "-1 0 0 0 0 ", "17", "0 0 0 ", "-78", "57", "0", "", "207"}));
            CHECK((db.parameters[1] == std::vector<std::string>{"45", "19", "5", "207"}));
            CHECK((db.parameters[3] == std::vector<std::string>{"45", "19", "6", "201"}));
            CHECK(db.inserts[4] == GrantJournalStatement::InsertSet && db.parameters[4][7] == "2" &&
                db.parameters[4][8] == "2" && db.parameters[4][9] == "28");
            CHECK(db.inserts[5] == GrantJournalStatement::InsertMember && db.parameters[5][5] == "201");
            CHECK(db.inserts[6] == GrantJournalStatement::InsertMember && db.parameters[6][5] == "207");
            auto first = GrantJournalCodec::Decode(db.parameters[5][6]);
            auto second = GrantJournalCodec::Decode(db.parameters[6][6]);
            CHECK(first && first->item == 201 && first->slot == 6 && first->randomProperty == -78);
            CHECK(second && second->item == 207 && second->slot == 5 && second->charges == "-1 0 0 0 0 ");
            std::array const entries{LockedGrantJournal::Member{201, db.parameters[5][6]},
                LockedGrantJournal::Member{207, db.parameters[6][6]}};
            auto const legacy = GrantJournalCodec::Digest(Scope, Root, Allocator, entries, LegacyGrantJournalFormat, 0);
            constexpr GrantJournalDigest expected{0x46, 0xe7, 0x22, 0xa4, 0x6a, 0x40, 0x6a, 0x5c,
                0xac, 0xac, 0xb9, 0x70, 0x19, 0x70, 0x58, 0xe3, 0xf7, 0x20, 0x38, 0x4f, 0x0a, 0x8d, 0x6b, 0xf8,
                0x6a, 0xd2, 0xc8, 0x6f, 0x93, 0x90, 0x52, 0x5d};
            CHECK(legacy == expected);
            auto const digest = GrantJournalCodec::Digest(Scope, Root, Allocator, entries, GrantJournalFormat, 28);
            CHECK(digest && db.parameters[4][6] ==
                std::string(reinterpret_cast<char const*>(digest->data()), digest->size()));
            CHECK(digest != legacy);
            CHECK(GrantJournalCodec::Digest(Scope, Root, Allocator, entries, GrantJournalFormat, 29) != digest);
            CHECK(!GrantJournalCodec::Digest(Scope, Root, Allocator, entries, GrantJournalFormat, 0));
            CHECK(!GrantJournalCodec::Digest(Scope, Root, Allocator, entries, LegacyGrantJournalFormat, 28));
            CHECK(!GrantJournalCodec::Digest(Scope, Root, Allocator, entries, GrantJournalFormat + 1, 28));
            auto const otherEpoch = GrantJournalCodec::Digest({9, 4, {18}}, Root, Allocator, entries, GrantJournalFormat, 28);
            auto const otherRoot = GrantJournalCodec::Digest(Scope, {1, 2}, Allocator, entries, GrantJournalFormat, 28);
            CHECK(otherEpoch && otherEpoch != digest);
            CHECK(otherRoot && otherRoot != digest);
            auto const& payload = entries.front().payload;
            CHECK(!GrantJournalCodec::Decode(std::string_view(payload).substr(0, payload.size() - 1)));
            CHECK(!GrantJournalCodec::Decode(payload + "x"));
            auto changed = entries;
            changed.front().payload.back() ^= 1;
            CHECK(GrantJournalCodec::Digest(Scope, Root, Allocator, changed, GrantJournalFormat, 28) != digest);
            std::ranges::reverse(changed);
            CHECK(!GrantJournalCodec::Digest(Scope, Root, Allocator, changed, GrantJournalFormat, 28));
        }
        else if (fault == NativeFault::DuplicateSlot)
            CHECK(db.inserts.size() == 2 && session.callbacks == 1);
        else if (fault == NativeFault::JournalMember)
            CHECK(db.inserts.size() == 6 && session.callbacks == 2);
        else if (fault == NativeFault::StoredGrantChanged)
            CHECK(db.inserts.size() == 7 && session.callbacks == 2 && db.storedGrantChecks == 1);
        else if (fault != NativeFault::ConnectionId && !ackLost)
            CHECK(db.inserts.size() == 1 && session.callbacks == 1);
    }

    for (auto const state : {0u, 1u, 2u, 3u, 4u})
    {
        NativeSession session;
        if (state == 0)
            session.settings.charactersSchema = "bad`schema";
        else if (state == 1)
            session.connection.reconnect = true;
        else if (state == 2)
            session.connection.server_status |= SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY;
        else if (state == 3)
            session.connection.server_status |= SERVER_STATUS_IN_TRANS;
        else
            session.changeOwner = true;
        ProtectedGrantWriter writer(session);
        auto const result = writer.Run({Scope, Root, Allocator, Original}, Seal());
        CHECK(result == (session.changeOwner ? GrantMaterializationStatus::Unconfirmed :
            GrantMaterializationStatus::Refused));
        CHECK(session.connection.closes == 1 && session.connection.inserts.empty() && !session.connection.commits);
        CHECK(session.connection.starts == unsigned(session.changeOwner));
    }
}

void NativeJournalReadback()
{
    using Fault = MYSQL::Fault;
    for (auto const fault : {Fault::JournalReadDenied, Fault::StoredJournalHeaderChanged,
        Fault::StoredJournalMemberChanged, Fault::StoredJournalMemberMissing, Fault::StoredJournalMemberExtra,
        Fault::StoredJournalMemberMoved})
    {
        NativeSession session;
        auto& db = session.connection;
        db.fault = fault;
        ProtectedGrantWriter writer(session);
        CHECK(writer.Run({Scope, Root, Allocator, Original}, Seal()) == GrantMaterializationStatus::Unconfirmed);
        CHECK(db.inserts.size() == 7 && session.saves == 2 && session.retains == 1);
        CHECK(db.settingsReads == 1 && db.closes == 1 && !db.commits && !db.durableRows && !db.pendingRows);
        CHECK(db.journalHeaderReads == unsigned(fault != Fault::JournalReadDenied));
        CHECK(db.journalCountReads == unsigned(fault != Fault::JournalReadDenied &&
            fault != Fault::StoredJournalHeaderChanged));
        CHECK(db.journalMemberReads == unsigned(fault == Fault::StoredJournalMemberChanged ||
            fault == Fault::StoredJournalMemberMoved));
        CHECK(db.storedGrantChecks == 0);
    }
}

template<class Configure>
void RefuseNativeSettings(Configure configure, bool validConfig = true)
{
    NativeSession session;
    configure(session);
    auto const& db = session.connection;
    ProtectedGrantWriter writer(session);
    CHECK(writer.Run({Scope, Root, Allocator, Original}, Seal()) == GrantMaterializationStatus::Refused);
    CHECK(db.closes == 1 && db.starts == unsigned(validConfig) && db.settingsReads == unsigned(validConfig));
    CHECK(db.inserts.empty() && !session.callbacks && !db.commits && !db.durableRows && !db.pendingRows);
}

void NativeSettingsAttestation()
{
    RefuseNativeSettings([](auto& s) { s.connection.defaultSchema = "other_custody"; });
    RefuseNativeSettings([](auto& s) { s.connection.account = "other_writer@localhost"; });
    RefuseNativeSettings([](auto& s) { s.connection.role = "NONE"; });
    RefuseNativeSettings([](auto& s) { s.connection.strict = false; });
    RefuseNativeSettings([](auto& s) { s.connection.metadataWait = 31536000; });
    RefuseNativeSettings([](auto& s) { s.connection.rowWait = 50; });
    RefuseNativeSettings([](auto& s) { s.settings.metadataLockWaitSeconds = 0; }, false);
    RefuseNativeSettings([](auto& s) { s.settings.rowLockWaitSeconds = 0; }, false);
    RefuseNativeSettings([](auto& s) { s.settings.charactersSchema = s.settings.custodySchema; }, false);
    RefuseNativeSettings([](auto& s) { s.settings.mysqlRole = s.connection.role = "NONE"; }, false);

    NativeSession session;
    session.resetTimeoutsBeforeCommit = true;
    auto const& db = session.connection;
    ProtectedGrantWriter writer(session);
    CHECK(writer.Run({Scope, Root, Allocator, Original}, Seal()) == GrantMaterializationStatus::Unconfirmed);
    CHECK(db.inserts.size() == 7 && db.settingsReads == 2 && session.retains == 1);
    CHECK(db.closes == 1 && !db.commits && !db.durableRows && !db.pendingRows);
}

void NativeMutationResults()
{
    for (auto const count : {0ull, 1ull, 2ull, std::numeric_limits<unsigned long long>::max()})
    {
        MYSQL db;
        db.affectedRows = count;
        MySqlCustodyConnection connection{MySqlCustodyConnection::Connection(&db)};
        CHECK(connection.Begin(db.thread));
        auto const result = connection.ExecuteMutation("DELETE FROM fixture_custody WHERE root = 19", {});
        if (count == std::numeric_limits<unsigned long long>::max())
            CHECK(!result && !connection.Current());
        else
            CHECK(result == count && connection.Current());
        connection.Close();
        CHECK(db.closes == 1 && db.commits == 0);
    }

    MYSQL db;
    MySqlCustodyConnection connection{MySqlCustodyConnection::Connection(&db)};
    CHECK(connection.Begin(db.thread));
    CHECK(!connection.ExecuteMutation("SELECT 1", {}) && !connection.Current());
    connection.Close();
    CHECK(db.closes == 1 && db.commits == 0);
}
#endif
}

int main()
{
#ifdef PB59_TEST_MYSQL_GRANT
    NativeTransactions();
    NativeJournalReadback();
    NativeSettingsAttestation();
    NativeMutationResults();
#else
    Success();
    Preflight();
    RequireRecovery();
#endif
    std::cout << "protected grants: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
