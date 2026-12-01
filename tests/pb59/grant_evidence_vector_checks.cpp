// Format-2 cross-language vectors for PB59GrantEvidence.h (#80 7315402908). No database, SQL, grants or clock.
// The vectors (grant_evidence_vectors.inc / .json) are generated on #151 by tests/pb59/grant_evidence_vectors.py
// from the real handoff (challenge -> isolated audit -> sealed delivery -> accept); this file only replays them.
// Build (one line): g++ -std=c++20 -Wall -Wextra -Werror -Isrc/server/database/Database/Implementation
//                   tests/pb59/grant_evidence_vector_checks.cpp
#include "PB59GrantEvidence.h"
#include <array>
#include <iostream>
#include <string>

using namespace PB59::Custody;
using namespace PB59::Custody::GrantEvidence;

namespace
{
using Epoch = std::array<std::uint8_t, 16>;

Record Rec(std::uint32_t format, std::uint64_t installation, std::uint32_t realm, Epoch epoch, char const* product,
    char const* version, char const* uuid, char const* endpoint, char const* custody, char const* character,
    char const* blob, bool partialRevokes, std::int32_t lctn, char const* principal, char const* nonce,
    char const* digest, std::uint64_t collectedAt, Security security, Readiness readiness)
{
    Record r;
    r.format = format;
    r.scope.installation = installation;
    r.scope.realm = realm;
    r.scope.epoch = epoch;
    r.product = product;
    r.version = version;
    r.serverUuid = uuid;
    r.endpoint = endpoint;
    r.custodySchema = custody;
    r.characterSchema = character;
    r.checkerBlob = blob;
    r.partialRevokes = partialRevokes;
    r.lowerCaseTableNames = lctn;
    r.principal = principal;
    r.startupNonce = nonce;
    r.attestationDigest = digest;
    r.collectedAt = collectedAt;
    r.security = security;
    r.readiness = readiness;
    return r;
}

Expectation Exp(std::uint64_t installation, std::uint32_t realm, Epoch epoch, char const* product,
    char const* version, char const* uuid, char const* endpoint, char const* custody, char const* character,
    char const* blob, bool partialRevokes, std::int32_t lctn, char const* principal, bool activeRoleNone,
    char const* nonce, std::uint64_t now, std::uint64_t maxAge)
{
    Expectation e;
    e.scope.installation = installation;
    e.scope.realm = realm;
    e.scope.epoch = epoch;
    e.product = product;
    e.version = version;
    e.serverUuid = uuid;
    e.endpoint = endpoint;
    e.custodySchema = custody;
    e.characterSchema = character;
    e.checkerBlob = blob;
    e.partialRevokes = partialRevokes;
    e.lowerCaseTableNames = lctn;
    e.principal = principal;
    e.activeRoleNone = activeRoleNone;
    e.startupNonce = nonce;
    e.now = now;
    e.maxAgeSeconds = maxAge;
    return e;
}

struct Vector
{
    char const* name;
    Record record;
    Expectation expectation;
    GrantIsolation decision;
    Readiness readiness;
};
}

int main()
{
    Vector const vectors[] = {
#include "grant_evidence_vectors.inc"
    };
    int checks = 0, failures = 0, accepted = 0, refused = 0, unverified = 0;
    for (auto const& v : vectors)
    {
        GrantIsolation const d = Decide(v.record, v.expectation);
        Readiness const r = ReadinessOf(v.record, v.expectation);
        checks += 2;
        if (d != v.decision)
        {
            ++failures;
            std::cerr << "FAIL decision: " << v.name << "\n";
        }
        if (r != v.readiness)
        {
            ++failures;
            std::cerr << "FAIL readiness: " << v.name << "\n";
        }
        accepted += d == GrantIsolation::Accepted;
        refused += d == GrantIsolation::Refused;
        unverified += d == GrantIsolation::Unverified;
    }
    ++checks;
    if (!accepted || !refused || !unverified)
    {
        ++failures;
        std::cerr << "FAIL: vectors must cover Accepted, Refused and Unverified\n";
    }
    std::cout << checks - failures << "/" << checks << " vector checks passed (" << sizeof(vectors) / sizeof(*vectors)
              << " vectors: " << accepted << " accepted, " << refused << " refused, " << unverified
              << " unverified)\n";
    return failures ? 1 : 0;
}
