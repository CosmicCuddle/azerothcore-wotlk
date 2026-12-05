// TEST-ONLY: CS01's D3 drain protocol, as isolated fixture controls on a disposable MySQL (#68 7438496262).
//
// CS01 requires:
// - externally fenced new admissions and reconnects, and an independent administrator authority, before draining;
//   an account lock, a revoke or KILL QUERY alone is not enough;
// - the target principal, account host and connection identity verified immediately before any termination;
//   unrelated, world and administrator sessions protected;
// - staying closed if enumeration, termination or attestation fails or a new session appears;
// - reconciling the exact durable root, audit and key state, not just cleared_at, and holding anything ambiguous;
// - never treating a disconnected session as a rollback or an automatic release;
// - a fresh grant attestation under a closed application gate before reopening; no shared or global grant or
//   timeout change.
//
// This file holds a HARNESS prototype of that protocol (Fence, Drain, Reconcile, Reopen, Admit) and runs it against
// the exact Core OperatorClearance on a real connection. The fence is ACCOUNT LOCK (refuses new sessions and
// reconnects) plus a durable application gate row (pb59_test_gate) that admission reads. The administrator is root
// over the socket. Nothing here is a Core implementation or a live runbook.
//
// usage: drain_protocol_case <socket> <version> <case> <account>
#include "PB59CustodyBoot.h"
#include "PB59CustodyClearance.h"
#include "mysql_marker_session.h"

#include <cstdlib>
#include <unistd.h>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace PB59::Custody;
using PB59::CustodyDb::CommitFault;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlClearanceSession;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, serverVersion, account, password;
std::string const Custody = "acore_pb59_custody";
std::string const Principal = "pb59_operator", Host = "localhost";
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

unsigned Try(MySqlSession& session, std::string const& sql)
{
    auto const before = session.Errors().size();
    return session.Raw(sql) ? 0u : (session.Errors().size() > before ? session.Errors().back() : 1u);
}

// The independent administrator: root over the socket, never the operator's own account.
MySqlSession& Admin()
{
    static MySqlSession root(socketPath, Custody, Expected());
    return root;
}

bool AdminSql(std::string const& sql) { return Admin().Raw(sql); }

std::string AdminScalar(std::string const& sql) { return Admin().Scalar(sql).value_or("<null>"); }

// ---- the HARNESS protocol ----------------------------------------------------------------------------------------

struct Session
{
    unsigned long id;
    std::string user, host;
};

// Every session of the target principal, idle or not.
std::optional<std::vector<Session>> Enumerate()
{
    auto const rows = Admin().Scalar("SELECT COALESCE(GROUP_CONCAT(CONCAT(ID, ' ', USER, ' ', HOST) ORDER BY ID "
        "SEPARATOR ';'), '') FROM information_schema.PROCESSLIST WHERE USER = '" + Principal + "'");
    if (!rows)
        return std::nullopt;
    std::vector<Session> sessions;
    std::stringstream all(*rows);
    std::string row;
    while (std::getline(all, row, ';'))
    {
        std::stringstream fields(row);
        Session s;
        if (!(fields >> s.id >> s.user >> s.host))
            return std::nullopt;
        sessions.push_back(s);
    }
    return sessions;
}

bool GateOpen() { return AdminScalar("SELECT open FROM pb59_test_gate WHERE id = 1") == "1"; }

// Admission: the application gate must be open (read durably) before any operator work starts.
bool Admit() { return GateOpen(); }

bool Fence()
{
    return AdminSql("UPDATE pb59_test_gate SET open = 0 WHERE id = 1") && AdminSql("ALTER USER " + Operator +
        " ACCOUNT LOCK") && !GateOpen();
}

struct DrainOptions
{
    bool fence = true;
    std::function<void(std::vector<Session> const&)> afterEnumeration;
    std::string killer = "root", killerPassword;
};

struct DrainResult
{
    bool ok = false;
    std::string reason;
    unsigned killed = 0, gone = 0;
};

DrainResult Drain(DrainOptions const& options)
{
    DrainResult result;
    if (options.fence && !Fence())
        return {false, "fence failed", 0, 0};
    auto const sessions = Enumerate();
    if (!sessions)
        return {false, "enumeration failed", 0, 0};
    if (options.afterEnumeration)
        options.afterEnumeration(*sessions);
    MySqlSession killer(socketPath, Custody, Expected(), options.killer, options.killerPassword);
    for (auto const& s : *sessions)
    {
        // Verify the exact principal, host and connection immediately before terminating it.
        auto const now = AdminScalar("SELECT CONCAT(USER, ' ', HOST) FROM information_schema.PROCESSLIST WHERE ID = " +
            std::to_string(s.id));
        if (now == "<null>")
        {
            ++result.gone;
            continue;
        }
        if (now != Principal + " " + Host || s.user != Principal || s.host != Host)
            return {false, "identity changed for " + std::to_string(s.id), result.killed, result.gone};
        unsigned const error = Try(killer, "KILL CONNECTION " + std::to_string(s.id));
        if (error == 1094)          // ended between the check and the kill
            ++result.gone;
        else if (error)
            return {false, "termination failed " + std::to_string(error), result.killed, result.gone};
        else
            ++result.killed;
    }
    auto const after = Enumerate();
    if (!after || !after->empty())
        return {false, "sessions remain or appeared: " + std::to_string(after ? after->size() : 0), result.killed,
            result.gone};
    result.ok = true;
    return result;
}

// The exact durable root, audit and key state.
std::string Reconcile()
{
    auto const state = AdminScalar("SELECT CONCAT_WS('|', a.cleared_at IS NOT NULL, COALESCE(a.resolved_by, '-'), "
        "COALESCE(a.resolution_code, '-'), COALESCE(HEX(a.evidence_digest), '-'), (SELECT COUNT(*) FROM "
        "pb59_custody_active_owner WHERE owner_guid = 500), (SELECT COUNT(*) FROM pb59_custody_active_item)) FROM "
        "pb59_custody_attempt a WHERE a.generation = 1 AND a.ordinal = 1");
    if (state == "0|-|-|-|1|3")
        return "retained";
    std::string digest;
    for (int i = 0; i < 32; ++i)
        digest += "AB";
    if (state == "1|operator-1|1|" + digest + "|0|0")
        return "cleared";
    return "ambiguous:" + state;
}

// Fresh grant attestation under the closed application gate, then reopen. Anything unexpected re-locks and stays
// closed.
bool Reopen(std::string const& expectedGrants, std::string* why = nullptr)
{
    if (why)
        why->clear();
    auto fail = [&](std::string reason) {
        if (why)
            *why = reason;
        (void)AdminSql("ALTER USER " + Operator + " ACCOUNT LOCK");
        return false;
    };
    if (GateOpen())
        return fail("gate not closed");
    auto const sessions = Enumerate();
    if (!sessions || !sessions->empty())
        return fail("operator sessions present");
    if (Reconcile().starts_with("ambiguous"))
        return fail("ambiguous durable state");
    if (!AdminSql("ALTER USER " + Operator + " ACCOUNT UNLOCK"))
        return fail("unlock failed");
    MySqlSession fresh(socketPath, Custody, Expected(), account, password);
    auto const grants = fresh.Scalar("SELECT 1") ? AdminScalar("SELECT GROUP_CONCAT(PRIVILEGE_TYPE, '@', "
        "TABLE_NAME ORDER BY TABLE_NAME, PRIVILEGE_TYPE) FROM information_schema.TABLE_PRIVILEGES WHERE GRANTEE = "
        "\"'pb59_operator'@'localhost'\"") + "#" + AdminScalar("SELECT GROUP_CONCAT(PRIVILEGE_TYPE ORDER BY "
        "PRIVILEGE_TYPE) FROM information_schema.SCHEMA_PRIVILEGES WHERE GRANTEE = \"'pb59_operator'@'localhost'\"") +
        "#" + AdminScalar("SELECT COUNT(*) FROM information_schema.USER_PRIVILEGES WHERE GRANTEE = "
        "\"'pb59_operator'@'localhost'\" AND PRIVILEGE_TYPE <> 'USAGE'") : std::string("<no session>");
    fresh.Abandon();
    if (grants != expectedGrants)
        return fail("grant attestation mismatch");
    auto const stray = Enumerate();
    if (!stray || !stray->empty())
        return fail("session appeared during attestation");
    return AdminSql("UPDATE pb59_test_gate SET open = 1 WHERE id = 1") && GateOpen();
}

std::string GrantSnapshot()
{
    return AdminScalar("SELECT GROUP_CONCAT(PRIVILEGE_TYPE, '@', TABLE_NAME ORDER BY TABLE_NAME, PRIVILEGE_TYPE) FROM "
        "information_schema.TABLE_PRIVILEGES WHERE GRANTEE = \"'pb59_operator'@'localhost'\"") + "#" +
        AdminScalar("SELECT GROUP_CONCAT(PRIVILEGE_TYPE ORDER BY PRIVILEGE_TYPE) FROM "
        "information_schema.SCHEMA_PRIVILEGES WHERE GRANTEE = \"'pb59_operator'@'localhost'\"") + "#" +
        AdminScalar("SELECT COUNT(*) FROM information_schema.USER_PRIVILEGES WHERE GRANTEE = "
        "\"'pb59_operator'@'localhost'\" AND PRIVILEGE_TYPE <> 'USAGE'");
}

// ---- the exact clearance under test --------------------------------------------------------------------------------

ClearanceStatus Clear(std::string const& trigger, std::function<void(MySqlClearanceSession&)> action,
    CommitFault fault = CommitFault::None)
{
    MySqlClearanceSession session(socketPath, Custody, Expected(), account, password);
    Emit("operator_connected", session.Open(), Errors(session));
    session.commitFault = fault;
    bool done = false;
    session.beforeStatement = [&](std::string_view sql, std::size_t) {
        // With a lost acknowledgement the action runs only after the operator has seen its result.
        if (!done && action && fault == CommitFault::None && sql.starts_with(trigger))
        {
            done = true;
            action(session);
        }
    };
    OperatorClearance<MySqlClearanceSession> clearance(session, Scope());
    ClearanceDigest digest{};
    digest.fill(0xAB);
    auto const status = clearance.Clear(ClearanceRequest{Scope(), {1, 1}, Root(), std::nullopt, "operator-1",
        Resolution::VerifiedUnchanged, digest});
    if (fault == CommitFault::AcknowledgementLost && action)
    {
        action(session);     // the drain runs after the operator saw Unconfirmed
        done = true;
    }
    Emit("action_ran", !action || done);
    Emit("operator_status", true, std::string(Name(status)) + " errors " + Errors(session));
    return status;
}

void Report(DrainResult const& r, bool wantOk)
{
    Emit(wantOk ? "drain_ok" : "drain_failed_stays_closed", r.ok == wantOk,
        r.reason + " killed " + std::to_string(r.killed) + " gone " + std::to_string(r.gone));
    if (!wantOk)
        Emit("gate_still_closed", !GateOpen());
}

void Expect(std::string const& name, bool ok, std::string const& detail = {}) { Emit(name, ok, detail); }

// Unrelated sessions that a drain must leave alone.
struct Bystanders
{
    MySqlSession world, writer, admin;
    Bystanders()
        : world(socketPath, "acore_characters", Expected(), "acore_world", std::getenv("PB59_WORLD_PASSWORD")),
          writer(socketPath, Custody, Expected(), "pb59_writer", std::getenv("PB59_WRITER_PASSWORD")),
          admin(socketPath, Custody, Expected()) {}
    void Verify()
    {
        Expect("world_session_untouched", world.Scalar("SELECT 1") == std::optional<std::string>("1"), Errors(world));
        Expect("writer_session_untouched", writer.Scalar("SELECT 1") == std::optional<std::string>("1"),
            Errors(writer));
        Expect("admin_session_untouched", admin.Scalar("SELECT 1") == std::optional<std::string>("1"), Errors(admin));
    }
};

std::map<std::string, std::function<void()>> const Cases{
    {"seed", [] {
        MySqlSession session(socketPath, Custody, Expected(), account, password);
        Writer<MySqlSession> writer(session, Scope());
        bool ok = writer.AllocateGeneration() == 1u;
        auto reservation = ok ? writer.ReserveForwardAttempt() : std::nullopt;
        ok = reservation && writer.InsertForward(std::move(*reservation), Root()).status ==
            WriteStatus::InsertedDurably;
        Emit("root_written", ok, Errors(session));
    }},
    // The full protocol against an in-flight clearance; bystanders survive; reopen after attestation; then a fresh
    // admitted clearance completes.
    {"protocol_drains_in_flight", [] {
        auto const baseline = GrantSnapshot();
        Bystanders bystanders;
        DrainResult r;
        auto const status = Clear("UPDATE", [&](MySqlClearanceSession&) { r = Drain({}); });
        Report(r, true);
        Expect("in_flight_session_killed", r.killed == 1, std::to_string(r.killed));
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        bystanders.Verify();
        auto const state = Reconcile();
        Expect("reconciled_retained", state == "retained", state);
        MySqlSession refused(socketPath, Custody, Expected(), account, password);
        Expect("new_session_refused_while_fenced", !refused.Open() && Errors(refused) == "3118", Errors(refused));
        Expect("admission_refused_while_closed", !Admit());
        std::string why;
        Expect("reopened_after_attestation", Reopen(baseline, &why), why);
        Expect("admitted_after_reopen", Admit());
        auto const again = Clear("", {});
        Expect("fresh_clearance_completes", again == ClearanceStatus::ClearedDurably, Name(again));
        Expect("reconciled_cleared", Reconcile() == "cleared", Reconcile());
    }},
    // The operator tries to reconnect between enumeration and termination; the fence refuses it.
    {"reconnect_between_enumeration_and_kill_fenced", [] {
        DrainResult r;
        std::unique_ptr<MySqlSession> reconnect;
        auto const status = Clear("UPDATE", [&](MySqlClearanceSession&) {
            DrainOptions options;
            options.afterEnumeration = [&](std::vector<Session> const&) {
                reconnect = std::make_unique<MySqlSession>(socketPath, Custody, Expected(), account, password);
            };
            r = Drain(options);
        });
        Expect("reconnect_refused_3118", reconnect && !reconnect->Open() && Errors(*reconnect) == "3118",
            reconnect ? Errors(*reconnect) : "none");
        Report(r, true);
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
    }},
    // Without the fence first, the reconnect succeeds under a new connection id. The post-drain enumeration finds it
    // and the protocol stays closed.
    {"reconnect_unfenced_detected", [] {
        DrainResult r;
        std::unique_ptr<MySqlSession> reconnect;
        auto const status = Clear("UPDATE", [&](MySqlClearanceSession&) {
            DrainOptions options;
            options.fence = false;
            (void)AdminSql("UPDATE pb59_test_gate SET open = 0 WHERE id = 1");
            options.afterEnumeration = [&](std::vector<Session> const&) {
                reconnect = std::make_unique<MySqlSession>(socketPath, Custody, Expected(), account, password);
            };
            r = Drain(options);
        });
        Expect("reconnect_succeeded_unfenced", reconnect && reconnect->Open(), reconnect ? Errors(*reconnect) : "");
        Report(r, false);
        Expect("old_session_killed_new_one_found", r.killed == 1, std::to_string(r.killed));
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
    }},
    // The target ends on its own between enumeration and the identity check: no termination is sent for it.
    {"target_gone_before_kill", [] {
        DrainResult r;
        auto const status = Clear("UPDATE", [&](MySqlClearanceSession& s) {
            DrainOptions options;
            options.afterEnumeration = [&](std::vector<Session> const&) {
                auto const id = std::to_string(s.Thread());
                s.Abandon();
                // Wait until the server has finished ending it, so the identity check sees it gone.
                std::string const probe = "SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " + id;
                for (int i = 0; i < 200 && AdminScalar(probe) != "0"; ++i)
                    usleep(10000);
            };
            r = Drain(options);
        });
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        Report(r, true);
        Expect("nothing_killed_one_gone", r.killed == 0 && r.gone == 1,
            std::to_string(r.killed) + "/" + std::to_string(r.gone));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
    }},
    // A drain authority without CONNECTION_ADMIN can't terminate: the drain fails and the gate stays closed. The
    // in-flight clearance then commits; reconciliation shows exactly that, and nothing reopens.
    {"failed_drain_stays_closed", [] {
        DrainResult r;
        auto const status = Clear("UPDATE", [&](MySqlClearanceSession&) {
            DrainOptions options;
            options.killer = "pb59_writer";
            if (char const* secret = std::getenv("PB59_WRITER_PASSWORD"))
                options.killerPassword = secret;
            r = Drain(options);
        });
        Report(r, false);
        Expect("operator_committed_meanwhile", status == ClearanceStatus::ClearedDurably, Name(status));
        Expect("reconciled_cleared_exactly", Reconcile() == "cleared", Reconcile());
        Expect("account_still_locked", AdminScalar("SELECT account_locked FROM mysql.user WHERE user = '" +
            Principal + "'") == "Y");
    }},
    // In flight at COMMIT: terminated before the COMMIT reaches the server; not applied.
    {"in_flight_commit_not_applied", [] {
        DrainResult r;
        auto const status = Clear("COMMIT", [&](MySqlClearanceSession&) { r = Drain({}); });
        Report(r, true);
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
    }},
    // The COMMIT applied but its acknowledgement was lost; then the drain terminates the session. A disconnected
    // session is not a rollback: reconciliation must find the clearance durable.
    {"in_flight_commit_applied_ack_lost", [] {
        DrainResult r;
        auto const status = Clear("", [&](MySqlClearanceSession&) { r = Drain({}); },
            CommitFault::AcknowledgementLost);
        Expect("operator_unconfirmed", status == ClearanceStatus::Unconfirmed, Name(status));
        Report(r, true);
        Expect("reconciled_cleared_exactly", Reconcile() == "cleared", Reconcile());
    }},
    // An ambiguous durable state (one original key released, the root and owner still held) is held: reopen refuses
    // and re-locks.
    {"ambiguous_state_held", [] {
        auto const baseline = GrantSnapshot();
        Report(Drain({}), true);
        Expect("tampered", AdminSql("DELETE FROM pb59_custody_active_item WHERE item_guid = 101"));
        auto const state = Reconcile();
        Expect("reconciled_ambiguous", state.starts_with("ambiguous"), state);
        std::string why;
        Expect("reopen_refused", !Reopen(baseline, &why), why);
        Expect("gate_still_closed", !GateOpen());
        Expect("account_relocked", AdminScalar("SELECT account_locked FROM mysql.user WHERE user = '" + Principal +
            "'") == "Y");
    }},
    // A pooled, idle operator connection opened before the fence. An account lock doesn't affect it; the drain
    // enumerates idle sessions too, terminates it, and its next use fails.
    {"stale_pool_lease", [] {
        MySqlSession pooled(socketPath, Custody, Expected(), account, password);
        Expect("pooled_open", pooled.Open(), Errors(pooled));
        Expect("fenced", Fence());
        Expect("lock_does_not_stop_pooled_lease", pooled.Scalar("SELECT COUNT(*) FROM pb59_custody_attempt") ==
            std::optional<std::string>("1"), Errors(pooled));
        auto const r = Drain({});
        Report(r, true);
        Expect("pooled_lease_killed", r.killed == 1, std::to_string(r.killed));
        unsigned const error = Try(pooled, "SELECT 1");
        Expect("pooled_lease_unusable", error == 2013 || error == 2006, std::to_string(error));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
    }},
    // While closed: concurrent admission attempts are refused, both by the fence and by the application gate. The
    // gate stays closed even during the unlocked attestation window, until attestation succeeds.
    {"concurrent_admissions_while_closed", [] {
        auto const baseline = GrantSnapshot();
        Report(Drain({}), true);
        MySqlSession a(socketPath, Custody, Expected(), account, password);
        MySqlSession b(socketPath, Custody, Expected(), account, password);
        Expect("both_new_sessions_refused_3118", !a.Open() && !b.Open() && Errors(a) == "3118" && Errors(b) == "3118",
            Errors(a) + "/" + Errors(b));
        Expect("admission_refused", !Admit());
        Expect("unlocked_for_attestation", AdminSql("ALTER USER " + Operator + " ACCOUNT UNLOCK"));
        Expect("admission_still_refused_by_gate", !Admit());
        Expect("relock", AdminSql("ALTER USER " + Operator + " ACCOUNT LOCK"));
        std::string why;
        Expect("reopen_after_attestation", Reopen(baseline, &why), why);
        Expect("admitted", Admit());
    }},
    // A grant changed while closed: attestation fails, the account is re-locked and the gate stays closed. Once the
    // grant is restored, attestation passes.
    {"attestation_mismatch_stays_closed", [] {
        auto const baseline = GrantSnapshot();
        Report(Drain({}), true);
        Expect("extra_grant", AdminSql("GRANT UPDATE ON acore_pb59_custody.pb59_custody_store TO " + Operator));
        std::string why;
        Expect("reopen_refused", !Reopen(baseline, &why), why);
        Expect("gate_still_closed", !GateOpen());
        Expect("account_relocked", AdminScalar("SELECT account_locked FROM mysql.user WHERE user = '" + Principal +
            "'") == "Y");
        Expect("grant_restored", AdminSql("REVOKE UPDATE ON acore_pb59_custody.pb59_custody_store FROM " + Operator));
        Expect("reopen_after_restore", Reopen(baseline, &why), why);
    }},
    // Restart while the gate is closed: "restart_closed" closes and drains, the runner restarts mysqld, then
    // "restart_after" (a new process on the restarted server) finds the gate and fence still closed.
    {"restart_closed", [] {
        Emit("baseline_grants", true, GrantSnapshot());
        Report(Drain({}), true);
    }},
    {"restart_after", [] {
        Expect("gate_closed_after_restart", !GateOpen());
        Expect("admission_refused_after_restart", !Admit());
        MySqlSession refused(socketPath, Custody, Expected(), account, password);
        Expect("fence_survives_restart_3118", !refused.Open() && Errors(refused) == "3118", Errors(refused));
        Expect("reconciled_retained", Reconcile() == "retained", Reconcile());
        char const* baseline = std::getenv("PB59_BASELINE_GRANTS");
        std::string why;
        Expect("reopen_after_attestation", baseline && Reopen(baseline, &why), why);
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
