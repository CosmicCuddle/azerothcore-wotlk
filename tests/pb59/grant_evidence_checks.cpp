// Synthetic checks for PB59GrantEvidence.h (#80 7311796204). No database, SQL, grants, connection or clock.
// Build (one line): g++ -std=c++20 -Wall -Wextra -Werror -Isrc/server/database/Database/Implementation
//                   tests/pb59/grant_evidence_checks.cpp
#include "PB59GrantEvidence.h"
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using namespace PB59::Custody;
using namespace PB59::Custody::GrantEvidence;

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

constexpr std::uint64_t Now = 1'764'590'400; // 1 Dec 2026 12:00 UTC
std::string const Version = "8.0.46-0ubuntu0.24.04.5";
std::string const Uuid = "3f2b9c1e-5a7d-11f0-9c2e-0242ac120002";
std::string const Socket = "/srv/pb59/pb59-mysql.T8oQnhz59g/run/mysqld.sock";
std::string const Blob = "a33468f56a89b35ae5d9637a1ef2b4a25f80c7a3";

StoreScope Scope()
{
    StoreScope s;
    s.installation = 7;
    s.realm = 1;
    s.epoch.fill(0);
    s.epoch[15] = 0x2a;
    return s;
}

Record Good()
{
    Record r;
    r.format = RecordFormat;
    r.scope = Scope();
    r.product = "mysql";
    r.version = Version;
    r.serverUuid = Uuid;
    r.endpoint = Socket;
    r.custodySchema = "acore_pb59_custody";
    r.characterSchema = "acore_characters";
    r.checkerBlob = Blob;
    r.collectedAt = Now - 60;
    r.security = Security::Accepted;
    r.readiness = Readiness::Ready;
    return r;
}

Expectation Expected()
{
    Expectation e;
    e.scope = Scope();
    e.product = "mysql";
    e.version = Version;
    e.serverUuid = Uuid;
    e.endpoint = Socket;
    e.custodySchema = "acore_pb59_custody";
    e.characterSchema = "acore_characters";
    e.checkerBlob = Blob;
    e.now = Now;
    e.maxAgeSeconds = 3600;
    return e;
}

GrantIsolation WithRecord(std::function<void(Record&)> const& change)
{
    Record r = Good();
    change(r);
    return Decide(r, Expected());
}

GrantIsolation WithExpectation(std::function<void(Expectation&)> const& change)
{
    Expectation e = Expected();
    change(e);
    return Decide(Good(), e);
}
}

int main()
{
    // Baseline and the two positive outcomes.
    Check(Decide(Good(), Expected()) == GrantIsolation::Accepted, "matching fresh ACCEPTED record");
    Check(ReadinessOf(Good(), Expected()) == Readiness::Ready, "readiness reported for an accepted record");
    Check(WithRecord([](Record& r) { r.security = Security::Refused; r.readiness = Readiness::NotReady; }) ==
        GrantIsolation::Refused, "matching fresh REFUSED record");
    Check(WithRecord([](Record& r) { r.security = Security::Unknown; r.readiness = Readiness::Unknown; }) ==
        GrantIsolation::Unverified, "UNKNOWN record");
    Check(Decide(std::nullopt, Expected()) == GrantIsolation::Unverified, "no record");

    // Readiness never changes the isolation decision.
    for (auto readiness : {Readiness::NotReady, Readiness::Unknown})
    {
        Record r = Good();
        r.readiness = readiness;
        Check(Decide(r, Expected()) == GrantIsolation::Accepted, "accepted isolation with a not-ready record");
        Check(ReadinessOf(r, Expected()) == readiness, "readiness passed through separately");
    }
    Check(WithRecord([](Record& r) { r.security = Security::Refused; }) == GrantIsolation::Unverified,
        "READY with REFUSED breaks the checker invariant: untrusted");
    {
        Record r = Good();
        r.security = Security::Refused;
        r.readiness = Readiness::NotReady;
        Check(ReadinessOf(r, Expected()) == Readiness::Unknown, "no readiness for a refused record");
    }

    // Mismatched binding: evidence about another installation, realm, epoch, build, server, endpoint, schema pair
    // or checker is never about this startup.
    std::vector<std::pair<std::string, std::function<void(Record&)>>> const mismatches{
        {"installation", [](Record& r) { r.scope.installation = 8; }},
        {"realm", [](Record& r) { r.scope.realm = 2; }},
        {"restore epoch", [](Record& r) { r.scope.epoch[15] = 0x2b; }},
        {"product", [](Record& r) { r.product = "mariadb"; }},
        {"version", [](Record& r) { r.version = "8.0.46"; }},
        {"server uuid", [](Record& r) { r.serverUuid = "3f2b9c1e-5a7d-11f0-9c2e-0242ac120003"; }},
        {"endpoint", [](Record& r) { r.endpoint = "/var/run/mysqld/mysqld.sock"; }},
        {"custody schema", [](Record& r) { r.custodySchema = "acore_custody"; }},
        {"character schema", [](Record& r) { r.characterSchema = "acore_characters2"; }},
        {"checker blob", [](Record& r) { r.checkerBlob = "6bc81d9f956be9b125c80a22cf9019e94aab3016"; }},
    };
    for (auto const& [what, change] : mismatches)
    {
        Check(WithRecord(change) == GrantIsolation::Unverified, "accepted but mismatched " + what);
        Check(WithRecord([&](Record& r) { change(r); r.security = Security::Refused; r.readiness =
            Readiness::NotReady; }) == GrantIsolation::Unverified, "refused but mismatched " + what);
    }

    // Freshness: stale, future-dated, boundary.
    Check(WithRecord([](Record& r) { r.collectedAt = Now - 3601; }) == GrantIsolation::Unverified, "stale");
    Check(WithRecord([](Record& r) { r.collectedAt = Now - 3600; }) == GrantIsolation::Accepted, "exactly max age");
    Check(WithRecord([](Record& r) { r.collectedAt = Now + 1; }) == GrantIsolation::Unverified, "future-dated");
    Check(WithRecord([](Record& r) { r.collectedAt = Now; }) == GrantIsolation::Accepted, "collected now");
    Check(WithRecord([](Record& r) { r.collectedAt = Now - 7200; r.security = Security::Refused;
        r.readiness = Readiness::NotReady; }) == GrantIsolation::Unverified, "stale refusal is not current");

    // Malformed records.
    std::vector<std::pair<std::string, std::function<void(Record&)>>> const malformed{
        {"format 0", [](Record& r) { r.format = 0; }},
        {"format 2", [](Record& r) { r.format = 2; }},
        {"invalid scope", [](Record& r) { r.scope.installation = 0; }},
        {"zero epoch", [](Record& r) { r.scope.epoch.fill(0); }},
        {"realm 256", [](Record& r) { r.scope.realm = 256; }},
        {"empty product", [](Record& r) { r.product.clear(); }},
        {"spaced version", [](Record& r) { r.version = "8.0.46 "; }},
        {"control in version", [](Record& r) { r.version = "8.0.46\n"; }},
        {"upper-case uuid", [](Record& r) { r.serverUuid = "3F2B9C1E-5A7D-11F0-9C2E-0242AC120002"; }},
        {"short uuid", [](Record& r) { r.serverUuid = "3f2b9c1e"; }},
        {"relative endpoint", [](Record& r) { r.endpoint = "run/mysqld.sock"; }},
        {"dot-dot endpoint", [](Record& r) { r.endpoint = "/srv/../run/mysqld.sock"; }},
        {"trailing slash", [](Record& r) { r.endpoint = "/srv/pb59/"; }},
        {"double slash", [](Record& r) { r.endpoint = "/srv//mysqld.sock"; }},
        {"long endpoint", [](Record& r) { r.endpoint = "/" + std::string(107, 'a'); }},
        {"wildcard schema", [](Record& r) { r.custodySchema = "acore%"; }},
        {"escaped schema", [](Record& r) { r.custodySchema = "acore\\_pb59_custody"; }},
        {"quoted schema", [](Record& r) { r.custodySchema = "`acore_pb59_custody`"; }},
        {"same schema twice", [](Record& r) { r.characterSchema = r.custodySchema; }},
        {"short blob", [](Record& r) { r.checkerBlob = "a33468f5"; }},
        {"upper blob", [](Record& r) { r.checkerBlob = "A33468F56A89B35AE5D9637A1EF2B4A25F80C7A3"; }},
        {"zero time", [](Record& r) { r.collectedAt = 0; }},
        {"bad security enum", [](Record& r) { r.security = static_cast<Security>(7); }},
        {"bad readiness enum", [](Record& r) { r.readiness = static_cast<Readiness>(7); }},
    };
    for (auto const& [what, change] : malformed)
        Check(WithRecord(change) == GrantIsolation::Unverified, "malformed record: " + what);

    // The same malformed value on both sides still never matches: validation is not delegated to equality.
    std::vector<std::pair<std::string, std::string>> const pairedEndpoints{
        {"dot-dot", "/srv/../run/mysqld.sock"}, {"dot", "/srv/./mysqld.sock"}};
    for (auto const& [what, bad] : pairedEndpoints)
    {
        Record r = Good();
        r.endpoint = bad;
        Expectation e = Expected();
        e.endpoint = r.endpoint;
        Check(Decide(r, e) == GrantIsolation::Unverified, "paired malformed endpoint: " + what);
    }
    {
        Record r = Good();
        r.serverUuid = "3F2B9C1E-5A7D-11F0-9C2E-0242AC120002";
        Expectation e = Expected();
        e.serverUuid = r.serverUuid;
        Check(Decide(r, e) == GrantIsolation::Unverified, "paired upper-case uuid");
    }
    {
        Record r = Good();
        r.custodySchema = "acore%";
        Expectation e = Expected();
        e.custodySchema = r.custodySchema;
        Check(Decide(r, e) == GrantIsolation::Unverified, "paired wildcard schema");
    }
    {
        Record r = Good();
        r.version = "8.0.46 build";
        Expectation e = Expected();
        e.version = r.version;
        Check(Decide(r, e) == GrantIsolation::Unverified, "paired version with a space");
    }

    // An invalid expectation never accepts, even with a matching record.
    std::vector<std::pair<std::string, std::function<void(Expectation&)>>> const badExpectations{
        {"invalid scope", [](Expectation& e) { e.scope = StoreScope{}; }},
        {"no clock", [](Expectation& e) { e.now = 0; }},
        {"no max age", [](Expectation& e) { e.maxAgeSeconds = 0; }},
        {"max age over a day", [](Expectation& e) { e.maxAgeSeconds = MaximumAgeSeconds + 1; }},
        {"no checker", [](Expectation& e) { e.checkerBlob = {}; }},
        {"no endpoint", [](Expectation& e) { e.endpoint = {}; }},
        {"no uuid", [](Expectation& e) { e.serverUuid = {}; }},
        {"same schema", [](Expectation& e) { e.characterSchema = e.custodySchema; }},
        {"no version", [](Expectation& e) { e.version = {}; }},
    };
    for (auto const& [what, change] : badExpectations)
        Check(WithExpectation(change) == GrantIsolation::Unverified, "invalid expectation: " + what);
    Check(WithExpectation([](Expectation& e) { e.maxAgeSeconds = MaximumAgeSeconds; }) == GrantIsolation::Accepted,
        "max age of exactly one day");

    // The handoff never returns Accepted for anything but the exact baseline shape: exhaust security x readiness.
    for (auto s : {Security::Accepted, Security::Refused, Security::Unknown})
        for (auto r : {Readiness::Ready, Readiness::NotReady, Readiness::Unknown})
        {
            Record rec = Good();
            rec.security = s;
            rec.readiness = r;
            GrantIsolation const d = Decide(rec, Expected());
            Check((d == GrantIsolation::Accepted) == (s == Security::Accepted), "Accepted iff ACCEPTED");
            Check(d != GrantIsolation::Refused || s == Security::Refused, "Refused only from REFUSED");
        }

    std::cout << checks - failures << "/" << checks << " grant-evidence checks passed\n";
    return failures ? 1 : 0;
}
