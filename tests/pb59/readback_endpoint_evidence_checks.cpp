// Synthetic checks for PB59ReadbackEndpointEvidence.h (U1-U5). No file system, socket, /proc or credentials.
// Build: g++ -std=c++20 -Wall -Wextra -Werror -Isrc/server/game/Entities/Player tests/pb59/readback_endpoint_evidence_checks.cpp
#include "PB59ReadbackEndpointEvidence.h"
#include <iostream>
#include <vector>
using namespace PB59::Recovery::ReadbackEndpoint;
namespace
{
int checks = 0, failures = 0;
void Check(bool ok, char const* what)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}
constexpr std::uint32_t MYSQL_UID = 27;
PathRecord Dir(std::string p, std::uint32_t uid = 0, std::uint32_t mode = 0755)
{
    return {std::move(p), true, FileKind::Directory, uid, mode, {}};
}
PathRecord Sock(std::string p, std::uint32_t uid = MYSQL_UID)
{
    return {std::move(p), true, FileKind::Socket, uid, 0777, {}};
}
PathRecord Link(std::string p, std::string target, std::uint32_t uid = 0)
{
    return {std::move(p), true, FileKind::Symlink, uid, 0777, std::move(target)};
}
std::vector<PathRecord> Good()
{
    return {Dir("/"), Dir("/run"), Dir("/run/mysqld", MYSQL_UID), Sock("/run/mysqld/mysqld.sock")};
}
constexpr std::array NoAliases = std::array<Alias, 0>{};
constexpr std::array VarRun = {Alias{"/var/run", "/run"}};
PathPolicy Plain{MYSQL_UID, NoAliases};
PathPolicy WithAlias{MYSQL_UID, VarRun};
Verdict Path(std::string_view p, std::vector<PathRecord> const& r, PathPolicy const& policy = Plain)
{
    return EvaluateSocketPath(p, r, policy).verdict;
}
}

int main()
{
    std::string const sock = "/run/mysqld/mysqld.sock";
    Check(Path(sock, Good()) == Verdict::Trusted, "control: trusted chain");

    // Path syntax.
    for (std::string_view bad : {"run/mysqld.sock", "/", "/run//mysqld.sock", "/run/./m.sock", "/run/../m.sock",
             "/run/mysqld/", "/run/m\n.sock"})
        Check(Path(bad, Good()) == Verdict::Refused, "non-canonical path refused");
    Check(Path("/" + std::string(107, 'a'), Good()) == Verdict::Refused, "over-long path refused");
    Check(Path(std::string("/run/mysqld/my\0sqld.sock", 24), Good()) == Verdict::Refused, "E19 NUL in a path refused");

    // U1 symlink socket entry, U2 not a socket, U3 wrong owner.
    auto r = Good();
    r[3] = Link(sock, "/tmp/evil.sock");
    Check(Path(sock, r) == Verdict::Refused, "U1 socket entry symlink refused");
    r = Good();
    r[3].kind = FileKind::Other;
    Check(Path(sock, r) == Verdict::Refused, "U2 regular file refused");
    r = Good();
    r[3].uid = 1000;
    Check(Path(sock, r) == Verdict::Refused, "U3 socket owned by another account refused");

    // U4 untrusted directories: group/other writable (including sticky /tmp-like), foreign owner, symlink dir.
    for (auto [index, mode, uid] : {std::tuple{2, 0775u, MYSQL_UID}, std::tuple{2, 0757u, MYSQL_UID},
             std::tuple{1, 01777u, 0u}, std::tuple{2, 0755u, 1000u}, std::tuple{0, 0757u, 0u}})
    {
        r = Good();
        r[index].mode = mode;
        r[index].uid = uid;
        Check(Path(sock, r) == Verdict::Refused, "U4 untrusted directory refused");
    }
    r = Good();
    r[1] = Link("/run", "/elsewhere");
    Check(Path(sock, r) == Verdict::Refused, "U4 unreviewed symlinked directory refused");

    // Unknown and duplicate evidence.
    r = Good();
    r[2].known = false;
    Check(Path(sock, r) == Verdict::Unknown, "unreadable directory is unknown");
    r = Good();
    r.pop_back();
    Check(Path(sock, r) == Verdict::Unknown, "missing socket record is unknown");
    r = Good();
    r.erase(r.begin());
    Check(Path(sock, r) == Verdict::Unknown, "missing root record is unknown");
    r = Good();
    r.push_back(Dir("/run", 1000, 0777));
    Check(Path(sock, r) == Verdict::Refused, "duplicate record refused");
    r = Good();
    r.push_back(Dir("/run"));
    Check(Path(sock, r) == Verdict::Refused, "even an identical duplicate record is refused");
    Check(Path(sock, {}) == Verdict::Unknown, "no evidence is unknown");

    // Reviewed alias /var/run -> /run.
    std::string const viaAlias = "/var/run/mysqld/mysqld.sock";
    auto a = Good();
    a.push_back(Dir("/var"));
    a.push_back(Link("/var/run", "/run"));
    Check(Path(viaAlias, a, WithAlias) == Verdict::Trusted, "control: reviewed root-owned alias");
    Check(Path(viaAlias, a, Plain) == Verdict::Refused, "unconfigured alias: the symlinked directory is refused");
    auto b = a;
    b.back() = Link("/var/run", "/tmp/run");
    Check(Path(viaAlias, b, WithAlias) == Verdict::Refused, "alias with a different target refused");
    b = a;
    b.back() = Link("/var/run", "/run", 1000);
    Check(Path(viaAlias, b, WithAlias) == Verdict::Refused, "alias owned by non-root refused");
    b = a;
    b.back() = Dir("/var/run");
    Check(Path(viaAlias, b, WithAlias) == Verdict::Refused, "alias replaced by a directory refused");
    b = a;
    b[4].mode = 0777;
    Check(Path(viaAlias, b, WithAlias) == Verdict::Refused, "alias parent writable refused");
    b = a;
    b.pop_back();
    Check(Path(viaAlias, b, WithAlias) == Verdict::Unknown, "alias record missing is unknown");
    auto c = a;
    c.push_back(Dir("/running"));
    c.push_back(Sock("/running/x.sock"));
    Check(Path("/var/running/x.sock", c, WithAlias) == Verdict::Unknown, "alias matches whole components only");

    // Alias policy ambiguity (#80 7275126370): validated as a set, independent of order and of the queried path.
    {
        auto o = a;
        o.push_back(Dir("/srv"));
        o.push_back(Dir("/srv/run"));
        o.push_back(Dir("/srv/run/mysqld", MYSQL_UID));
        o.push_back(Sock("/srv/run/mysqld/mysqld.sock"));
        o[4] = Link("/var", "/srv"); // the /var record (index 4 is "/var" in `a`)
        std::array overlap1{Alias{"/var", "/srv"}, Alias{"/var/run", "/run"}};
        std::array overlap2{Alias{"/var/run", "/run"}, Alias{"/var", "/srv"}};
        Check(Path(viaAlias, o, PathPolicy{MYSQL_UID, overlap1}) == Verdict::Refused, "overlapping aliases refused (order 1)");
        Check(Path(viaAlias, o, PathPolicy{MYSQL_UID, overlap2}) == Verdict::Refused, "overlapping aliases refused (order 2)");
        Check(Path(sock, Good(), PathPolicy{MYSQL_UID, overlap1}) == Verdict::Refused,
            "an ambiguous policy refuses even for a path no alias matches");
        std::array duplicate{Alias{"/var/run", "/run"}, Alias{"/var/run", "/run"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, duplicate}) == Verdict::Refused, "duplicate alias refused");
        std::array conflict{Alias{"/var/run", "/tmp"}, Alias{"/var/run", "/run"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, conflict}) == Verdict::Refused, "conflicting alias refused");
        std::array chain{Alias{"/var/run", "/run"}, Alias{"/run", "/srv/run"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, chain}) == Verdict::Refused, "chained alias refused");
        for (std::array bad : {std::array{Alias{"/var/run", "/var/run"}}, std::array{Alias{"/var/run", "/var/run/x"}},
                 std::array{Alias{"/var/run", "/var"}}, std::array{Alias{"var/run", "/run"}},
                 std::array{Alias{"/var/run", "/run/"}}, std::array{Alias{"/", "/run"}}})
            Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, bad}) == Verdict::Refused, "self-nested or malformed alias refused");
        std::array disjoint{Alias{"/var/run", "/run"}, Alias{"/var/lock", "/run/lock"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, disjoint}) == Verdict::Trusted,
            "control: distinct links whose targets nest are unambiguous");
        for (std::string_view bad : {"relative", "/x/", "/x//y", "/x/../y"})
        {
            std::array unused{Alias{"/var/run", "/run"}, Alias{bad, "/srv/x"}};
            std::array unusedTarget{Alias{"/var/run", "/run"}, Alias{"/srv/x", bad}};
            Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, unused}) == Verdict::Refused &&
                    Path(viaAlias, a, PathPolicy{MYSQL_UID, unusedTarget}) == Verdict::Refused,
                "an unused malformed alias still refuses the policy");
        }
        // CS02 #52 7275794697 gaps: target above its own link (E5), NUL in a path (E19).
        std::array above{Alias{"/var/run", "/var"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, above}) == Verdict::Refused, "E5 target above its own link refused");
        std::array aboveOther{Alias{"/var/run", "/run"}, Alias{"/srv/x/y", "/srv"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, aboveOther}) == Verdict::Refused,
            "E5 target above its own link refused in a larger set");
        std::array underOther{Alias{"/var/run", "/run"}, Alias{"/srv/a", "/var/run/b"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, underOther}) == Verdict::Refused,
            "a target under another alias's link refused (both nesting directions)");
        std::array disjoint2{Alias{"/var/run", "/run"}, Alias{"/var/tmpdir", "/srv/tmpdir"}};
        Check(Path(viaAlias, a, PathPolicy{MYSQL_UID, disjoint2}) == Verdict::Trusted, "control: disjoint aliases trusted");
    }

    // U5 peer evidence.
    PeerExpectation const expected{MYSQL_UID, 4242, 900001, "/usr/sbin/mysqld"};
    PeerRecord const good{MYSQL_UID, 4242, std::uint64_t{900001}, std::string("/usr/sbin/mysqld")};
    Check(EvaluatePeer(good, expected).verdict == Verdict::Trusted, "control: matching peer");
    auto p = good;
    p.uid = 1000;
    Check(EvaluatePeer(p, expected).verdict == Verdict::Refused, "U5 peer uid mismatch refused");
    p = good;
    p.pid = 4243;
    Check(EvaluatePeer(p, expected).verdict == Verdict::Refused, "U5 peer pid mismatch refused");
    p = good;
    p.startTime = 900002;
    Check(EvaluatePeer(p, expected).verdict == Verdict::Refused, "U5 PID reuse refused");
    p = good;
    p.executable = "/tmp/mysqld";
    Check(EvaluatePeer(p, expected).verdict == Verdict::Refused, "U5 executable mismatch refused");
    p = good;
    p.startTime.reset();
    Check(EvaluatePeer(p, expected).verdict == Verdict::Unknown, "U5 missing start time is unknown");
    p.uid = 1000;
    Check(EvaluatePeer(p, expected).verdict == Verdict::Refused, "U5 observed mismatch beats missing field");
    Check(EvaluatePeer({}, expected).verdict == Verdict::Unknown, "U5 no peer evidence is unknown");
    for (PeerExpectation bad : {PeerExpectation{MYSQL_UID, 0, 900001, "/usr/sbin/mysqld"},
             PeerExpectation{MYSQL_UID, 4242, 0, "/usr/sbin/mysqld"}, PeerExpectation{MYSQL_UID, 4242, 900001, ""},
             PeerExpectation{MYSQL_UID, 4242, 900001, "mysqld"}})
        Check(EvaluatePeer(good, bad).verdict == Verdict::Refused, "U5 incomplete expectation refused");

    // E22: an expectation with start time 0 is incomplete even when the observed start time is also 0.
    {
        PeerRecord zero = good;
        zero.startTime = 0;
        Check(EvaluatePeer(zero, PeerExpectation{MYSQL_UID, 4242, 0, "/usr/sbin/mysqld"}).verdict == Verdict::Refused,
            "E22 zero start-time expectation refused even when observed is zero");
    }

    // Combination.
    Finding const T{Verdict::Trusted, ""}, U{Verdict::Unknown, "u"}, R{Verdict::Refused, "r"};
    Check(Combine(T, T).verdict == Verdict::Trusted, "combine trusted");
    Check(Combine(U, R).verdict == Verdict::Refused && Combine(R, U).verdict == Verdict::Refused, "refused dominates");
    Check(Combine(T, U).verdict == Verdict::Unknown && Combine(U, T).verdict == Verdict::Unknown, "unknown dominates");

    std::cout << "checks=" << checks << " failures=" << failures << "\n";
    return failures ? 1 : 0;
}
