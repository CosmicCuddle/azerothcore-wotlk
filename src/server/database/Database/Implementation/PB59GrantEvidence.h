#pragma once

#include "PB59CustodyBoot.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Grant-evidence handoff for the custody startup gate (#80 7311259341, 7311796204). It is dormant and pure, with
// no caller: no SQL, no grants, no connection and no clock. It turns one operator-collected grant-isolation record
// (the output of tests/pb59/grant_isolation_policy.py) into the GrantIsolation value that
// StartupSession::CheckGrantIsolation must return to InspectBeforeUpdates.
//
// Accepted is returned only when every one of these holds:
// - the record is well-formed and of the supported format (2);
// - it binds exactly to the expected store scope (installation, realm, restore epoch);
// - it names the same product and exact VERSION(), the same server identity (@@server_uuid), the same endpoint and
//   the same custody/character schema pair that the startup snapshot uses;
// - it names the same name-resolution profile the session observes: partial_revokes OFF and the same
//   lower_case_table_names (0, 1 or 2);
// - it names the same authenticated principal (the session's normalized CURRENT_USER, which the audit bound as
//   the custody writer), and the session observes no active role;
// - it echoes this startup's nonce, so evidence from an earlier startup, or a replay, never matches;
// - it was produced by the approved checker blob;
// - it is fresh (collected no later than now, and no older than the caller's bound, at most 15 minutes);
// - its security verdict is ACCEPTED.
//
// Trust boundary (CS01 #80 7313543529): the record is NOT authenticated. checker_blob identifies the checker's bytes;
// it does not prove who ran it. attestation_digest identifies the facts judged; Core cannot re-check them. Anyone
// who can write the record the session reads can forge one. Authenticity must come from the record's storage and
// delivery path (session side) or from an owner-approved signing scheme; neither is provided here.
// A well-formed, matching and fresh REFUSED is Refused. Everything else (missing, malformed, unknown, stale,
// future-dated, mismatched, or from another checker) is Unverified, so it is never Accepted.
//
// Operational readiness is a separate question and never affects GrantIsolation. Readiness() reports it only for
// an Accepted record, so READY always implies an accepted isolation decision.
namespace PB59::Custody::GrantEvidence
{
enum class Security { Accepted, Refused, Unknown };
enum class Readiness { Ready, NotReady, Unknown };

inline constexpr std::uint32_t RecordFormat = 2;
// Hard cap on the caller's freshness bound. Evidence must also carry this startup's nonce, so the age bound only
// limits how long one startup may wait between the audit and the snapshot.
inline constexpr std::uint64_t MaximumAgeSeconds = 15 * 60;

// One record, field for field as the checker emits it. Times are Unix seconds.
struct Record
{
    std::uint32_t format = 0;
    StoreScope scope;
    std::string product;          // "mysql"
    std::string version;          // exact VERSION(), e.g. "8.0.46-0ubuntu0.24.04.5"
    std::string serverUuid;       // @@server_uuid, canonical lower-case 8-4-4-4-12
    std::string endpoint;         // absolute Unix socket path the audit connected to
    std::string custodySchema;    // e.g. "acore_pb59_custody"
    std::string characterSchema;  // e.g. "acore_characters"
    std::string checkerBlob;      // 40-hex git blob of the checker that produced the verdicts
    bool partialRevokes = true;   // @@partial_revokes as audited; only OFF is supported
    std::int32_t lowerCaseTableNames = -1; // @@lower_case_table_names as audited: 0, 1 or 2
    std::string principal;        // the audited writer account, normalized 'user'@'host'
    std::string startupNonce;     // 32 lower hex, issued by the startup session for this audit
    std::string attestationDigest; // 64 lower hex: SHA-256 of the canonical attestation that was judged
    std::uint64_t collectedAt = 0;
    Security security = Security::Unknown;
    Readiness readiness = Readiness::Unknown;
};

// What the startup session itself observed or was configured with, on the connection the snapshot will use.
struct Expectation
{
    StoreScope scope;
    std::string_view product;
    std::string_view version;
    std::string_view serverUuid;
    std::string_view endpoint;
    std::string_view custodySchema;
    std::string_view characterSchema;
    std::string_view checkerBlob;   // the reviewed checker blob
    bool partialRevokes = true;     // observed @@partial_revokes
    std::int32_t lowerCaseTableNames = -1; // observed @@lower_case_table_names
    std::string_view principal;     // observed CURRENT_USER(), normalized 'user'@'host'
    bool activeRoleNone = false;    // observed CURRENT_ROLE() = 'NONE'
    std::string_view startupNonce;  // the nonce this startup issued
    std::uint64_t now = 0;          // Unix seconds, supplied by the caller
    std::uint64_t maxAgeSeconds = 0;
};

namespace Detail
{
[[nodiscard]] constexpr bool Printable(std::string_view text, std::size_t limit) noexcept
{
    if (text.empty() || text.size() > limit)
        return false;
    for (unsigned char c : text)
        if (c <= 32 || c >= 127)
            return false;
    return true;
}

[[nodiscard]] constexpr bool LowerHex(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

[[nodiscard]] constexpr bool Uuid(std::string_view text) noexcept
{
    if (text.size() != 36)
        return false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        bool const dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? text[i] != '-' : !LowerHex(text[i]))
            return false;
    }
    return true;
}

[[nodiscard]] constexpr bool HexOf(std::string_view text, std::size_t size) noexcept
{
    if (text.size() != size)
        return false;
    for (char c : text)
        if (!LowerHex(c))
            return false;
    return true;
}

[[nodiscard]] constexpr bool Blob(std::string_view text) noexcept
{
    return HexOf(text, 40);
}

[[nodiscard]] constexpr bool Nonce(std::string_view text) noexcept
{
    if (!HexOf(text, 32))
        return false;
    for (char c : text)
        if (c != '0')
            return true;
    return false;
}

// Normalized 'user'@'host' as PB59ReadbackIdentity.h produces it: user [A-Za-z0-9_-]{1,32}, host [a-z0-9.:-]{1,255}.
[[nodiscard]] constexpr bool Principal(std::string_view text) noexcept
{
    auto const separator = text.find("'@'");
    if (text.size() < 6 || text.front() != '\'' || text.back() != '\'' || separator == std::string_view::npos)
        return false;
    std::string_view const user = text.substr(1, separator - 1);
    std::string_view const host = text.substr(separator + 3, text.size() - separator - 4);
    if (user.empty() || user.size() > 32 || host.empty() || host.size() > 255)
        return false;
    for (char c : user)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    for (char c : host)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':'))
            return false;
    return true;
}

[[nodiscard]] constexpr bool Profile(bool partialRevokes, std::int32_t lowerCaseTableNames) noexcept
{
    return !partialRevokes && lowerCaseTableNames >= 0 && lowerCaseTableNames <= 2;
}

[[nodiscard]] constexpr bool Endpoint(std::string_view path) noexcept
{
    // Absolute, at most sun_path, no empty, "." or ".." component, no trailing slash, printable without spaces.
    if (!Printable(path, 107) || path.front() != '/' || path.back() == '/')
        return false;
    std::size_t start = 1;
    while (start <= path.size())
    {
        std::size_t end = path.find('/', start);
        if (end == std::string_view::npos)
            end = path.size();
        std::string_view const part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        start = end + 1;
    }
    return true;
}

[[nodiscard]] constexpr bool Schema(std::string_view name) noexcept
{
    // A literal database name from [A-Za-z0-9_$]: '%', '\' and quotes are refused. '_' is legal in a literal name
    // and is only ever compared for exact equality here, never as a pattern.
    if (name.empty() || name.size() > 64)
        return false;
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$'))
            return false;
    return true;
}

[[nodiscard]] constexpr bool KnownSecurity(Security s) noexcept
{
    return s == Security::Accepted || s == Security::Refused || s == Security::Unknown;
}

[[nodiscard]] constexpr bool KnownReadiness(Readiness r) noexcept
{
    return r == Readiness::Ready || r == Readiness::NotReady || r == Readiness::Unknown;
}

[[nodiscard]] inline bool ValidExpectation(Expectation const& e) noexcept
{
    return e.scope.Valid() && Printable(e.product, 32) && Printable(e.version, 64) && Uuid(e.serverUuid) &&
        Endpoint(e.endpoint) && Schema(e.custodySchema) && Schema(e.characterSchema) &&
        e.custodySchema != e.characterSchema && Blob(e.checkerBlob) &&
        Profile(e.partialRevokes, e.lowerCaseTableNames) && Principal(e.principal) && e.activeRoleNone &&
        Nonce(e.startupNonce) && e.now != 0 && e.maxAgeSeconds != 0 && e.maxAgeSeconds <= MaximumAgeSeconds;
}

[[nodiscard]] inline bool WellFormed(Record const& r) noexcept
{
    if (r.format != RecordFormat || !r.scope.Valid() || !Printable(r.product, 32) || !Printable(r.version, 64) ||
        !Uuid(r.serverUuid) || !Endpoint(r.endpoint) || !Schema(r.custodySchema) ||
        !Schema(r.characterSchema) || r.custodySchema == r.characterSchema || !Blob(r.checkerBlob) ||
        !Profile(r.partialRevokes, r.lowerCaseTableNames) || !Principal(r.principal) || !Nonce(r.startupNonce) ||
        !HexOf(r.attestationDigest, 64) || r.collectedAt == 0 || !KnownSecurity(r.security) ||
        !KnownReadiness(r.readiness))
        return false;
    // The checker's invariant: READY implies ACCEPTED. A record that breaks it is not trusted at all.
    return r.readiness != Readiness::Ready || r.security == Security::Accepted;
}

[[nodiscard]] inline bool Bound(Record const& r, Expectation const& e) noexcept
{
    return r.scope == e.scope && r.product == e.product && r.version == e.version && r.serverUuid == e.serverUuid &&
        r.endpoint == e.endpoint && r.custodySchema == e.custodySchema &&
        r.characterSchema == e.characterSchema && r.checkerBlob == e.checkerBlob &&
        r.partialRevokes == e.partialRevokes && r.lowerCaseTableNames == e.lowerCaseTableNames &&
        r.principal == e.principal && r.startupNonce == e.startupNonce;
}

[[nodiscard]] constexpr bool Fresh(std::uint64_t collectedAt, std::uint64_t now, std::uint64_t maxAge) noexcept
{
    return collectedAt <= now && now - collectedAt <= maxAge;
}
}

// The value CheckGrantIsolation(scope) returns. Readiness is never consulted.
[[nodiscard]] inline GrantIsolation Decide(std::optional<Record> const& record, Expectation const& expected) noexcept
{
    using namespace Detail;
    if (!ValidExpectation(expected) || !record || !WellFormed(*record) || !Bound(*record, expected) ||
        !Fresh(record->collectedAt, expected.now, expected.maxAgeSeconds))
        return GrantIsolation::Unverified;
    switch (record->security)
    {
        case Security::Accepted:
            return GrantIsolation::Accepted;
        case Security::Refused:
            return GrantIsolation::Refused;
        default:
            return GrantIsolation::Unverified;
    }
}

// Operational readiness, separate from isolation: Unknown unless the same record is Accepted by Decide.
[[nodiscard]] inline Readiness ReadinessOf(std::optional<Record> const& record, Expectation const& expected) noexcept
{
    if (Decide(record, expected) != GrantIsolation::Accepted)
        return Readiness::Unknown;
    return record->readiness;
}
}
