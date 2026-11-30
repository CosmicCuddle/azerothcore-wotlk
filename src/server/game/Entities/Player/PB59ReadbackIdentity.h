#pragma once

#include "PB59ReadbackPrivilegeEvidence.h"

#include <optional>
#include <string>
#include <string_view>

// Collector-side identity normalization for U6 (#80 7281538815). It is pure: no SQL, grants or credentials, and it
// has no caller. It grants no authority: it only puts the two observed spellings of one account into a single form
// before EvaluatePrivileges compares them. Observed on MySQL 8.0.46, 30 Nov:
//   CURRENT_USER()                   -> rbreader@localhost        (unquoted)
//   information_schema ... GRANTEE   -> 'rbreader'@'localhost'    (single-quoted)
// Both become 'rbreader'@'localhost'. Anything that could make two different accounts look alike is refused:
// - any other quoting (backticks, double quotes) or mixed quoting;
// - escapes, embedded quotes, a second '@', whitespace or control bytes;
// - an anonymous (empty) user, or an empty host;
// - wildcard or pattern hosts (% _ /), and upper-case hosts (MySQL compares host names case-insensitively);
// - names outside a conservative character set, or longer than MySQL's limits (user 32, host 255).
namespace PB59::Recovery::ReadbackIdentity
{
namespace Detail
{
[[nodiscard]] constexpr bool UserChar(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

[[nodiscard]] constexpr bool HostChar(char c) noexcept
{
    // Lower-case DNS names, IPv4 and IPv6 literals. No wildcard (% _), netmask (/) or upper case.
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':';
}

[[nodiscard]] constexpr bool ValidUser(std::string_view user) noexcept
{
    if (user.empty() || user.size() > 32)
        return false;
    for (char c : user)
        if (!UserChar(c))
            return false;
    return true;
}

[[nodiscard]] constexpr bool ValidHost(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 255 || host.front() == '.' || host.back() == '.')
        return false;
    for (char c : host)
        if (!HostChar(c))
            return false;
    return true;
}
}

// Canonical 'user'@'host', or nullopt if `text` is not exactly one of the two accepted forms.
[[nodiscard]] inline std::optional<std::string> NormalizeAccount(std::string_view text)
{
    using namespace Detail;
    std::string_view user, host;
    if (!text.empty() && text.front() == '\'')
    {
        // 'user'@'host': the accepted name characters contain no quote, so the first "'@'" is the separator.
        auto const separator = text.find("'@'");
        if (separator == std::string_view::npos || text.size() < separator + 4 || text.back() != '\'')
            return std::nullopt;
        user = text.substr(1, separator - 1);
        host = text.substr(separator + 3, text.size() - separator - 4);
    }
    else
    {
        auto const at = text.find('@');
        if (at == std::string_view::npos || text.find('@', at + 1) != std::string_view::npos)
            return std::nullopt;
        user = text.substr(0, at);
        host = text.substr(at + 1);
    }
    if (!ValidUser(user) || !ValidHost(host))
        return std::nullopt;
    return "'" + std::string(user) + "'@'" + std::string(host) + "'";
}

// The same facts with every present identity normalized, or nullopt if any present identity is refused. Absent
// facts stay absent (Unknown downstream). The collector reports a nullopt as Refused evidence, never as a pass.
[[nodiscard]] inline std::optional<ReadbackPrivilege::PrivilegeFacts> NormalizeFacts(
    ReadbackPrivilege::PrivilegeFacts facts)
{
    if (facts.currentUser)
    {
        auto normalized = NormalizeAccount(*facts.currentUser);
        if (!normalized)
            return std::nullopt;
        facts.currentUser = std::move(*normalized);
    }
    for (auto* rows : {&facts.global, &facts.schemaLevel, &facts.tableLevel, &facts.columnLevel})
        if (*rows)
            for (auto& row : **rows)
            {
                auto normalized = NormalizeAccount(row.grantee);
                if (!normalized)
                    return std::nullopt;
                row.grantee = std::move(*normalized);
            }
    return facts;
}
}
