// TEST-ONLY: a prototype of CS01's D1-A bounded admission on a disposable MySQL (#68 7438496262).
//
// CS01 approved design and isolated testing only: every dedicated custody connection sets and attests
// session-scoped lock_wait_timeout before use, with 2 s as the fixture-only prototype value (no production value is
// chosen). This driver wraps the exact custody Writer and the exact boot scan in BoundedSession, which:
// - sets SESSION lock_wait_timeout and innodb_lock_wait_timeout once after connecting;
// - re-attests both on the same physical connection before each transaction (BeginAttested,
//   BeginReadOnlyAttested), and refuses when they differ.
// Nothing in Core changes; the session is the harness's.
//
// Environment:
//   PB59_PASSWORD  the principal's password (never printed)
//   PB59_BOUND     seconds; "0" leaves the server defaults (the unbounded control)
//   PB59_FAULT     "" | "reset" (COM_RESET_CONNECTION after setting, as a pool reset would) | "mismatch"
//                  (sets 3 s; attestation expects the bound)
// usage: bounded_admission_case <socket> <version> <case> <account> <owner>
#include "PB59CustodyBoot.h"
#include "mysql_marker_session.h"

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <string>

using namespace PB59::Custody;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, serverVersion, account, password, fault;
unsigned bound = 2;
std::uint32_t owner = 500;
std::string const Custody = "acore_pb59_custody";
auto const Start = std::chrono::steady_clock::now();

void Emit(std::string const& check, bool ok, std::string const& detail = {})
{
    auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start);
    std::string clean;
    for (char c : detail)
        clean += (c == '"' || c == '\\') ? ' ' : c;
    std::cout << "{\"case\": \"" << caseName << "\", \"check\": \"" << check << "\", \"ok\": "
              << (ok ? "true" : "false") << ", \"detail\": \"" << clean << "\", \"elapsed_ms\": " << ms.count()
              << "}" << std::endl;
}

Durability Expected() { return {serverVersion, 1}; }

StoreScope Scope()
{
    StoreScope scope{7, 1, {}};
    for (std::size_t i = 0; i < scope.epoch.size(); ++i)
        scope.epoch[i] = static_cast<std::uint8_t>(i + 1);
    return scope;
}

char const* Name(WriteStatus status)
{
    return status == WriteStatus::InsertedDurably ? "InsertedDurably"
        : status == WriteStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

char const* Name(BootStatus status)
{
    return status == BootStatus::Ready ? "Ready" : status == BootStatus::Unresolved ? "Unresolved" : "Unconfirmed";
}

// HARNESS prototype of the bounded custody session.
class BoundedSession final : public MySqlSession
{
public:
    BoundedSession() : MySqlSession(socketPath, Custody, Expected(), account, password)
    {
        if (!Open() || !bound)
            return;
        unsigned const set = fault == "mismatch" ? bound + 1 : bound;
        _configured = Raw("SET SESSION lock_wait_timeout = " + std::to_string(set)) &&
            Raw("SET SESSION innodb_lock_wait_timeout = " + std::to_string(set));
        if (_configured && fault == "reset")
            _configured = mysql_reset_connection(Handle()) == 0;
    }

    std::size_t attestations = 0, refusals = 0;

    [[nodiscard]] bool Attested() noexcept
    {
        if (!bound)
            return true;
        ++attestations;
        auto const values = Scalar("SELECT CONCAT(@@SESSION.lock_wait_timeout, '|', "
            "@@SESSION.innodb_lock_wait_timeout)");
        bool const ok = _configured && values && *values == std::to_string(bound) + "|" + std::to_string(bound);
        refusals += !ok;
        if (!ok)
            Emit("attestation_refused", true, values.value_or("<error>"));
        return ok;
    }

    [[nodiscard]] bool BeginAttested() noexcept { return Attested() && MySqlSession::BeginAttested(); }
    [[nodiscard]] bool BeginReadOnlyAttested() noexcept
    {
        return Attested() && MySqlSession::BeginReadOnlyAttested();
    }

private:
    bool _configured = false;
};

std::string Errors(MySqlSession const& session)
{
    std::string out;
    for (auto e : session.Errors())
        out += (out.empty() ? "" : ",") + std::to_string(e);
    return out.empty() ? "none" : out;
}

std::array<std::uint32_t, 3> Items()
{
    std::array<std::uint32_t, 3> items{};
    for (std::size_t i = 0; i < items.size(); ++i)
        items[i] = owner * 10 + static_cast<std::uint32_t>(i);
    return items;
}

void WriterFlow(BoundedSession& session)
{
    Writer<BoundedSession> writer(session, Scope());
    auto const generation = writer.AllocateGeneration();
    Emit("allocate_generation", generation.has_value(),
        (generation ? std::to_string(*generation) : std::string("none")) + " errors " + Errors(session));
    if (!generation)
        return;
    auto reservation = writer.ReserveForwardAttempt();
    auto const items = Items();     // ItemWriteEvidence views its items, so they must outlive it
    ItemWriteEvidence const evidence{owner, 11, 12, 13, 14, 15, items};
    auto const result = reservation ? writer.InsertForward(std::move(*reservation), evidence) : WriteResult{};
    Emit("insert_forward", result.status == WriteStatus::InsertedDurably,
        std::string(Name(result.status)) + " errors " + Errors(session));
}

BootStatus Boot(BoundedSession& session)
{
    session.grantIsolation = GrantIsolation::Accepted;
    return InspectBeforeUpdates(session, Scope());
}

std::map<std::string, std::function<void()>> const Cases{
    {"writer_flow", [] {
        BoundedSession session;
        Emit("connected", session.Open(), Errors(session));
        WriterFlow(session);
        Emit("attestations", true, std::to_string(session.attestations) + " refused " +
            std::to_string(session.refusals));
    }},
    {"boot", [] {
        BoundedSession session;
        auto const status = Boot(session);
        Emit("boot_scan", status != BootStatus::Unconfirmed, std::string(Name(status)) + " errors " + Errors(session));
        Emit("attestations", true, std::to_string(session.attestations) + " refused " +
            std::to_string(session.refusals));
    }},
    // One pooled connection reused for two boot scans; the runner checks the bound survives a COMMIT, and that a
    // COM_RESET_CONNECTION between uses (a pool reset) makes the next attestation refuse.
    {"reused_connection", [] {
        BoundedSession session;
        auto const first = Boot(session);
        Emit("first_use", first != BootStatus::Unconfirmed, Name(first));
        if (fault == "reuse_reset")
            Emit("pool_reset", mysql_reset_connection(session.Handle()) == 0);
        auto const second = Boot(session);
        Emit("second_use", second != BootStatus::Unconfirmed, std::string(Name(second)) + " errors " +
            Errors(session));
        Emit("attestations", true, std::to_string(session.attestations) + " refused " +
            std::to_string(session.refusals));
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
    if (argc != 6)
        return 64;
    socketPath = argv[1];
    serverVersion = argv[2];
    caseName = argv[3];
    account = argv[4];
    owner = static_cast<std::uint32_t>(std::stoul(argv[5]));
    if (char const* secret = std::getenv("PB59_PASSWORD"))
        password = secret;
    if (char const* value = std::getenv("PB59_BOUND"))
        bound = static_cast<unsigned>(std::stoul(value));
    if (char const* value = std::getenv("PB59_FAULT"))
        fault = value;
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || mysql_library_init(0, nullptr, nullptr))
        return 64;
    found->second();
    mysql_library_end();
    return 0;
}
