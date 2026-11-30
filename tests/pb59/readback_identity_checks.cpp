// Synthetic checks for PB59ReadbackIdentity.h (#80 7281538815). No database, SQL, grants or credentials.
// Build: g++ -std=c++20 -Wall -Wextra -Werror -Isrc/server/game/Entities/Player tests/pb59/readback_identity_checks.cpp
// The "observed" fixtures are the exact privilege rows read as `rbreader` from the disposable MySQL 8.0.46 run
// (#80 7278689423); every other case is adversarial.
#include "PB59ReadbackIdentity.h"
#include <iostream>
#include <string>
#include <vector>

using namespace PB59::Recovery;
using ReadbackPrivilege::Flavor;
using ReadbackPrivilege::PrivilegeFacts;
using ReadbackPrivilege::PrivilegeRow;
using ReadbackPrivilege::Verdict;

namespace
{
int checks = 0, failures = 0;
void Check(bool ok, std::string const& what)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

std::string const Q = "'rbreader'@'localhost'";
ReadbackPrivilege::PrivilegeExpectation const E{
    Q, "probe", {"character_inventory", "item_instance", "character_gifts"}};

PrivilegeFacts Observed()
{
    PrivilegeFacts f;
    f.flavor = Flavor::MySQL;
    f.currentUser = "rbreader@localhost";                                  // CURRENT_USER(), as returned
    f.global = std::vector<PrivilegeRow>{{Q, {}, {}, {}, "USAGE", false}};   // USER_PRIVILEGES
    f.schemaLevel = std::vector<PrivilegeRow>{};
    f.tableLevel = std::vector<PrivilegeRow>{{Q, "probe", "character_gifts", {}, "SELECT", false},
        {Q, "probe", "item_instance", {}, "SELECT", false}, {Q, "probe", "character_inventory", {}, "SELECT", false}};
    f.columnLevel = std::vector<PrivilegeRow>{};
    f.anyRoleGranted = false;   // APPLICABLE_ROLES 0 (self) and role_edges 0 (operator, this run only)
    f.anyRoleActive = false;    // CURRENT_ROLE() = NONE
    f.anyProxyGrant = false;    // proxies_priv 0 (operator, this run only)
    return f;
}
}

int main()
{
    using ReadbackIdentity::NormalizeAccount;
    using ReadbackIdentity::NormalizeFacts;

    // Accepted spellings.
    Check(NormalizeAccount("rbreader@localhost") == Q, "unquoted CURRENT_USER form");
    Check(NormalizeAccount(Q) == Q, "quoted grantee form");
    Check(NormalizeAccount("rb_reader-2@127.0.0.1") == "'rb_reader-2'@'127.0.0.1'", "underscore user, IPv4 host");
    Check(NormalizeAccount("'r'@'::1'") == "'r'@'::1'", "IPv6 literal host");
    Check(NormalizeAccount(std::string(32, 'u') + "@h").has_value(), "32-byte user");

    // Refused spellings.
    for (std::string const& bad : std::vector<std::string>{
             "", "@", "rbreader", "@localhost", "rbreader@", "''@'localhost'", "'rbreader'@''",
             "rb@reader@localhost", "'rb@reader'@'localhost'", "'rbreader'@'local'@'host'",
             "`rbreader`@`localhost`", "\"rbreader\"@\"localhost\"", "'rbreader'@localhost", "rbreader@'localhost'",
             "'rbreader'@'localhost'x", "x'rbreader'@'localhost'", "'rbreader'@'localhost", "'rbreader@localhost'",
             "'rb''reader'@'localhost'", "'rb\\'reader'@'localhost'", "rb\\reader@localhost",
             "rbreader@%", "'rbreader'@'%'", "rbreader@10.0.0.%", "rbreader@local_host", "rbreader@%.example",
             "rbreader@10.0.0.0/255.255.255.0", "rbreader@LOCALHOST", "rbreader@.localhost", "rbreader@localhost.",
             " rbreader@localhost", "rbreader@localhost ", "rbreader @localhost", "rbreader@localhost\n",
             std::string("rbreader\0x@localhost", 19), "rb\treader@localhost", "rbréader@localhost",
             "rb.reader@localhost", "rb$reader@localhost", std::string(33, 'u') + "@h",
             "u@" + std::string(256, 'h')})
        Check(!NormalizeAccount(bad).has_value(), "refused: " + bad);

    // The exact observed rows: refused as collected, LeastPrivilege once normalized.
    Check(ReadbackPrivilege::EvaluatePrivileges(Observed(), E).verdict == Verdict::Refused,
        "raw observed facts: CURRENT_USER spelling differs from the grantee spelling");
    auto normalized = NormalizeFacts(Observed());
    Check(normalized && *normalized->currentUser == Q, "normalized current user");
    Check(normalized && ReadbackPrivilege::EvaluatePrivileges(*normalized, E).verdict == Verdict::LeastPrivilege,
        "normalized observed facts are LeastPrivilege");

    // One bad identity anywhere refuses the whole set; nothing is silently dropped.
    auto spoof = [](auto mutate) {
        PrivilegeFacts f = Observed();
        mutate(f);
        return NormalizeFacts(std::move(f));
    };
    Check(!spoof([](PrivilegeFacts& f) { f.currentUser = "rbreader@%"; }), "wildcard current user refused");
    Check(!spoof([](PrivilegeFacts& f) { (*f.tableLevel)[1].grantee = "'rbreader'@'%'"; }),
        "wildcard-host grantee row refused");
    Check(!spoof([](PrivilegeFacts& f) { (*f.global)[0].grantee = "`rbreader`@`localhost`"; }),
        "SHOW GRANTS spelling refused");
    Check(!spoof([](PrivilegeFacts& f) {
        f.schemaLevel->push_back({"''@'localhost'", "probe", {}, {}, "SELECT", false});
    }),
        "anonymous grantee refused");

    // Another valid account still normalizes, and the evaluator then refuses it (no identity is merged).
    auto other = spoof([](PrivilegeFacts& f) { f.currentUser = "rbother@localhost"; });
    Check(other && ReadbackPrivilege::EvaluatePrivileges(*other, E).verdict == Verdict::Refused,
        "a different valid account is refused downstream");
    auto otherRow = spoof([](PrivilegeFacts& f) { (*f.tableLevel)[0].grantee = "'rbreader'@'127.0.0.1'"; });
    Check(otherRow && ReadbackPrivilege::EvaluatePrivileges(*otherRow, E).verdict == Verdict::Refused,
        "same user at another host is a different account");

    // Absent facts stay absent: normalization never manufactures completeness.
    auto partial = spoof([](PrivilegeFacts& f) { f.currentUser.reset(); f.anyProxyGrant.reset(); });
    Check(partial && !partial->currentUser && ReadbackPrivilege::EvaluatePrivileges(*partial, E).verdict ==
        Verdict::Unknown, "missing facts remain Unknown");

    std::cout << checks - failures << "/" << checks << " identity checks passed\n";
    return failures ? 1 : 0;
}
