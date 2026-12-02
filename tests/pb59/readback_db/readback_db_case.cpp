// TEST-ONLY: runs Core's exact ExecuteSnapshotReadback (PB59SnapshotReadback.h and everything it includes) through
// the real libmysqlclient against a disposable, socket-only MySQL server. Built and driven only by
// run_readback_db_acceptance.py.
//
// usage: readback_db_case <socket> <database> <same|wrong> <item counter>...
// Prints one JSON object: {"result": null} when the executor refuses, otherwise the decoded row counts and, per
// instance, the facts the runner checks.
#include "PB59ReadbackConnectionSetup.h"
#include "PB59SnapshotReadback.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    using namespace PB59::Recovery::ReadbackWire;
    if (argc < 5)
        return 64;
    std::string const socket = argv[1];
    std::string const database = argv[2];
    std::string const threadMode = argv[3];
    std::vector<std::uint64_t> items;
    for (int i = 4; i < argc; ++i)
        items.push_back((std::uint64_t(0x4000) << 48) | std::stoull(argv[i]));
    if (mysql_library_init(0, nullptr, nullptr))
        return 2;
    OwnedReadbackConnection connection = PrepareLocalReadbackConnection(10);
    if (!connection || !mysql_real_connect(connection.get(), nullptr, "root", nullptr, database.c_str(), 0,
            socket.c_str(), 0))
    {
        std::cout << "{\"connect\": false}" << std::endl;
        return 3;
    }
    unsigned long thread = mysql_thread_id(connection.get());
    if (threadMode == "wrong")
        thread += 1;
    auto const rows = ExecuteSnapshotReadback(std::move(connection), thread, items);
    if (!rows)
    {
        std::cout << "{\"result\": null}" << std::endl;
        mysql_library_end();
        return 0;
    }
    std::cout << "{\"links\": " << rows->links.size() << ", \"instances\": " << rows->instances.size()
              << ", \"gifts\": " << rows->gifts.size() << ", \"facts\": [";
    bool first = true;
    for (auto const& instance : rows->instances)
    {
        std::cout << (first ? "" : ", ") << "{\"guid\": " << instance.guid << ", \"owner\": " << instance.owner
                  << ", \"entry_null\": " << (instance.entry ? "false" : "true")
                  << ", \"charges_null\": " << (instance.charges ? "false" : "true")
                  << ", \"flags_null\": " << (instance.flags ? "false" : "true")
                  << ", \"text_null\": " << (instance.text ? "false" : "true")
                  << ", \"text_bytes\": " << (instance.text ? instance.text->size() : 0) << "}";
        first = false;
    }
    std::cout << "], \"link_owners\": [";
    first = true;
    for (auto const& link : rows->links)
    {
        std::cout << (first ? "" : ", ") << link.owner;
        first = false;
    }
    std::cout << "]}" << std::endl;
    mysql_library_end();
    return 0;
}
