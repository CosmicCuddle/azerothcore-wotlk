// TEST-ONLY: drives CS01's unchanged native MySqlCustodyConnection (Core #274 821679475695, header blob 63cd16c8)
// against a real MySQL 8.0.46 with the real libmysqlclient.
//
// The private capture and completion methods are reached through a test-only explicit specialization of the
// existing friend template RecoveryProof::MySqlCustodyObserver, for a test-only authority type. No source is edited,
// no friend is added, and the production MySqlRecoveryFence is not redefined.
//
// The protected executor does not exist yet, so this owner prepares and executes the fixed CALL itself on the
// borrowed connection and hands the statement to CompleteProtectedCall.
//
// usage: nco_client <socket> <user>      password: environment variable PB59_NCO_PASSWORD
// One command per line on stdin (fields separated by a tab), one JSON line per command on stdout:
//   connect                      open the connection and construct the native owner around it
//   begin | begin_rr             Begin(id) | BeginRestartRecovery(id)
//   capture                      CaptureProtectedCallIdentity()
//   call <sql> <authority>       prepare + execute <sql> on Borrow(), then CompleteProtectedCall. <authority> is
//                                allow, refuse, drift_commit or drift_rollback (the callback runs COMMIT or ROLLBACK
//                                and START TRANSACTION READ WRITE on the owner's connection, then returns true)
//   insert <sql>                 Insert(sql) on the ordinary path
//   commit                       Commit()
//   state                        Current() and Borrow()
//   close                        Close()
#include "PB59MySqlCustodyConnection.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace
{
    struct TestAuthority
    {
    };
    bool TestFence() noexcept { return true; }
}

namespace PB59::Custody::RecoveryProof
{
// Test-only specialization of the existing friend template. It only forwards to the private methods under test.
template<>
class MySqlCustodyObserver<TestAuthority, &TestFence> final
{
public:
    using Owner = MySqlCustodyConnection;

    static bool Capture(Owner& owner) noexcept { return owner.CaptureProtectedCallIdentity(); }

    template<class Authority>
    static std::optional<std::uint64_t> Complete(Owner& owner, MYSQL_STMT* statement, Authority&& authority) noexcept
    {
        return owner.CompleteProtectedCall(Owner::Statement(statement), authority);
    }
};
}

namespace
{
    using Owner = PB59::Custody::MySqlCustodyConnection;
    using Friend = PB59::Custody::RecoveryProof::MySqlCustodyObserver<TestAuthority, &TestFence>;

    std::string Bool(bool value) { return value ? "true" : "false"; }

    void Print(std::string const& line) { std::cout << line << std::endl; }

    bool Run(MYSQL* db, char const* sql)
    {
        if (mysql_real_query(db, sql, std::strlen(sql)))
            return false;
        if (MYSQL_RES* res = mysql_store_result(db))
            mysql_free_result(res);
        return mysql_errno(db) == 0;
    }

    class Driver
    {
    public:
        Driver(char const* socket, char const* user, char const* password)
            : _socket(socket), _user(user), _password(password)
        {
        }

        void Connect()
        {
            MYSQL* db = mysql_init(nullptr);
            unsigned int const timeout = 30;
            mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
            mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
            bool const ok = mysql_real_connect(db, nullptr, _user, _password, nullptr, 0, _socket, 0) != nullptr;
            _id = ok ? mysql_thread_id(db) : 0;
            if (!ok)
                mysql_close(db);
            else
                _owner = std::make_unique<Owner>(Owner::Connection(db));
            Print("{\"step\":\"connect\",\"ok\":" + Bool(ok) + ",\"thread\":" + std::to_string(_id) + "}");
        }

        void Begin(bool restartRecovery)
        {
            bool const ok = restartRecovery ? _owner->BeginRestartRecovery(_id) : _owner->Begin(_id);
            Print(std::string("{\"step\":\"") + (restartRecovery ? "begin_rr" : "begin") + "\",\"ok\":" + Bool(ok) +
                  State() + "}");
        }

        void Capture()
        {
            bool const ok = Friend::Capture(*_owner);
            Print("{\"step\":\"capture\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Call(std::string const& sql, std::string const& authority)
        {
            MYSQL* db = _owner->Borrow();
            std::string out = "{\"step\":\"call\",\"borrowed\":" + Bool(db != nullptr);
            if (!db)
            {
                Print(out + ",\"value\":null" + State() + "}");
                return;
            }
            MYSQL_STMT* statement = mysql_stmt_init(db);
            int const prepared = mysql_stmt_prepare(statement, sql.data(), sql.size());
            int const executed = prepared ? -1 : mysql_stmt_execute(statement);
            out += ",\"prepare\":" + std::to_string(prepared) + ",\"execute\":" + std::to_string(executed) +
                   ",\"stmt_errno\":" + std::to_string(mysql_stmt_errno(statement));
            unsigned calls = 0;
            bool driftOk = true;
            auto verify = [&]() noexcept
            {
                ++calls;
                if (authority == "refuse")
                    return false;
                if (authority == "drift_commit")
                    driftOk = Run(db, "COMMIT") && Run(db, "START TRANSACTION READ WRITE");
                if (authority == "drift_rollback")
                    driftOk = Run(db, "ROLLBACK") && Run(db, "START TRANSACTION READ WRITE");
                return true;
            };
            std::optional<std::uint64_t> const value = Friend::Complete(*_owner, statement, verify);
            out += ",\"value\":" + (value ? "\"" + std::to_string(*value) + "\"" : std::string("null")) +
                   ",\"authority_calls\":" + std::to_string(calls) + ",\"drift_ok\":" + Bool(driftOk);
            Print(out + State() + "}");
        }

        void Insert(std::string const& sql)
        {
            bool const ok = _owner->Insert(sql, {});
            Print("{\"step\":\"insert\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Commit()
        {
            bool const ok = _owner->Commit();
            Print("{\"step\":\"commit\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Report() { Print("{\"step\":\"state\"" + State() + "}"); }

        void Close()
        {
            if (_owner)
                _owner->Close();
            Print("{\"step\":\"close\"" + State() + "}");
        }

    private:
        std::string State() const
        {
            bool const current = _owner && _owner->Current();
            bool const borrowed = _owner && _owner->Borrow() != nullptr;
            return ",\"current\":" + Bool(current) + ",\"borrow\":" + Bool(borrowed);
        }

        char const* _socket;
        char const* _user;
        char const* _password;
        std::uint64_t _id = 0;
        std::unique_ptr<Owner> _owner;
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
        std::fprintf(stderr, "usage: nco_client <socket> <user>\n");
        return 2;
    }
    char const* password = std::getenv("PB59_NCO_PASSWORD");
    Driver driver(argv[1], argv[2], password ? password : "");
    bool connected = false;
    std::string line;
    while (std::getline(std::cin, line))
    {
        std::vector<std::string> const p = Split(line);
        if (p[0] == "connect")
        {
            driver.Connect();
            connected = true;
        }
        else if (!connected)
            Print("{\"step\":\"not_connected\"}");
        else if (p[0] == "begin" || p[0] == "begin_rr")
            driver.Begin(p[0] == "begin_rr");
        else if (p[0] == "capture")
            driver.Capture();
        else if (p[0] == "call" && p.size() == 3)
            driver.Call(p[1], p[2]);
        else if (p[0] == "insert" && p.size() == 2)
            driver.Insert(p[1]);
        else if (p[0] == "commit")
            driver.Commit();
        else if (p[0] == "state")
            driver.Report();
        else if (p[0] == "close")
            driver.Close();
        else
            Print("{\"step\":\"unknown\"}");
    }
    return 0;
}
