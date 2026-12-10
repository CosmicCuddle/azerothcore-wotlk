// TEST-ONLY: drives the private fixed marker executor of CS01's unchanged native MySqlCustodyConnection
// (Core #277 6944ea91, owner blob 3754d74f, completion blob b991f635) against a real MySQL 8.0.46 with the real
// libmysqlclient.
//
// The private methods are reached through a test-only explicit specialization of the existing friend template
// RecoveryProof::MySqlCustodyObserver, for a test-only authority type. No source is edited, no friend is added, and
// the production MySqlRecoveryFence is not redefined. The executor itself prepares, binds and executes its own fixed
// CALL; this client only chooses the kind, the permit and the authority callback's answers.
//
// usage: nex_client <socket> <user>      password: environment variable PB59_NEX_PASSWORD
// One command per line on stdin (fields separated by a tab), one JSON line per command on stdout:
//   connect <schema>                 open the connection with <schema> as default database; construct the owner
//   begin_rr                         BeginRestartRecovery(id)
//   capture <generation>             CaptureProtectedCallIdentity(generation)
//   exec <lock|mutation> <hex> <n>   ExecuteProtectedMarkerCall with a 32-byte permit given as 64 hex digits; the
//                                    authority callback answers false on its n-th call in this step (0: never)
//   commit_protected <n>             CommitProtectedMutation, authority false on its n-th call (0: never)
//   commit                           ordinary Commit()
//   mutate <sql>                     ordinary ExecuteMutation(sql)
//   state                            Current() and Borrow()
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

    static bool Capture(Owner& owner, std::uint64_t generation) noexcept
    {
        return owner.CaptureProtectedCallIdentity(generation);
    }

    template<class Authority>
    static std::optional<std::uint64_t> Execute(Owner& owner, bool lock, std::array<std::uint8_t, 32> const& permit,
        Authority& authority) noexcept
    {
        return owner.ExecuteProtectedMarkerCall(lock ? Owner::ProtectedCallKind::Lock :
            Owner::ProtectedCallKind::Mutation, permit, authority);
    }

    template<class Authority>
    static bool Commit(Owner& owner, Authority& authority) noexcept
    {
        return owner.CommitProtectedMutation(authority);
    }
};
}

namespace
{
    using Owner = PB59::Custody::MySqlCustodyConnection;
    using Friend = PB59::Custody::RecoveryProof::MySqlCustodyObserver<TestAuthority, &TestFence>;

    std::string Bool(bool value) { return value ? "true" : "false"; }

    void Print(std::string const& line) { std::cout << line << std::endl; }

    bool Permit(std::string const& hex, std::array<std::uint8_t, 32>& out)
    {
        if (hex.size() != 64)
            return false;
        for (std::size_t i = 0; i < 32; ++i)
            out[i] = static_cast<std::uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
        return true;
    }

    class Driver
    {
    public:
        Driver(char const* socket, char const* user, char const* password)
            : _socket(socket), _user(user), _password(password)
        {
        }

        void Connect(std::string const& schema)
        {
            MYSQL* db = mysql_init(nullptr);
            unsigned int const timeout = 30;
            mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
            mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
            bool const ok = mysql_real_connect(db, nullptr, _user, _password, schema.c_str(), 0, _socket, 0) !=
                nullptr;
            _id = ok ? mysql_thread_id(db) : 0;
            if (!ok)
                mysql_close(db);
            else
                _owner = std::make_unique<Owner>(Owner::Connection(db));
            Print("{\"step\":\"connect\",\"ok\":" + Bool(ok) + ",\"thread\":" + std::to_string(_id) + "}");
        }

        void Begin()
        {
            bool const ok = _owner->BeginRestartRecovery(_id);
            Print("{\"step\":\"begin_rr\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Capture(std::uint64_t generation)
        {
            bool const ok = Friend::Capture(*_owner, generation);
            Print("{\"step\":\"capture\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Exec(std::string const& kind, std::string const& hex, unsigned failAt)
        {
            std::array<std::uint8_t, 32> permit{};
            if (!Permit(hex, permit))
            {
                Print("{\"step\":\"exec\",\"bad_permit\":true}");
                return;
            }
            unsigned calls = 0;
            auto authority = [&]() noexcept { return ++calls != failAt; };
            std::optional<std::uint64_t> const value = Friend::Execute(*_owner, kind == "lock", permit, authority);
            Print("{\"step\":\"exec_" + kind + "\",\"value\":" +
                  (value ? "\"" + std::to_string(*value) + "\"" : std::string("null")) + ",\"authority_calls\":" +
                  std::to_string(calls) + State() + "}");
        }

        void CommitProtected(unsigned failAt)
        {
            unsigned calls = 0;
            auto authority = [&]() noexcept { return ++calls != failAt; };
            bool const ok = Friend::Commit(*_owner, authority);
            Print("{\"step\":\"commit_protected\",\"ok\":" + Bool(ok) + ",\"authority_calls\":" +
                  std::to_string(calls) + State() + "}");
        }

        void Commit()
        {
            bool const ok = _owner->Commit();
            Print("{\"step\":\"commit\",\"ok\":" + Bool(ok) + State() + "}");
        }

        void Mutate(std::string const& sql)
        {
            std::optional<std::uint64_t> const rows = _owner->ExecuteMutation(sql, {});
            Print("{\"step\":\"mutate\",\"ok\":" + Bool(rows.has_value()) + State() + "}");
        }

        void Report() { Print("{\"step\":\"state\"" + State() + "}"); }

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
        std::fprintf(stderr, "usage: nex_client <socket> <user>\n");
        return 2;
    }
    char const* password = std::getenv("PB59_NEX_PASSWORD");
    Driver driver(argv[1], argv[2], password ? password : "");
    bool connected = false;
    std::string line;
    while (std::getline(std::cin, line))
    {
        std::vector<std::string> const p = Split(line);
        if (p[0] == "connect" && p.size() == 2)
        {
            driver.Connect(p[1]);
            connected = true;
        }
        else if (!connected)
            Print("{\"step\":\"not_connected\"}");
        else if (p[0] == "begin_rr")
            driver.Begin();
        else if (p[0] == "capture" && p.size() == 2)
            driver.Capture(std::stoull(p[1]));
        else if (p[0] == "exec" && p.size() == 4)
            driver.Exec(p[1], p[2], static_cast<unsigned>(std::stoul(p[3])));
        else if (p[0] == "commit_protected" && p.size() == 2)
            driver.CommitProtected(static_cast<unsigned>(std::stoul(p[1])));
        else if (p[0] == "commit")
            driver.Commit();
        else if (p[0] == "mutate" && p.size() == 2)
            driver.Mutate(p[1]);
        else if (p[0] == "state")
            driver.Report();
        else
            Print("{\"step\":\"unknown\"}");
    }
    return 0;
}
