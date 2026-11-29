#pragma once

#include "PB59ExecuteMetadataQueries.h"
#include "PB59ReadbackConnectionSetup.h"

namespace PB59::Recovery::ReadbackWire
{
// Explicit, externally reviewed local fixture/session settings. The socket
// path and account strings must come from trusted configuration, not the
// database being inspected. Password is borrowed; never logged or copied here.
struct LocalReadbackSettings
{
    std::string const& socket;
    std::string const& user;
    std::string const& password;
    std::string const& schema;
    std::string_view effectiveAccount, loginAccount;
    unsigned int timeoutSeconds;
};
namespace SessionIdentityDetail
{
inline bool ValidText(std::string_view text, std::size_t limit) noexcept
{
    if (text.empty() || text.size() > limit)
        return false;
    for (unsigned char c : text)
        if (c < 32 || c == 127)
            return false;
    return true;
}
inline bool ValidAccount(std::string_view user, std::string_view account) noexcept
{
    if (!ValidText(account, 256) || !account.starts_with(user))
        return false;
    account.remove_prefix(user.size());
    return account.size() > 1 && account.front() == '@' && account.substr(1).find('@') == std::string_view::npos;
}
inline bool ValidUser(std::string_view user) noexcept
{
    if (!ValidText(user, 32))
        return false;
    for (unsigned char c : user)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
    return true;
}
inline bool ValidSettings(LocalReadbackSettings const& s) noexcept
{
    // Conservative Linux pathname policy; not socket ownership/peer proof.
    return ValidText(s.socket, 107) && s.socket.size() > 1 && s.socket.front() == '/' &&
        ValidUser(s.user) && ValidText(s.password, 4096) && ValidText(s.schema, 256) &&
        ValidAccount(s.user, s.effectiveAccount) && ValidAccount(s.user, s.loginAccount) &&
        s.timeoutSeconds > 0 && s.timeoutSeconds <= 60;
}
inline constexpr std::array IdentityProjection{
    MetadataProjection{"schema_name", 256}, MetadataProjection{"effective_account", 256},
    MetadataProjection{"login_account", 256}, MetadataProjection{"connection_id", 20}};
inline constexpr std::string_view IdentitySQL =
    "SELECT SUBSTRING(CAST(DATABASE() AS BINARY),1,257) AS `schema_name`,"
    "SUBSTRING(CAST(CURRENT_USER() AS BINARY),1,257) AS `effective_account`,"
    "SUBSTRING(CAST(USER() AS BINARY),1,257) AS `login_account`,"
    "SUBSTRING(CAST(CONNECTION_ID() AS BINARY),1,21) AS `connection_id`";
// Observed SQL identity is only a consistency check after externally trusted
// endpoint selection. A malicious server can fabricate every field here.
[[nodiscard]] inline bool MatchesIdentity(MYSQL* connection, unsigned long thread,
    LocalReadbackSettings const& settings) noexcept
{
    try
    {
        auto captured = MetadataExecutionDetail::Capture(connection, thread, std::string(IdentitySQL), IdentityProjection, 1);
        if (!captured)
            return false;
        auto rows = captured->Take();
        if (!rows || rows->size() != 1)
            return false;
        auto const& row = rows->front();
        char buffer[20];
        auto decimal = std::to_chars(buffer, buffer + sizeof(buffer), thread);
        return decimal.ec == std::errc{} && row[0] && *row[0] == settings.schema &&
            row[1] && *row[1] == settings.effectiveAccount && row[2] && *row[2] == settings.loginAccount &&
            row[3] && *row[3] == std::string_view(buffer, decimal.ptr) &&
            QueryExecutionDetail::SameConnection(connection, thread);
    }
    catch (...)
    {
        return false;
    }
}
struct LocalSession
{
    OwnedReadbackConnection connection;
    unsigned long thread;
};
// Internal owner: exact identity established on the original connection ID.
// Socket peer trust and least privilege remain independent prerequisites.
[[nodiscard]] inline std::optional<LocalSession> Open(LocalReadbackSettings const& settings) noexcept
{
    if (!ValidSettings(settings))
        return std::nullopt;
    auto owned = PrepareLocalReadbackConnection(settings.timeoutSeconds);
    if (!owned)
        return std::nullopt;
    auto* handle = owned.get();
    if (mysql_real_connect(handle, "localhost", settings.user.c_str(), settings.password.c_str(),
            settings.schema.c_str(), 0, settings.socket.c_str(), 0) != handle)
        return std::nullopt;
    auto thread = mysql_thread_id(handle);
    if (!MatchesIdentity(handle, thread, settings))
        return std::nullopt;
    return LocalSession{std::move(owned), thread};
}
}
// Dormant diagnostic; never called by live inventory recovery. Only the
// approved local endpoint may be supplied. This does not authenticate the OS
// socket peer, prove least privilege or freeze schema changes. No connection
// escapes the call; no release or retry authority. No fallback to TCP.
[[nodiscard]] inline bool InspectLocalReadbackSession(LocalReadbackSettings const& settings) noexcept
{
    auto session = SessionIdentityDetail::Open(settings);
    return session && InspectDedicatedReadbackMetadata(std::move(session->connection), session->thread, settings.schema);
}
}
