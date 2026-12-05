// TEST-ONLY: D3 admission and drain barrier controls on a disposable, socket-only MySQL (CS01 #80 7423123607 D3).
//
// CS01 chose D3 (a) with an enforced administrative admission and drain barrier, not an account lock or a runbook
// promise: disable new operations, drain or terminate affected sessions, confirm transaction outcomes while custody is
// retained, only then revoke or change authority, and reattest fresh sessions before reopening. This driver shows,
// for the exact OperatorClearance on a real connection, what each administrative step does and does not achieve
// while an operator transaction is in flight.
//
// The administrative action runs from the beforeStatement hook, at an exact statement of the operator's
// transaction, through a root session over the socket. The inventory proof is the harness's (inventoryVerified);
// everything else is the exact Core clearance. run_drain_barrier_d3.py seeds the root with the exact Writer
// ("seed") before each case and reads the durable outcome afterwards. Passwords arrive in PB59_PASSWORD.
//
// usage: drain_barrier_case <socket> <version> <case> <account>
#include "PB59CustodyBoot.h"
#include "PB59CustodyClearance.h"
#include "mysql_marker_session.h"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <string>

using namespace PB59::Custody;
using PB59::CustodyDb::CommitFault;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlClearanceSession;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, serverVersion, account, password;
std::string const Custody = "acore_pb59_custody";
std::string const Operator = "'pb59_operator'@'localhost'";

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

std::array<std::uint32_t, 3> const Items{101, 102, 103};
ItemWriteEvidence Root() { return {500, 11, 12, 13, 14, 15, Items}; }

char const* Name(ClearanceStatus status)
{
    return status == ClearanceStatus::ClearedDurably ? "ClearedDurably"
        : status == ClearanceStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

// The administrator: root over the socket, never the operator's own account.
bool Admin(std::string const& sql)
{
    MySqlSession root(socketPath, Custody, Expected());
    return root.Raw(sql);
}

unsigned Try(MySqlSession& session, std::string const& sql)
{
    auto const before = session.Errors().size();
    return session.Raw(sql) ? 0u : (session.Errors().size() > before ? session.Errors().back() : 1u);
}

// The exact OperatorClearance of root (1,1), with `action` run once before the first statement starting with
// `trigger`. Reports the status and the operator session's errors.
ClearanceStatus Clear(std::string const& trigger, std::function<bool(MySqlClearanceSession&)> action,
    CommitFault fault = CommitFault::None)
{
    MySqlClearanceSession session(socketPath, Custody, Expected(), account, password);
    Emit("operator_connected", session.Open(), Errors(session));
    session.commitFault = fault;
    bool done = false;
    session.beforeStatement = [&](std::string_view sql, std::size_t) {
        if (!done && action && sql.starts_with(trigger))
        {
            done = true;
            Emit("administrative_action_" + std::string(trigger.substr(0, trigger.find(' '))), action(session));
        }
    };
    OperatorClearance<MySqlClearanceSession> clearance(session, Scope());
    ClearanceDigest digest{};
    digest.fill(0xAB);
    auto const status = clearance.Clear(ClearanceRequest{Scope(), {1, 1}, Root(), std::nullopt, "operator-1",
        Resolution::VerifiedUnchanged, digest});
    Emit("action_ran", !action || done);
    Emit("status", true, std::string(Name(status)) + " errors " + Errors(session));
    return status;
}

void Expect(ClearanceStatus status, ClearanceStatus want)
{
    Emit(std::string("expected_") + Name(want), status == want, Name(status));
}

std::map<std::string, std::function<void()>> const Cases{
    // The exact Writer writes root (1,1) for owner 500.
    {"seed", [] {
        MySqlSession session(socketPath, Custody, Expected(), account, password);
        Writer<MySqlSession> writer(session, Scope());
        bool ok = writer.AllocateGeneration() == 1u;
        auto reservation = ok ? writer.ReserveForwardAttempt() : std::nullopt;
        ok = reservation && writer.InsertForward(std::move(*reservation), Root()).status ==
            WriteStatus::InsertedDurably;
        Emit("root_written", ok, Errors(session));
    }},
    // Control: no administrative action.
    {"control", [] { Expect(Clear("", {}), ClearanceStatus::ClearedDurably); }},
    // Step 1 alone: an account lock refuses new sessions but does not stop one already in a transaction.
    {"account_lock_mid_transaction", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession&) {
            bool const locked = Admin("ALTER USER " + Operator + " ACCOUNT LOCK");
            MySqlSession fresh(socketPath, Custody, Expected(), account, password);
            Emit("new_session_refused_3118", !fresh.Open() && Errors(fresh) == "3118", Errors(fresh));
            return locked;
        });
        Expect(status, ClearanceStatus::ClearedDurably);
        Admin("ALTER USER " + Operator + " ACCOUNT UNLOCK");
    }},
    // Revoking before the statement that needs the privilege refuses it; custody is retained.
    {"revoke_before_release", [] {
        auto const status = Clear("DELETE", [](MySqlClearanceSession&) {
            return Admin("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_item FROM " + Operator) &&
                Admin("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_owner FROM " + Operator);
        });
        Expect(status, ClearanceStatus::Unconfirmed);
        Admin("GRANT DELETE ON acore_pb59_custody.pb59_custody_active_item TO " + Operator);
        Admin("GRANT DELETE ON acore_pb59_custody.pb59_custody_active_owner TO " + Operator);
    }},
    // Revoking after the last privileged statement does not stop the COMMIT (R9).
    {"revoke_before_commit", [] {
        auto const status = Clear("COMMIT", [](MySqlClearanceSession&) {
            return Admin("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_item FROM " + Operator) &&
                Admin("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_owner FROM " + Operator);
        });
        Expect(status, ClearanceStatus::ClearedDurably);
        Admin("GRANT DELETE ON acore_pb59_custody.pb59_custody_active_item TO " + Operator);
        Admin("GRANT DELETE ON acore_pb59_custody.pb59_custody_active_owner TO " + Operator);
    }},
    // KILL QUERY is not a drain: the session is between statements, so nothing is interrupted.
    {"kill_query_is_not_drain", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession& s) {
            return Admin("KILL QUERY " + std::to_string(s.Thread()));
        });
        Expect(status, ClearanceStatus::ClearedDurably);
    }},
    // Step 2: the administrator terminates the operator's connection mid-transaction. The server rolls back.
    {"drain_kill_mid_transaction", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession& s) {
            return Admin("KILL CONNECTION " + std::to_string(s.Thread()));
        });
        Expect(status, ClearanceStatus::Unconfirmed);
    }},
    // The administrator terminates it just before COMMIT is sent: not durable.
    {"drain_kill_before_commit", [] {
        auto const status = Clear("COMMIT", [](MySqlClearanceSession& s) {
            return Admin("KILL CONNECTION " + std::to_string(s.Thread()));
        });
        Expect(status, ClearanceStatus::Unconfirmed);
    }},
    // The operator's client disconnects mid-transaction.
    {"client_disconnect_mid_transaction", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession& s) {
            s.Abandon();
            return true;
        });
        Expect(status, ClearanceStatus::Unconfirmed);
    }},
    // The COMMIT is applied but its acknowledgement is lost: the operator sees Unconfirmed. Step 3 (confirm the
    // outcome) must read the durable state; the runner shows the root is in fact cleared.
    {"commit_ack_lost", [] {
        Expect(Clear("", {}, CommitFault::AcknowledgementLost), ClearanceStatus::Unconfirmed);
    }},
    // A failed drain: an account without CONNECTION_ADMIN cannot end another account's session, so the operator's
    // transaction continues and commits. The barrier must stop here, not go on to revoke.
    {"failed_drain_other_account", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession& s) {
            char const* secret = std::getenv("PB59_WRITER_PASSWORD");
            MySqlSession writer(socketPath, Custody, Expected(), "pb59_writer", secret ? secret : "");
            auto const error = Try(writer, "KILL CONNECTION " + std::to_string(s.Thread()));
            return error == 1095;    // the attempted drain fails, as this case requires
        });
        Expect(status, ClearanceStatus::ClearedDurably);
    }},
    // The same account can end its own sessions without CONNECTION_ADMIN, so the operator account is not a safe
    // drain authority for itself: a second operator session ends the first.
    {"same_account_can_kill", [] {
        auto const status = Clear("UPDATE", [](MySqlClearanceSession& s) {
            MySqlSession other(socketPath, Custody, Expected(), account, password);
            auto const error = Try(other, "KILL CONNECTION " + std::to_string(s.Thread()));
            Emit("kill_allowed_for_same_account", error == 0, std::to_string(error));
            return error == 0;
        });
        Expect(status, ClearanceStatus::Unconfirmed);
    }},
    // Step 5: after revoke, a fresh session sees the current grants at once; after the grant is restored, it
    // clears.
    {"reattest_fresh_session", [] {
        Admin("REVOKE DELETE ON acore_pb59_custody.pb59_custody_active_owner FROM " + Operator);
        {
            MySqlSession fresh(socketPath, Custody, Expected(), account, password);
            auto const error = Try(fresh, "DELETE FROM pb59_custody_active_owner WHERE 1 = 0");
            Emit("fresh_session_sees_revoke", error == 1142, std::to_string(error));
        }
        Expect(Clear("", {}), ClearanceStatus::Unconfirmed);
        Admin("GRANT DELETE ON acore_pb59_custody.pb59_custody_active_owner TO " + Operator);
        MySqlSession fresh(socketPath, Custody, Expected(), account, password);
        Emit("fresh_session_sees_grant", Try(fresh, "DELETE FROM pb59_custody_active_owner WHERE 1 = 0") == 0);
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
