// TEST-ONLY: Codex's Core #190 protected grant transaction on a disposable, socket-only MySQL (W4; Codex #68
// 7423746917). The exact ProtectedGrantWriter drives the exact MySqlGrantTransaction on a real libmysqlclient
// connection, under the disposable writer account, with the custody schema as the default schema and the character
// schema named explicitly. The grant is first sealed by the exact custody Writer on the same server.
//
// The native session here is a test double: it owns no Item objects, and InspectDetachedGrants deliberately does
// NOT check for durable item conflicts, so the database's own keys are what the collision cases exercise.
//
// usage: grant_txn_db_case <socket> <grant socket> <version> <case> <account>
// The password arrives in PB59_PASSWORD and is never printed. The grant socket is either the server socket or the
// runner's fault-injecting proxy.
#include <mysql.h>

// TEST-ONLY SHIM. #190 calls mysql_stmt_warning_count(), which libmysqlclient 8.0.46 does not declare (it exists only
// in the #190 fake fixture), so the exact header can't compile against a real client. To exercise the database
// behaviour anyway, this shim reports the connection's warning count for the last statement, which is what
// mysql_warning_count() returns after mysql_stmt_execute(). Every statement #190 runs is on its one connection.
namespace
{
MYSQL* grantConnection = nullptr;
}
inline unsigned int mysql_stmt_warning_count(MYSQL_STMT*) noexcept
{
    return grantConnection ? mysql_warning_count(grantConnection) : 1u;
}

#include "PB59CustodyBoot.h"
#include "PB59MySqlGrantTransaction.h"
#include "mysql_marker_session.h"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <unistd.h>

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
std::string const Custody = "acore_pb59_custody", Characters = "acore_characters";
unsigned long grantThread = 0;     // the grant connection's server thread id, which the provider would attest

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

std::optional<GrantSealReceipt> Seal()
{
    GrantSession session(socketPath, Custody, Expected(), account, password);
    Writer<GrantSession> writer(session, Scope());
    if (writer.AllocateGeneration() != Root.generation)
        return std::nullopt;
    auto reservation = writer.ReserveForwardAttempt();
    if (!reservation ||
        writer.InsertForward(std::move(*reservation), Original()).status != WriteStatus::InsertedDurably)
        return std::nullopt;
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
    grantConnection = mysql;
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
        if (!writer.Begin(tx, Characters))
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
        row.slot = static_cast<std::uint8_t>(23 + position);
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
        return writer.InsertGrant(tx, permit, row);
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

unsigned Try(MySqlSession& session, std::string const& sql)
{
    auto const before = session.Errors().size();
    bool const ok = session.Raw(sql);
    return ok ? 0u : (session.Errors().size() > before ? session.Errors().back() : 1u);
}

void Run(Faults faults)
{
    auto receipt = Seal();
    Emit("sealed_by_exact_writer", receipt.has_value());
    if (!receipt)
        return;
    DbSession session(std::move(faults));
    ProtectedGrantWriter<DbSession> grant(session);
    auto const status = grant.Run({Scope(), Root, Allocator(), Original()}, std::move(*receipt));
    std::cout << "{\"case\": \"" << caseName << "\", \"result\": {\"status\": \"" << Name(status)
              << "\", \"saves\": " << session.saves << ", \"commits\": " << session.commits << ", \"retains\": "
              << session.retains << ", \"abandons\": " << session.abandons << "}}" << std::endl;

    // Whatever the outcome, the physical connection is gone once Run returns, so no open transaction keeps holding
    // custody or row locks (and an unconfirmed one has been rolled back or committed by the server).
    std::string const alive = "SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " +
        std::to_string(grantThread);
    std::optional<std::string> count;
    for (int i = 0; i < 40 && (count = Admin().Scalar(alive)) && *count != "0"; ++i)
        usleep(50000);
    Emit("grant_connection_closed_when_run_returns", count && *count == "0", count.value_or("?"));

    // Custody is retained in every outcome: the root is still unresolved at the next boot.
    MySqlSession boot(socketPath, Custody, Expected(), account, password);
    boot.grantIsolation = GrantIsolation::Accepted;
    auto const scan = InspectBeforeUpdates(boot, Scope());
    Emit("boot_scan_unresolved", scan == BootStatus::Unresolved, std::to_string(static_cast<int>(scan)));
}

std::string const ForeignItem =
    "INSERT INTO item_instance (guid, itemEntry, owner_guid, enchantments) VALUES (777, 1, 900, '')";

void Kill()
{
    Emit("killed_grant_connection", grantThread && Try(Admin(), "KILL CONNECTION " + std::to_string(grantThread)) == 0,
        std::to_string(grantThread));
}

std::map<std::string, std::function<void()>> const Cases{
    {"commit", [] { Run({}); }},
    {"guid_collision_first", [] { Run({}); }},
    {"guid_collision_second", [] { Run({}); }},
    {"slot_collision_second", [] { Run({}); }},
    {"link_guid_collision_second", [] { Run({}); }},
    {"lost_ack_applied", [] { Run({}); }},
    {"lost_ack_not_applied", [] { Run({}); }},
    {"reconnect_enabled", [] { Run({.reconnect = true}); }},
    {"foreign_connection_id", [] { Run({.foreignConnectionId = true}); }},
    {"kill_between_items", [] {
        Faults f;
        f.beforeStage = [](std::size_t position) {
            if (position != 1)
                return;
            Kill();
        };
        Run(std::move(f));
    }},
    {"kill_before_commit", [] {
        Faults f;
        f.beforeCommit = [] {
            Kill();
        };
        Run(std::move(f));
    }},
    // While the grant transaction holds both rows uncommitted, a concurrent ordinary writer is made to wait on the
    // same GUID and on the same slot; it can't create a duplicate.
    {"concurrent_duplicate_waits", [] {
        Faults f;
        f.beforeCommit = [] {
            (void)Admin().Raw("SET SESSION innodb_lock_wait_timeout = 1");
            Emit("concurrent_same_guid_waits", Try(Admin(), ForeignItem) == 1205);
            Emit("concurrent_same_slot_waits", Try(Admin(), "INSERT INTO character_inventory (guid, bag, slot, item) "
                "VALUES (500, 0, 23, 990777)") == 1205);
        };
        Run(std::move(f));
        Emit("after_commit_same_guid_rejected", Try(Admin(), ForeignItem) == 1062);
        Emit("after_commit_same_slot_rejected", Try(Admin(), "INSERT INTO character_inventory (guid, bag, slot, item) "
            "VALUES (500, 0, 23, 990777)") == 1062);
    }},
};
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, _] : Cases)
            std::cout << name << '\n';
        return 0;
    }
    if (argc != 6)
        return 2;
    socketPath = argv[1];
    grantSocket = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    account = argv[5];
    if (char const* secret = std::getenv("PB59_PASSWORD"))
        password = secret;
    auto const found = Cases.find(caseName);
    if (found == Cases.end())
        return 2;
    found->second();
    return 0;
}
