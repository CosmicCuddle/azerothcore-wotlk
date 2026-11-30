#include "PB59ReadbackIdentity.h"
#include <iostream>
#include <string>
#include <string_view>

int main()
{
    using PB59::Recovery::ReadbackIdentity::NormalizeAccount;
    constexpr std::string_view users = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    constexpr std::string_view hosts = "abcdefghijklmnopqrstuvwxyz0123456789.-:";
    unsigned checks = 0, failures = 0;
    auto check = [&](bool ok, unsigned byte, char const* where) {
        ++checks;
        if (!ok) { ++failures; std::cerr << where << " byte=" << byte << '\n'; }
    };
    for (unsigned byte = 0; byte < 256; ++byte)
    {
        char c = static_cast<char>(byte);
        std::string user = std::string("u") + c + "x";
        std::string host = std::string("h") + c + "h";
        std::string quotedUser = "'" + user + "'@'localhost'";
        std::string quotedHost = "'u'@'" + host + "'";
        bool userOk = users.find(c) != std::string_view::npos;
        bool hostOk = hosts.find(c) != std::string_view::npos;
        auto u = NormalizeAccount(user + "@localhost");
        auto uq = NormalizeAccount(quotedUser);
        auto h = NormalizeAccount("u@" + host);
        auto hq = NormalizeAccount(quotedHost);
        check(userOk ? u == quotedUser : !u, byte, "raw user");
        check(userOk ? uq == quotedUser : !uq, byte, "quoted user");
        check(hostOk ? h == quotedHost : !h, byte, "raw host");
        check(hostOk ? hq == quotedHost : !hq, byte, "quoted host");
    }
    for (unsigned n : {0u, 1u, 31u, 32u, 33u, 254u, 255u, 256u})
    {
        auto u = NormalizeAccount(std::string(n, 'u') + "@host");
        auto h = NormalizeAccount("u@" + std::string(n, 'h'));
        check(u.has_value() == (n >= 1 && n <= 32), n, "user length");
        check(h.has_value() == (n >= 1 && n <= 255), n, "host length");
        if (u) check(NormalizeAccount(*u) == u, n, "user roundtrip");
        if (h) check(NormalizeAccount(*h) == h, n, "host roundtrip");
    }
    std::cout << checks - failures << '/' << checks << " independent byte/length/roundtrip controls passed\n";
    return failures ? 1 : 0;
}
