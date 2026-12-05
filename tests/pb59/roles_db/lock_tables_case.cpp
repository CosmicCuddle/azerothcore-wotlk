// TEST-ONLY: D1-A explicit LOCK TABLES contention on a disposable, socket-only MySQL (CS01 #80 7423123607 D1).
//
// D1-A grants LOCK TABLES on the dedicated custody schema to the designated writer and operator, because MySQL
// requires it (or UPDATE/DELETE) for FOR UPDATE reads. That privilege also lets either account hold an explicit
// table lock that stalls every custody actor. run_lock_tables_d1a.py holds such a lock in another client and runs
// this driver as the blocked side, then releases the lock in one of several ways.
//
// Exact Core code: the custody Writer (AllocateGeneration, InsertForward) and the boot scan. Each case reports its
// status, the server errors and the elapsed time, so the runner can tell a blocked actor from a refused one.
// The password arrives in PB59_PASSWORD and is never printed.
//
// usage: lock_tables_case <socket> <version> <case> <account> <owner>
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
std::string caseName, socketPath, serverVersion, account, password;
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

char const* Name(WriteStatus status)
{
    return status == WriteStatus::InsertedDurably ? "InsertedDurably"
        : status == WriteStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

char const* Name(BootStatus status)
{
    return status == BootStatus::Ready ? "Ready" : status == BootStatus::Unresolved ? "Unresolved" : "Unconfirmed";
}

std::array<std::uint32_t, 3> items{};

std::map<std::string, std::function<void()>> const Cases{
    // The writer allocates a generation and writes one forward root for `owner`.
    {"writer_flow", [] {
        MySqlSession session(socketPath, Custody, Expected(), account, password);
        Emit("connected", session.Open(), Errors(session));
        Writer<MySqlSession> writer(session, Scope());
        auto const generation = writer.AllocateGeneration();
        Emit("allocate_generation", generation.has_value(),
            (generation ? std::to_string(*generation) : std::string("none")) + " errors " + Errors(session));
        if (!generation)
            return;
        for (std::size_t i = 0; i < items.size(); ++i)
            items[i] = owner * 10 + static_cast<std::uint32_t>(i);
        auto reservation = writer.ReserveForwardAttempt();
        auto const result = reservation
            ? writer.InsertForward(std::move(*reservation), {owner, 11, 12, 13, 14, 15, items})
            : WriteResult{};
        Emit("insert_forward", result.status == WriteStatus::InsertedDurably,
            std::string(Name(result.status)) + " errors " + Errors(session));
    }},
    // The boot scan, which every worldserver start runs before updates.
    {"boot", [] {
        MySqlSession boot(socketPath, Custody, Expected(), account, password);
        boot.grantIsolation = GrantIsolation::Accepted;
        auto const status = InspectBeforeUpdates(boot, Scope());
        Emit("boot_scan", status != BootStatus::Unconfirmed, std::string(Name(status)) + " errors " + Errors(boot));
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
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || mysql_library_init(0, nullptr, nullptr))
        return 64;
    found->second();
    mysql_library_end();
    return 0;
}
