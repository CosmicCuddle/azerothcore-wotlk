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
#include "grant_txn_session.h"

namespace
{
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
    // The runner sets a non-strict global sql_mode first. Charges that pass InsertGrant's own checks (non-empty,
    // at most 255 bytes) but hold an invalid utf8mb4 sequence are then stored truncated with warning 1366 instead
    // of failing; #195's connection-level warning check must refuse them. (An over-long value never reaches SQL.)
    {"server_warning_on_insert", [] {
        Faults f;
        f.row = [](GrantStorageRow& row) {
            if (row.item == Candidates[0])
                row.charges += "\xff\xfe";
        };
        Run(std::move(f));
    }},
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
