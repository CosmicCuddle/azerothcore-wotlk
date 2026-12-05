// TEST-ONLY: least-privilege account and role acceptance (plan R1-R9 of tests/pb59/collector_db on #183) for the exact
// custody Writer, SealGrants, boot scan, OperatorClearance and locked collector, on a disposable, socket-only MySQL
// server. The owner approved these account/role tests in-session (#80 7422774902). Built and driven only by
// run_roles_db_acceptance.py, which creates the disposable accounts; the password arrives in PB59_PASSWORD and is
// never printed.
//
// usage: roles_db_case <socket> <version> <case> <account>
#include "PB59CustodyBoot.h"
#include "PB59CustodyClearance.h"
#include "PB59MySqlWholeInventoryCollector.h"
#include "mysql_marker_session.h"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <string>

using namespace PB59::Custody;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlClearanceSession;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, serverVersion, account, password;
std::string const Custody = "acore_pb59_custody", Characters = "acore_characters";

void Emit(std::string const& check, bool ok, std::string const& detail = {})
{
    std::string clean;
    for (char c : detail)
        clean += (c == '"' || c == '\\') ? ' ' : c;
    std::cout << "{\"case\": \"" << caseName << "\", \"check\": \"" << check << "\", \"ok\": "
              << (ok ? "true" : "false") << ", \"detail\": \"" << clean << "\"}" << std::endl;
}

Durability Expected() { return {serverVersion, 1}; }

std::string Errors(MySqlSession const& session)
{
    std::string out;
    for (auto e : session.Errors())
        out += (out.empty() ? "" : ",") + std::to_string(e);
    return out.empty() ? "none" : out;
}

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

std::array<std::uint32_t, 3> const ItemsA{101, 102, 103};
std::array<std::uint32_t, 2> const ItemsB{201, 202};
ItemWriteEvidence RootA() { return {500, 11, 12, 13, 14, 15, ItemsA}; }
ItemWriteEvidence RootB() { return {600, 21, 22, 23, 24, 25, ItemsB}; }

// Runs one statement and reports the server error number (0 = allowed).
unsigned Try(MySqlSession& session, std::string const& sql)
{
    auto const before = session.Errors().size();
    bool const ok = session.Raw(sql);
    return ok ? 0u : (session.Errors().size() > before ? session.Errors().back() : 1u);
}

void Denied(MySqlSession& session, std::string const& label, std::string const& sql)
{
    auto const error = Try(session, sql);
    Emit(label, error == 1142 || error == 1143 || error == 1044, std::to_string(error));
}

ClearanceStatus Clear(Attempt root, ItemWriteEvidence const& original, std::function<void(MySqlClearanceSession&)>
    setup = {})
{
    MySqlClearanceSession session(socketPath, Custody, Expected(), account, password);
    if (setup)
        setup(session);
    OperatorClearance<MySqlClearanceSession> clearance(session, Scope());
    ClearanceDigest digest{};
    digest.fill(0xAB);
    auto const status = clearance.Clear(ClearanceRequest{Scope(), root, original, std::nullopt, "operator-1",
        Resolution::VerifiedUnchanged, digest});
    Emit("session_errors", true, Errors(session));
    return status;
}

std::map<std::string, std::function<void()>> const Cases{
    // R1: the writer account runs the marker writer, grant seal and boot scan.
    {"writer_flow", [] {
        GrantSession session(socketPath, Custody, Expected(), account, password);
        Emit("connected", session.Open(), Errors(session));
        Writer<GrantSession> writer(session, Scope());
        auto const generation = writer.AllocateGeneration();
        Emit("allocate_generation", generation == 1u, Errors(session));
        if (!generation)
            return;
        auto const a = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), RootA());
        auto const b = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), RootB());
        Emit("insert_forward_roots", a.status == WriteStatus::InsertedDurably &&
            b.status == WriteStatus::InsertedDurably, Errors(session));
        std::array<std::uint32_t, 1> const candidate{777};
        auto const sealed = writer.SealGrants(GrantCaptureRequest{Scope(), {1, 1}, RootA(), Allocator(), candidate});
        Emit("seal_grants", sealed.status == WriteStatus::InsertedDurably, Errors(session));
        MySqlSession boot(socketPath, Custody, Expected(), account, password);
        boot.grantIsolation = GrantIsolation::Accepted;
        auto const status = InspectBeforeUpdates(boot, Scope());
        Emit("boot_scan_unresolved", status == BootStatus::Unresolved, Errors(boot));
    }},
    // R2: the writer account cannot clear, release, alter or drop.
    {"writer_denials", [] {
        MySqlSession s(socketPath, Custody, Expected(), account, password);
        Denied(s, "update_cleared_at_denied", "UPDATE pb59_custody_attempt SET cleared_at = NOW(6) WHERE 1 = 0");
        Denied(s, "delete_active_owner_denied", "DELETE FROM pb59_custody_active_owner WHERE 1 = 0");
        Denied(s, "delete_active_item_denied", "DELETE FROM pb59_custody_active_item WHERE 1 = 0");
        Denied(s, "update_restore_epoch_denied",
            "UPDATE pb59_custody_store SET restore_epoch = restore_epoch WHERE 1 = 0");
        Denied(s, "alter_denied", "ALTER TABLE pb59_custody_store ADD COLUMN x INT");
        Denied(s, "drop_denied", "DROP TABLE pb59_custody_member");
        Denied(s, "character_tables_denied", "SELECT COUNT(*) FROM acore_characters.character_inventory");
    }},
    // R3: the operator account clears root (1,1).
    {"operator_clearance", [] {
        auto const status = Clear({1, 1}, RootA());
        Emit("cleared_durably", status == ClearanceStatus::ClearedDurably,
            status == ClearanceStatus::ClearedDurably ? "ClearedDurably" : "not cleared");
    }},
    // R4: the operator account cannot create custody or move the generation.
    {"operator_denials", [] {
        MySqlSession s(socketPath, Custody, Expected(), account, password);
        Denied(s, "insert_attempt_denied", "INSERT INTO pb59_custody_attempt (installation_id) SELECT 0 FROM DUAL "
            "WHERE 1 = 0");
        Denied(s, "insert_active_owner_denied", "INSERT INTO pb59_custody_active_owner (installation_id) "
            "SELECT 0 FROM DUAL WHERE 1 = 0");
        Denied(s, "update_generation_denied",
            "UPDATE pb59_custody_store SET last_generation = last_generation WHERE 1 = 0");
        Denied(s, "update_attempt_identity_denied",
            "UPDATE pb59_custody_attempt SET owner_guid = owner_guid WHERE 1 = 0");
        Denied(s, "drop_denied", "DROP TABLE pb59_custody_member");
    }},
    // R5: the ordinary world account cannot touch custody at all.
    {"world_denials", [] {
        MySqlSession s(socketPath, Characters, Expected(), account, password);
        Emit("connected_to_characters", s.Open(), Errors(s));
        Denied(s, "select_custody_denied", "SELECT COUNT(*) FROM acore_pb59_custody.pb59_custody_attempt");
        Denied(s, "insert_custody_denied", "INSERT INTO acore_pb59_custody.pb59_custody_active_owner "
            "(installation_id) SELECT 0 FROM DUAL WHERE 1 = 0");
        Denied(s, "update_custody_denied",
            "UPDATE acore_pb59_custody.pb59_custody_attempt SET cleared_at = NOW(6) WHERE 1 = 0");
        Denied(s, "delete_custody_denied", "DELETE FROM acore_pb59_custody.pb59_custody_active_item WHERE 1 = 0");
        Denied(s, "use_custody_denied", "USE acore_pb59_custody");
    }},
    // R7: a granted but inactive role; the session sees CURRENT_ROLE() = NONE until it activates the role.
    {"inactive_role", [] {
        MySqlSession s(socketPath, Custody, Expected(), account, password);
        auto const role = s.Scalar("SELECT CURRENT_ROLE()");
        Emit("current_role_none", role && *role == "NONE", role ? *role : "error");
        Denied(s, "delete_denied_while_inactive", "DELETE FROM pb59_custody_active_owner WHERE 1 = 0");
        auto const activated = Try(s, "SET ROLE ALL");
        auto const after = s.Scalar("SELECT CURRENT_ROLE()");
        auto const deleteError = Try(s, "DELETE FROM pb59_custody_active_owner WHERE 1 = 0");
        Emit("session_can_self_activate_and_escalate", activated == 0 && deleteError == 0,
            "set_role=" + std::to_string(activated) + " role=" + (after ? *after : "?") +
            " delete=" + std::to_string(deleteError));
    }},
    // R8: the locked collector under the operator account (character tables).
    {"collector", [] {
        MySqlSession s(socketPath, Characters, Expected(), account, password);
        Emit("connected", s.Open(), Errors(s));
        bool const begun = s.Raw("START TRANSACTION");
        ClearanceTransaction transaction{Allocator(), s.Thread(), 1};
        struct Lender
        {
            MySqlSession& session;
            MYSQL* BorrowLockedPrimary(ClearanceTransaction const& t) noexcept
            {
                return session.Handle() && mysql_thread_id(session.Handle()) == t.connection ? session.Handle()
                                                                                            : nullptr;
            }
        } lender{s};
        auto const observation = ReadLockedMySqlInventory(lender, transaction, 500, {});
        auto const error = s.Handle() ? mysql_errno(s.Handle()) : 0;
        Emit("collector_completed", begun && observation.has_value(),
            observation ? std::to_string(observation->rows.links.size()) + " links" : "errno " +
                std::to_string(error));
        (void)s.Raw("ROLLBACK");
    }},
    // R9: privileges revoked while the operator's clearance transaction is open, just before COMMIT.
    {"revoke_mid_transaction", [] {
        bool revoked = false;
        auto const status = Clear({1, 2}, RootB(), [&](MySqlClearanceSession& s) {
            s.beforeStatement = [&](std::string_view sql, std::size_t) {
                if (!revoked && sql == "COMMIT")
                {
                    MySqlSession root(socketPath, Custody, Expected());
                    revoked = root.Raw("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_owner FROM "
                        "'pb59_operator'@'localhost'") && root.Raw("REVOKE DELETE ON "
                        "acore_pb59_custody.pb59_custody_active_item FROM 'pb59_operator'@'localhost'");
                }
            };
        });
        Emit("revoked_before_commit", revoked);
        Emit("commit_still_succeeds_after_revoke", status == ClearanceStatus::ClearedDurably,
            status == ClearanceStatus::ClearedDurably ? "ClearedDurably" : "not cleared");
    }},
};
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, fn] : Cases)
            std::cout << name << "\n";
        return 0;
    }
    if (argc != 5)
        return 64;
    socketPath = argv[1];
    serverVersion = argv[2];
    caseName = argv[3];
    account = argv[4];
    if (char const* secret = std::getenv("PB59_PASSWORD"))
        password = secret;
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || mysql_library_init(0, nullptr, nullptr))
        return 64;
    found->second();
    mysql_library_end();
    return 0;
}
