// TEST-ONLY: runs Core's exact ReadLockedMySqlInventory (PB59MySqlWholeInventoryCollector.h and
// PB59WholeInventoryCollector.h, unchanged) through the real libmysqlclient against a disposable, socket-only MySQL
// server. Built and driven only by run_collector_db_acceptance.py.
//
// usage: collector_db_case <socket> <database> <isolation> <same|wrong> <owner> [key...]
// Opens one connection, starts the operator transaction at the given isolation level, runs the collector, then
// (before rolling back) counts this transaction's InnoDB record locks per table from performance_schema.data_locks.
// Prints one JSON object.
#include "PB59MySqlWholeInventoryCollector.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace
{
struct HarnessSession
{
    MYSQL* connection = nullptr;

    // HARNESS ONLY: no writer-exclusion witness or schema attestation, just the exact connection token.
    MYSQL* BorrowLockedPrimary(PB59::Custody::ClearanceTransaction const& transaction) noexcept
    {
        return connection && mysql_thread_id(connection) == transaction.connection ? connection : nullptr;
    }
};

bool Simple(MYSQL* connection, std::string const& sql)
{
    if (mysql_real_query(connection, sql.data(), sql.size()))
        return false;
    if (MYSQL_RES* result = mysql_store_result(connection))
        mysql_free_result(result);
    return mysql_errno(connection) == 0;
}

std::string Escape(std::string_view text)
{
    std::string out;
    for (char c : text)
        out += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
    return out;
}
}

int main(int argc, char** argv)
{
    if (argc < 6)
        return 64;
    std::string const socket = argv[1], database = argv[2], isolation = argv[3], mode = argv[4];
    std::uint32_t const owner = static_cast<std::uint32_t>(std::stoul(argv[5]));
    std::vector<std::uint32_t> keys;
    for (int i = 6; i < argc; ++i)
        keys.push_back(static_cast<std::uint32_t>(std::stoul(argv[i])));

    if (mysql_library_init(0, nullptr, nullptr))
        return 2;
    MYSQL* connection = mysql_init(nullptr);
    bool reconnect = false;
    unsigned int protocol = MYSQL_PROTOCOL_SOCKET;
    mysql_options(connection, MYSQL_OPT_RECONNECT, &reconnect);
    mysql_options(connection, MYSQL_OPT_PROTOCOL, &protocol);
    mysql_options(connection, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    if (!mysql_real_connect(connection, nullptr, "root", nullptr, database.c_str(), 0, socket.c_str(), 0))
    {
        std::cout << "{\"connect\": false}" << std::endl;
        return 3;
    }
    if (!Simple(connection, "SET TRANSACTION ISOLATION LEVEL " + isolation) || !Simple(connection, "START TRANSACTION"))
    {
        std::cout << "{\"begin\": false}" << std::endl;
        return 4;
    }

    PB59::Custody::ClearanceTransaction transaction;
    transaction.allocator.fill(0x5A);
    transaction.connection = mysql_thread_id(connection) + (mode == "wrong" ? 1 : 0);
    transaction.serial = 1;
    HarnessSession session{connection};

    auto const started = std::chrono::steady_clock::now();
    auto const observation = PB59::Custody::ReadLockedMySqlInventory(session, transaction, owner, keys);
    auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    unsigned int const error = mysql_errno(connection);

    // "hold": keep the operator transaction open after the scan, so the runner can try concurrent writes against the
    // locks the collector took. The runner sends one line to release.
    if (mode == "hold")
    {
        std::cout << "HOLD " << (observation ? "ok" : "refused") << std::endl;
        std::string line;
        std::getline(std::cin, line);
    }

    // Lock footprint of this transaction, while it is still open.
    std::map<std::string, unsigned long> locks, modes;
    {
        std::string const sql = "SELECT OBJECT_NAME, LOCK_MODE, COUNT(*) FROM performance_schema.data_locks WHERE "
            "THREAD_ID = PS_CURRENT_THREAD_ID() AND LOCK_TYPE = 'RECORD' GROUP BY OBJECT_NAME, LOCK_MODE";
        if (!mysql_real_query(connection, sql.data(), sql.size()))
            if (MYSQL_RES* result = mysql_store_result(connection))
            {
                while (MYSQL_ROW row = mysql_fetch_row(result))
                {
                    locks[row[0]] += std::stoul(row[2]);
                    modes[std::string(row[0]) + "/" + row[1]] = std::stoul(row[2]);
                }
                mysql_free_result(result);
            }
    }
    bool const rolledBack = Simple(connection, "ROLLBACK");

    std::cout << "{\"ms\": " << elapsed << ", \"error\": " << error << ", \"rolled_back\": "
              << (rolledBack ? "true" : "false") << ", \"locks\": {";
    bool first = true;
    for (auto const& [table, count] : locks)
    {
        std::cout << (first ? "" : ", ") << "\"" << Escape(table) << "\": " << count;
        first = false;
    }
    std::cout << "}, \"lock_modes\": {";
    first = true;
    for (auto const& [mode, count] : modes)
    {
        std::cout << (first ? "" : ", ") << "\"" << Escape(mode) << "\": " << count;
        first = false;
    }
    std::cout << "}, ";
    if (!observation)
        std::cout << "\"result\": null}" << std::endl;
    else
    {
        std::cout << "\"links\": [";
        first = true;
        for (auto const& link : observation->rows.links)
        {
            std::cout << (first ? "" : ", ") << "[" << link.owner << ", " << link.bag << ", " << unsigned(link.slot)
                      << ", " << link.item << "]";
            first = false;
        }
        std::cout << "], \"instances\": [";
        first = true;
        for (auto const& instance : observation->rows.instances)
        {
            std::cout << (first ? "" : ", ") << "[" << instance.guid << ", " << instance.owner << "]";
            first = false;
        }
        std::cout << "], \"gifts\": " << observation->rows.gifts.size() << ", \"references\": [";
        first = true;
        for (auto reference : observation->externalReferences)
        {
            std::cout << (first ? "" : ", ") << reference;
            first = false;
        }
        std::cout << "]}" << std::endl;
    }
    mysql_close(connection);
    mysql_library_end();
    return 0;
}
