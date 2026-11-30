#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Dormant, pure evidence policy for a Unix-socket readback endpoint (U1-U5, coordination #80 7258556032).
// It evaluates *records* (lstat-like path facts, and a peer-credential record) supplied by a caller. It performs
// no file-system access, no socket connect, no /proc access and no credential handling, and has no runtime caller.
//
// The verdict is evidence consistency only:
// - Path checks run before a connect and narrow, but cannot close, a replacement race (TOCTOU).
// - The peer check is post-handshake: it is not server authentication before credentials are offered.
// - Trusted never grants release, retry or custody authority.
// Unknown or missing evidence is never Trusted.
namespace PB59::Recovery::ReadbackEndpoint
{
enum class Verdict { Trusted, Refused, Unknown };

struct Finding
{
    Verdict verdict;
    std::string_view reason;
};

enum class FileKind { Directory, Symlink, Socket, Other };

// One lstat-like record per absolute path prefix ("/", "/run", "/run/mysqld", ...). `known == false` means the
// fact could not be read (permission, race, missing), which is Unknown, never a pass.
struct PathRecord
{
    std::string path;
    bool known = false;
    FileKind kind = FileKind::Other;
    std::uint32_t uid = 0;
    std::uint32_t mode = 0; // permission bits
    std::string linkTarget; // symlinks only, exactly as readlink returns it
};

// An explicitly reviewed alias of one whole leading component chain, e.g. {"/var/run", "/run"}. The link itself must
// be a root-owned symlink whose target is exactly `target`; there is no chained or relative alias resolution.
struct Alias
{
    std::string_view link, target;
};

struct PathPolicy
{
    std::uint32_t serverUid;
    std::span<Alias const> aliases;
};

namespace EndpointDetail
{
inline constexpr std::size_t SocketPathLimit = 107; // sun_path minus terminator

[[nodiscard]] inline std::optional<std::vector<std::string_view>> Components(std::string_view path) noexcept
{
    if (path.size() < 2 || path.size() > SocketPathLimit || path.front() != '/' || path.back() == '/')
        return std::nullopt;
    for (unsigned char c : path)
        if (c < 32 || c == 127)
            return std::nullopt;
    std::vector<std::string_view> parts;
    std::size_t start = 1;
    while (start <= path.size())
    {
        std::size_t end = path.find('/', start);
        if (end == std::string_view::npos)
            end = path.size();
        std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..")
            return std::nullopt;
        parts.push_back(part);
        start = end + 1;
    }
    return parts;
}

// "/", "/a", "/a/b", ... for an already validated absolute path.
[[nodiscard]] inline std::vector<std::string> Prefixes(std::vector<std::string_view> const& parts)
{
    std::vector<std::string> prefixes{"/"};
    std::string current;
    for (auto part : parts)
    {
        current += '/';
        current += part;
        prefixes.push_back(current);
    }
    return prefixes;
}

[[nodiscard]] inline PathRecord const* Find(std::span<PathRecord const> records, std::string_view path,
    bool& duplicate) noexcept
{
    PathRecord const* found = nullptr;
    for (auto const& record : records)
        if (record.path == path)
        {
            if (found)
                duplicate = true;
            found = &record;
        }
    return found;
}

[[nodiscard]] inline bool StartsWithComponent(std::string_view path, std::string_view prefix) noexcept
{
    return path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/';
}

[[nodiscard]] inline bool TrustedDirectory(PathRecord const& r, std::uint32_t serverUid) noexcept
{
    return r.kind == FileKind::Directory && (r.uid == 0 || r.uid == serverUid) && (r.mode & 022) == 0;
}

// Evaluate the directory chain for `prefixes` (all must be trusted directories), optionally ending in a final entry
// checked by `last`.
[[nodiscard]] inline bool Related(std::string_view a, std::string_view b) noexcept
{
    return a == b || StartsWithComponent(a, b) || StartsWithComponent(b, a);
}

// The whole alias set is checked before any path is resolved, so the verdict never depends on alias order:
// every link and target canonical; no two links are equal or nested
// (overlap, duplicate or conflicting definitions); and no target is on, under or above any link, its own
// included (chains and self-nesting).
[[nodiscard]] inline bool ValidAliasSet(std::span<Alias const> aliases) noexcept
{
    for (std::size_t i = 0; i < aliases.size(); ++i)
    {
        auto const& a = aliases[i];
        if (!Components(a.link) || !Components(a.target))
            return false;
        for (std::size_t j = 0; j < aliases.size(); ++j)
        {
            if (i != j && Related(a.link, aliases[j].link))
                return false;
            if (Related(a.target, aliases[j].link))
                return false;
        }
    }
    return true;
}

template<typename Last>
[[nodiscard]] Finding Chain(std::span<PathRecord const> records, std::vector<std::string> const& prefixes,
    std::uint32_t serverUid, Last const& last)
{
    for (std::size_t i = 0; i < prefixes.size(); ++i)
    {
        bool duplicate = false;
        PathRecord const* r = Find(records, prefixes[i], duplicate);
        if (duplicate)
            return {Verdict::Refused, "duplicate path record"};
        if (!r || !r->known)
            return {Verdict::Unknown, "path evidence missing"};
        if (i + 1 == prefixes.size())
            return last(*r);
        if (!TrustedDirectory(*r, serverUid))
            return {Verdict::Refused, "untrusted directory in socket path"};
    }
    return {Verdict::Unknown, "path evidence missing"};
}
}

// U1-U4: the configured socket path, its directories, an optional reviewed alias, and the socket entry.
[[nodiscard]] inline Finding EvaluateSocketPath(std::string_view configured, std::span<PathRecord const> records,
    PathPolicy const& policy)
{
    using namespace EndpointDetail;
    auto parts = Components(configured);
    if (!parts)
        return {Verdict::Refused, "socket path not a canonical absolute path"};
    if (!ValidAliasSet(policy.aliases))
        return {Verdict::Refused, "ambiguous or invalid alias policy"};
    std::string canonical(configured);
    for (auto const& alias : policy.aliases)
    {
        if (!StartsWithComponent(configured, alias.link))
            continue;
        auto linkParts = Components(alias.link);
        auto targetParts = Components(alias.target);
        if (!linkParts || !targetParts)
            return {Verdict::Refused, "alias not canonical"};
        // The alias link: trusted parents, then a root-owned symlink with exactly the reviewed target.
        Finding link = Chain(records, Prefixes(*linkParts), policy.serverUid, [&](PathRecord const& r) -> Finding {
            if (r.kind != FileKind::Symlink || r.uid != 0 || r.linkTarget != alias.target)
                return {Verdict::Refused, "alias link is not the reviewed root-owned symlink"};
            return {Verdict::Trusted, ""};
        });
        if (link.verdict != Verdict::Trusted)
            return link;
        canonical = std::string(alias.target) + std::string(configured.substr(alias.link.size()));
        break;
    }
    auto canonicalParts = Components(canonical);
    if (!canonicalParts)
        return {Verdict::Refused, "resolved socket path not canonical"};
    return Chain(records, Prefixes(*canonicalParts), policy.serverUid, [&](PathRecord const& r) -> Finding {
        if (r.kind == FileKind::Symlink)
            return {Verdict::Refused, "socket entry is a symlink"};
        if (r.kind != FileKind::Socket)
            return {Verdict::Refused, "socket entry is not a socket"};
        if (r.uid != policy.serverUid)
            return {Verdict::Refused, "socket not owned by the server account"};
        return {Verdict::Trusted, ""};
    });
}

// U5: a post-handshake peer-credential record (for example SO_PEERCRED plus process facts gathered by a reviewed
// collector). Every expected field must be present; each observed field may be unknown.
struct PeerExpectation
{
    std::uint32_t uid;
    std::uint32_t pid;
    std::uint64_t startTime;
    std::string_view executable;
};

struct PeerRecord
{
    std::optional<std::uint32_t> uid, pid;
    std::optional<std::uint64_t> startTime;
    std::optional<std::string> executable;
};

[[nodiscard]] inline Finding EvaluatePeer(PeerRecord const& peer, PeerExpectation const& expected) noexcept
{
    if (!expected.pid || !expected.startTime || expected.executable.empty() || expected.executable.front() != '/')
        return {Verdict::Refused, "peer expectation incomplete"};
    // Observed mismatches refuse first; missing facts only then make the result unknown.
    if (peer.uid && *peer.uid != expected.uid)
        return {Verdict::Refused, "peer uid mismatch"};
    if (peer.pid && *peer.pid != expected.pid)
        return {Verdict::Refused, "peer pid mismatch"};
    if (peer.startTime && *peer.startTime != expected.startTime)
        return {Verdict::Refused, "peer start time mismatch (PID reuse)"};
    if (peer.executable && *peer.executable != expected.executable)
        return {Verdict::Refused, "peer executable mismatch"};
    if (!peer.uid || !peer.pid || !peer.startTime || !peer.executable)
        return {Verdict::Unknown, "peer evidence missing"};
    return {Verdict::Trusted, ""};
}

// Refused dominates Unknown, which dominates Trusted.
[[nodiscard]] inline Finding Combine(Finding path, Finding peer) noexcept
{
    if (path.verdict == Verdict::Refused)
        return path;
    if (peer.verdict == Verdict::Refused)
        return peer;
    if (path.verdict == Verdict::Unknown)
        return path;
    if (peer.verdict == Verdict::Unknown)
        return peer;
    return {Verdict::Trusted, ""};
}
}
