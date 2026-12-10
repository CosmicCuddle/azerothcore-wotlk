// TEST-ONLY: a test owner around CS01's unchanged PB59::Custody::PreparedCallScalarStorage (Core #267 e149b3c8,
// header blob b78c41fc), driven against a real MySQL 8.0.46 with the real libmysqlclient.
//
// usage: pcs_client <socket> <user>      password: environment variable PB59_PCS_PASSWORD
//
// One command per line on stdin (fields separated by a tab), one JSON line per command on stdout:
//   connect
//   query <sql>              setup statement on the owner's connection (drained)
//   meta <sql>               on a separate probe connection: prepare, execute, report the first result's metadata
//   read <sql> <id>          prepare + execute <sql>, then storage.Read(connection, statement, id); <id> is exact or
//                            wrong. The storage lives alone in its own mmap'd pages.
//   execute_again            mysql_stmt_execute on the same statement again (reuse case)
//   read_again               a second Read on the same storage (single use)
//   protect | unprotect      mprotect the storage pages to PROT_NONE / back to read-write
//   fetch_extra              control: one more mysql_stmt_fetch into the bound buffer
//   commit                   COMMIT on the owner's connection
//   close_stmt | close_conn  mysql_stmt_close / mysql_close
// A SIGSEGV (an access to protected storage) prints {"step":"segv"} and exits with status 3.
#include "PB59PreparedCallScalar.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace
{
    using Storage = PB59::Custody::PreparedCallScalarStorage;

    void OnSegv(int)
    {
        char const line[] = "{\"step\":\"segv\"}\n";
        [[maybe_unused]] auto written = write(STDOUT_FILENO, line, sizeof(line) - 1);
        _exit(3);
    }

    std::string Quote(std::string const& in)
    {
        std::string out = "\"";
        for (unsigned char c : in)
        {
            if (c == '"' || c == '\\')
            {
                out += '\\';
                out += static_cast<char>(c);
            }
            else if (c < 0x20)
            {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                out += buffer;
            }
            else
                out += static_cast<char>(c);
        }
        return out + "\"";
    }

    class Owner
    {
    public:
        Owner(char const* socket, char const* user, char const* password)
            : _socket(socket), _user(user), _password(password)
        {
            long const page = sysconf(_SC_PAGESIZE);
            _size = ((sizeof(Storage) + page - 1) / page) * page;
            void* memory = mmap(nullptr, _size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (memory == MAP_FAILED)
                std::abort();
            _pages = memory;
            _storage = new (memory) Storage();
        }

        MYSQL* Open()
        {
            MYSQL* db = mysql_init(nullptr);
            unsigned int const timeout = 30;
            mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
            mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
            if (!mysql_real_connect(db, nullptr, _user, _password, nullptr, 0, _socket, 0))
            {
                mysql_close(db);
                return nullptr;
            }
            return db;
        }

        void Connect()
        {
            _db = Open();
            Print(std::string("{\"step\":\"connect\",\"ok\":") + (_db ? "true" : "false") + ",\"thread\":" +
                  std::to_string(_db ? mysql_thread_id(_db) : 0) + "}");
        }

        void Query(std::string const& sql)
        {
            int rc = mysql_real_query(_db, sql.data(), sql.size());
            while (rc == 0)
            {
                if (MYSQL_RES* res = mysql_store_result(_db))
                    mysql_free_result(res);
                rc = mysql_next_result(_db);
            }
            Print("{\"step\":\"query\",\"ok\":" + std::string(rc == -1 ? "true" : "false") + ",\"errno\":" +
                  std::to_string(mysql_errno(_db)) + ",\"status\":" + std::to_string(_db->server_status) + "}");
        }

        void Meta(std::string const& sql)
        {
            MYSQL* probe = Open();
            std::string out = "{\"step\":\"meta\"";
            if (probe)
            {
                Query(probe, "START TRANSACTION");
                MYSQL_STMT* stmt = mysql_stmt_init(probe);
                int const prepared = mysql_stmt_prepare(stmt, sql.data(), sql.size());
                int const executed = prepared ? -1 : mysql_stmt_execute(stmt);
                out += ",\"prepare\":" + std::to_string(prepared) + ",\"execute\":" + std::to_string(executed) +
                       ",\"errno\":" + std::to_string(mysql_stmt_errno(stmt)) + ",\"columns\":[";
                if (executed == 0 && mysql_stmt_field_count(stmt) > 0)
                    if (MYSQL_RES* meta = mysql_stmt_result_metadata(stmt))
                    {
                        MYSQL_FIELD* fields = mysql_fetch_fields(meta);
                        for (unsigned int i = 0; i < mysql_num_fields(meta); ++i)
                            out += std::string(i ? "," : "") + "{\"type\":" + std::to_string(fields[i].type) +
                                   ",\"flags\":" + std::to_string(fields[i].flags) + ",\"unsigned\":" +
                                   ((fields[i].flags & UNSIGNED_FLAG) ? "true" : "false") + ",\"length\":" +
                                   std::to_string(fields[i].length) + "}";
                        mysql_free_result(meta);
                    }
                out += "]";
                mysql_stmt_close(stmt);
                Query(probe, "ROLLBACK");
                mysql_close(probe);
            }
            Print(out + "}");
        }

        void Read(std::string const& sql, std::string const& idMode)
        {
            _stmt = mysql_stmt_init(_db);
            int const prepared = mysql_stmt_prepare(_stmt, sql.data(), sql.size());
            unsigned int const prepareErrno = mysql_stmt_errno(_stmt);
            int const executed = prepared ? -1 : mysql_stmt_execute(_stmt);
            unsigned int const executeErrno = mysql_stmt_errno(_stmt);
            std::uint64_t const id = mysql_thread_id(_db) + (idMode == "wrong" ? 1 : 0);
            std::optional<std::uint64_t> const value = _storage->Read(_db, _stmt, id);
            Print("{\"step\":\"read\",\"prepare\":" + std::to_string(prepared) + ",\"prepare_errno\":" +
                  std::to_string(prepareErrno) + ",\"execute\":" + std::to_string(executed) + ",\"execute_errno\":" +
                  std::to_string(executeErrno) + ",\"value\":" + (value ? Quote(std::to_string(*value)) : "null") +
                  After() + "}");
        }

        void ReadAgain()
        {
            std::optional<std::uint64_t> const value = _storage->Read(_db, _stmt, mysql_thread_id(_db));
            Print("{\"step\":\"read_again\",\"value\":" + (value ? Quote(std::to_string(*value)) : "null") +
                  After() + "}");
        }

        void ExecuteAgain()
        {
            int const rc = mysql_stmt_execute(_stmt);
            Print("{\"step\":\"execute_again\",\"rc\":" + std::to_string(rc) + ",\"errno\":" +
                  std::to_string(mysql_stmt_errno(_stmt)) + "}");
        }

        void Protect(bool on)
        {
            int const rc = mprotect(_pages, _size, on ? PROT_NONE : PROT_READ | PROT_WRITE);
            Print(std::string("{\"step\":\"") + (on ? "protect" : "unprotect") + "\",\"rc\":" + std::to_string(rc) +
                  "}");
        }

        void FetchExtra()
        {
            int const rc = mysql_stmt_fetch(_stmt);
            Print("{\"step\":\"fetch_extra\",\"rc\":" + std::to_string(rc) + "}");
        }

        void Commit()
        {
            int const rc = mysql_real_query(_db, "COMMIT", 6);
            Print("{\"step\":\"commit\",\"rc\":" + std::to_string(rc) + ",\"errno\":" +
                  std::to_string(mysql_errno(_db)) + ",\"status\":" + std::to_string(_db->server_status) + "}");
        }

        void CloseStatement()
        {
            bool const pending = _db && mysql_more_results(_db);
            bool const rc = _stmt ? mysql_stmt_close(_stmt) : false;
            _stmt = nullptr;
            Print(std::string("{\"step\":\"close_stmt\",\"rc\":") + (rc ? "1" : "0") + ",\"errno\":" +
                  std::to_string(_db ? mysql_errno(_db) : 0) + ",\"more_results_before\":" +
                  (pending ? "true" : "false") + "}");
        }

        void CloseConnection()
        {
            if (_db)
                mysql_close(_db);
            _db = nullptr;
            Print("{\"step\":\"close_conn\"}");
        }

        ~Owner()
        {
            mprotect(_pages, _size, PROT_READ | PROT_WRITE);
            _storage->~Storage();
            munmap(_pages, _size);
        }

    private:
        static void Query(MYSQL* db, char const* sql)
        {
            if (mysql_real_query(db, sql, std::strlen(sql)) == 0)
                if (MYSQL_RES* res = mysql_store_result(db))
                    mysql_free_result(res);
        }

        std::string After() const
        {
            return ",\"errno\":" + std::to_string(mysql_errno(_db)) + ",\"stmt_errno\":" +
                   std::to_string(_stmt ? mysql_stmt_errno(_stmt) : 0) + ",\"sqlstate\":" +
                   Quote(_stmt ? mysql_stmt_sqlstate(_stmt) : "") + ",\"status\":" +
                   std::to_string(_db->server_status) + ",\"warnings\":" + std::to_string(mysql_warning_count(_db)) +
                   ",\"more_results\":" + (mysql_more_results(_db) ? "true" : "false");
        }

        static void Print(std::string const& line) { std::cout << line << std::endl; }

        char const* _socket;
        char const* _user;
        char const* _password;
        MYSQL* _db = nullptr;
        MYSQL_STMT* _stmt = nullptr;
        void* _pages = nullptr;
        std::size_t _size = 0;
        Storage* _storage = nullptr;
    };

    std::vector<std::string> Split(std::string const& line)
    {
        std::vector<std::string> parts;
        std::size_t start = 0;
        for (;;)
        {
            std::size_t const tab = line.find('\t', start);
            parts.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos)
                return parts;
            start = tab + 1;
        }
    }
}

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: pcs_client <socket> <user>\n");
        return 2;
    }
    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = OnSegv;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
    char const* password = std::getenv("PB59_PCS_PASSWORD");
    Owner owner(argv[1], argv[2], password ? password : "");
    std::string line;
    while (std::getline(std::cin, line))
    {
        std::vector<std::string> const p = Split(line);
        if (p[0] == "connect")
            owner.Connect();
        else if (p[0] == "query" && p.size() == 2)
            owner.Query(p[1]);
        else if (p[0] == "meta" && p.size() == 2)
            owner.Meta(p[1]);
        else if (p[0] == "read" && p.size() == 3)
            owner.Read(p[1], p[2]);
        else if (p[0] == "execute_again")
            owner.ExecuteAgain();
        else if (p[0] == "read_again")
            owner.ReadAgain();
        else if (p[0] == "protect" || p[0] == "unprotect")
            owner.Protect(p[0] == "protect");
        else if (p[0] == "fetch_extra")
            owner.FetchExtra();
        else if (p[0] == "commit")
            owner.Commit();
        else if (p[0] == "close_stmt")
            owner.CloseStatement();
        else if (p[0] == "close_conn")
            owner.CloseConnection();
        else
            std::cout << "{\"step\":\"unknown\"}" << std::endl;
    }
    return 0;
}
