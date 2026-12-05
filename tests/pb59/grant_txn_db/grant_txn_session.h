// TEST-ONLY: the #190/#195 grant session shared by grant_txn_db_case.cpp and grant_clearance_case.cpp. Each driver
// includes it once (it defines functions and globals in an unnamed namespace).
#pragma once
#include <mysql.h>

#include "PB59CustodyBoot.h"
#include "PB59MySqlGrantTransaction.h"
#include "mysql_marker_session.h"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

class Item
{
public:
    static bool Use(PB59::Custody::GrantCreationPermit& permit, std::uint32_t guid,
        PB59::Custody::GrantActorIdentity const& actor)
    {
        return permit.Consume(guid, actor.owner, actor.ownerIncarnation, actor.sessionIncarnation);
    }
};

using namespace PB59::Custody;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, grantSocket, serverVersion, account, password;
// The two schema pins. grant_clearance_case.cpp points both at one database, as its clearance transport needs.
std::string Custody = "acore_pb59_custody", Characters = "acore_characters";
std::uint8_t slotBase = 23;        // backpack slot of the first granted item
unsigned long grantThread = 0;     // the grant connection's server thread id, which the provider would attest
std::vector<std::string> grantSessionSetup;   // statements run on the grant connection after connecting
bool grantResetAfterSetup = false;            // a pool's COM_RESET_CONNECTION after the setup statements (#208)
MYSQL* grantHandle = nullptr;                 // the grant connection, for faults that drift its own session
// #208: the writer verifies its actual session against these before evidence locks and before commit.
MySqlCustodySessionSettings grantSettings;

void Emit(std::string const& check, bool ok, std::string const& detail = {})
{
    std::string clean;
    for (char c : detail)
        clean += (c == '"' || c == '\\') ? ' ' : c;
    std::cout << "{\"case\": \"" << caseName << "\", \"check\": \"" << check << "\", \"ok\": "
              << (ok ? "true" : "false") << ", \"detail\": \"" << clean << "\"}" << std::endl;
}

Durability Expected() { return {serverVersion, 1}; }

StoreScope Scope()
{
    StoreScope scope{7, 1, {}};
    for (std::size_t i = 0; i < scope.epoch.size(); ++i)
        scope.epoch[i] = static_cast<std::uint8_t>(i + 1);
    return scope;
}

AllocatorIncarnation Allocator()
{
    AllocatorIncarnation allocator{};
    allocator.fill(0x5A);
    return allocator;
}

class GrantSession final : public MySqlSession
{
public:
    using MySqlSession::MySqlSession;

    [[nodiscard]] bool BeginGrantCapture() noexcept
    {
        auto const tables = Scalar("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() "
            "AND TABLE_NAME IN ('pb59_custody_grant_set', 'pb59_custody_grant_candidate') AND ENGINE = 'InnoDB'");
        return tables && *tables == "2" && BeginAttested();
    }

    [[nodiscard]] std::optional<AllocatorIncarnation> CurrentAllocator() noexcept { return Allocator(); }
};

std::array<std::uint32_t, 3> const Originals{101, 102, 103};
std::array<std::uint32_t, 2> const Candidates{777, 778};
constexpr Attempt Root{1, 1};
constexpr std::uint64_t PlanSerial = 28;
ItemWriteEvidence Original() { return {500, 11, 12, 13, 14, 15, Originals}; }

// Writes the forward root (and, if asked, a recovery marker) and seals the candidates, all with the exact Writer.
[[maybe_unused]] std::optional<GrantSealReceipt> Seal(std::optional<ClearanceRecovery>* recovery = nullptr)
{
    GrantSession session(socketPath, Custody, Expected(), account, password);
    Writer<GrantSession> writer(session, Scope());
    if (writer.AllocateGeneration() != Root.generation)
        return std::nullopt;
    auto reservation = writer.ReserveForwardAttempt();
    if (!reservation ||
        writer.InsertForward(std::move(*reservation), Original()).status != WriteStatus::InsertedDurably)
        return std::nullopt;
    if (recovery)
    {
        RecoveryEvidence evidence{Root, ItemWriteEvidence{500, 11, 12, 13, 14, 16, Originals}, 0, 1, 1};
        auto marker = writer.ReserveRecoveryAttempt(Root);
        if (!marker || writer.InsertRecovery(std::move(*marker), evidence).status != WriteStatus::InsertedDurably)
            return std::nullopt;
        *recovery = ClearanceRecovery{{1, 2}, evidence};
    }
    auto sealed = writer.SealGrants(GrantCaptureRequest{Scope(), Root, Original(), Allocator(), Candidates});
    if (sealed.status != WriteStatus::InsertedDurably || !sealed.receipt)
        return std::nullopt;
    return std::move(sealed.receipt);
}

MySqlGrantTransaction::Connection Connect(bool reconnect)
{
    MYSQL* mysql = mysql_init(nullptr);
    if (!mysql)
        return MySqlGrantTransaction::Connection(nullptr);
    unsigned int const timeout = 10, protocol = MYSQL_PROTOCOL_SOCKET, ssl = SSL_MODE_DISABLED;
    mysql_options(mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_READ_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_PROTOCOL, &protocol);
    mysql_options(mysql, MYSQL_OPT_SSL_MODE, &ssl);
    if (!mysql_real_connect(mysql, nullptr, account.c_str(), password.c_str(), Custody.c_str(), 0,
            grantSocket.c_str(), 0))
    {
        Emit("grant_connection", false, std::to_string(mysql_errno(mysql)));
        mysql_close(mysql);
        return MySqlGrantTransaction::Connection(nullptr);
    }
    grantThread = mysql_thread_id(mysql);
    for (auto const& statement : grantSessionSetup)
        if (mysql_query(mysql, statement.c_str()))
        {
            Emit("grant_session_setup", false, std::to_string(mysql_errno(mysql)));
            mysql_close(mysql);
            return MySqlGrantTransaction::Connection(nullptr);
        }
    if (grantResetAfterSetup && mysql_reset_connection(mysql))
        Emit("grant_session_reset", false, std::to_string(mysql_errno(mysql)));
    grantHandle = mysql;
    // Set after connecting: mysql_real_connect resets MYSQL_OPT_RECONNECT on some client versions.
    bool const flag = reconnect;
    mysql_options(mysql, MYSQL_OPT_RECONNECT, &flag);
    return MySqlGrantTransaction::Connection(mysql);
}

struct Faults
{
    bool reconnect = false;
    bool foreignConnectionId = false;
    std::function<void(std::size_t position)> beforeStage = {};
    std::function<void()> beforeCommit = {};
    std::function<void()> beforeJournal = {};         // after every item insert, before the selected-set journal
    std::function<void(GrantStorageRow&)> row = {};   // alters the staged row before its INSERT
};

// The native side of the contract, reduced to what the database sees. The plan is the sealed candidates in order.
struct DbSession
{
    MySqlGrantTransaction writer;
    Faults faults;
    std::unique_ptr<MySqlSession> other;     // a second physical connection, for the foreign-id case
    GrantMaterializationAuthority authority{Scope(), Root, Allocator(), GrantActorIdentity::From(Original()),
        GrantActorKind::RandomBot, PlanSerial};
    std::vector<std::uint32_t> plan{Candidates.begin(), Candidates.end()};
    unsigned retains = 0, abandons = 0, saves = 0, commits = 0;

    explicit DbSession(Faults f) : writer(Connect(f.reconnect)), faults(std::move(f)) {}

    std::optional<InventoryWriterTransaction> OpenGrantMaterialization(StoreScope const& scope) noexcept
    {
        if (!(scope == Scope()))
            return std::nullopt;
        InventoryWriterTransaction tx;
        tx.incarnation.fill(0x3C);
        tx.sequence = 1;
        tx.generation = Root.generation;
        tx.connection = grantThread;       // the physical identity the provider attests
        if (faults.foreignConnectionId)
        {
            other = std::make_unique<MySqlSession>(socketPath, Custody, Expected(), account, password);
            tx.connection = other->Thread();
        }
        if (!writer.Begin(tx, grantSettings))
            return std::nullopt;
        return tx;
    }

    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() noexcept
    {
        return writer.CurrentInventoryWrite();
    }

    std::optional<GrantMaterializationAuthority> CurrentGrantAuthority(InventoryWriterTransaction const& tx) noexcept
    {
        return writer.CurrentInventoryWrite() == tx ? std::optional(authority) : std::nullopt;
    }

    std::optional<std::uint64_t> ReadInteger(InventoryWriterTransaction const& tx, std::string_view sql,
        std::span<Parameter const> parameters) noexcept
    {
        return writer.ReadInteger(tx, sql, parameters);
    }

    std::optional<DetachedGrantPlan> InspectDetachedGrants(InventoryWriterTransaction const& tx,
        std::uint64_t serial) noexcept
    {
        if (writer.CurrentInventoryWrite() != tx || serial != PlanSerial)
            return std::nullopt;
        return DetachedGrantPlan{PlanSerial, plan};
    }

    bool NotifyGrantCreation(InventoryWriterTransaction const&, std::uint64_t, std::size_t position,
        std::uint32_t item, GrantCreationPermit& permit) noexcept
    {
        return position < plan.size() && plan[position] == item && Item::Use(permit, item, authority.actor);
    }

    bool AttachGrant(InventoryWriterTransaction const&, std::uint64_t, std::size_t position,
        std::uint32_t item) noexcept
    {
        return position < plan.size() && plan[position] == item;
    }

    bool StageGrantSave(InventoryWriterTransaction const& tx, std::uint64_t, std::size_t position, std::uint32_t item,
        GrantSavePermit& permit) noexcept
    {
        if (faults.beforeStage)
            faults.beforeStage(position);
        ++saves;
        GrantStorageRow row;
        row.owner = authority.actor.owner;
        row.bag = 0;
        row.slot = static_cast<std::uint8_t>(slotBase + position);
        row.item = item;
        row.entry = 2589;
        row.creator = 0;
        row.duration = 0;
        row.flags = 1;
        row.durability = 40 + static_cast<std::uint16_t>(position);
        row.randomProperty = -7;
        row.playedTime = 3;
        row.charges = "0 0 0 0 0 ";
        row.enchantments = "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 ";
        if (faults.row)
            faults.row(row);
        return writer.InsertGrant(tx, permit, row);
    }

    bool StageSelectedGrantJournal(InventoryWriterTransaction const& tx, GrantMaterializationAuthority const& granted,
        std::span<std::uint32_t const> selected) noexcept
    {
        if (faults.beforeJournal)
            faults.beforeJournal();
        return writer.StageSelectedGrantJournal(tx, granted, selected);
    }

    bool CommitDurably(InventoryWriterTransaction const& tx) noexcept
    {
        if (faults.beforeCommit)
            faults.beforeCommit();
        ++commits;
        return writer.CommitDurably(tx);
    }

    void RetainGrantCustody(std::uint64_t serial) noexcept { retains += serial == PlanSerial; }

    void Abandon() noexcept
    {
        ++abandons;
        writer.Abandon();
    }
};

static_assert(ProtectedGrantSession<DbSession>);

char const* Name(GrantMaterializationStatus status)
{
    switch (status)
    {
        case GrantMaterializationStatus::Committed: return "Committed";
        case GrantMaterializationStatus::Unconfirmed: return "Unconfirmed";
        default: return "Refused";
    }
}

MySqlSession& Admin()
{
    static MySqlSession root(socketPath, Characters, Expected());
    return root;
}

[[maybe_unused]] unsigned Try(MySqlSession& session, std::string const& sql)
{
    auto const before = session.Errors().size();
    bool const ok = session.Raw(sql);
    return ok ? 0u : (session.Errors().size() > before ? session.Errors().back() : 1u);
}
}
