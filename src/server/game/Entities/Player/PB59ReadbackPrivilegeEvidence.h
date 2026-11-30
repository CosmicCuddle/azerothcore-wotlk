#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Dormant, pure U6 least-privilege evidence contract for the dedicated readback account (#80 7275221839).
// It judges *normalized privilege facts*; it never retrieves grants, runs SQL or holds credentials, and has no caller.
// The collector that would produce these facts is UNRESOLVED (see READBACK_PRIVILEGE_EVIDENCE.md):
// - `SHOW GRANTS` text differs between MySQL and MariaDB and is not parsed here;
// - role and proxy facts may be unreadable to a least-privileged account, and stay unknown.
// Facts gathered from a server that has not passed endpoint trust (PB59ReadbackEndpointEvidence.h) are only a
// consistency check: a fake server can fabricate all of them. Unknown or incomplete evidence never passes.
namespace PB59::Recovery::ReadbackPrivilege
{
enum class Verdict { LeastPrivilege, Refused, Unknown };

struct Finding
{
    Verdict verdict;
    std::string_view reason; // static text only; never echoes input
};

enum class Flavor { MySQL, MariaDB };

// One structured privilege row, as in information_schema USER_/SCHEMA_/TABLE_/COLUMN_PRIVILEGES.
// `privilege` is the PRIVILEGE_TYPE value, upper case.
struct PrivilegeRow
{
    std::string grantee;   // normalized 'user'@'host'
    std::string schema;    // empty for global rows
    std::string table;     // empty for global and schema rows
    std::string column;    // column rows only
    std::string privilege;
    bool grantable = false;
};

struct PrivilegeFacts
{
    std::optional<Flavor> flavor;
    std::optional<std::string> currentUser;            // CURRENT_USER(), normalized
    std::optional<std::vector<PrivilegeRow>> global, schemaLevel, tableLevel, columnLevel;
    std::optional<bool> anyRoleGranted;                // any role granted to the account (inherited privileges)
    std::optional<bool> anyRoleActive;                 // CURRENT_ROLE() not NONE/NULL
    std::optional<bool> anyProxyGrant;                 // GRANT PROXY in either direction
};

struct PrivilegeExpectation
{
    std::string_view account;                          // normalized 'user'@'host'
    std::string_view schema;
    std::array<std::string_view, 3> tables;            // character_inventory, item_instance, character_gifts
};

namespace PrivilegeDetail
{
// Refuse any fact text that carries authentication material, so it can't be compared, stored or reported.
[[nodiscard]] inline bool CarriesAuthMaterial(std::string_view text) noexcept
{
    // Whole words, case-insensitive: IDENTIFIED, PASSWORD, VIA, USING; an `AS '...'` clause; or a hash marker `*`.
    auto upper = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; };
    auto word = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; };
    std::string token;
    std::string previous;
    for (std::size_t i = 0; i <= text.size(); ++i)
    {
        char c = i < text.size() ? text[i] : ' ';
        if (c == '*')
            return true;
        if (word(c))
        {
            token += upper(c);
            continue;
        }
        if (!token.empty())
        {
            if (token == "IDENTIFIED" || token == "PASSWORD" || token == "VIA" || token == "USING")
                return true;
            previous = token;
            token.clear();
        }
        if (c == '\'' && previous == "AS")
            return true;
        if (c != ' ')
            previous.clear();
    }
    return false;
}

[[nodiscard]] inline bool CleanText(std::string_view text, std::size_t limit) noexcept
{
    if (text.size() > limit || CarriesAuthMaterial(text))
        return false;
    for (unsigned char c : text)
        if (c < 32 || c == 127)
            return false;
    return true;
}

[[nodiscard]] inline bool CleanRow(PrivilegeRow const& r) noexcept
{
    return CleanText(r.grantee, 300) && CleanText(r.schema, 64) && CleanText(r.table, 64) &&
        CleanText(r.column, 64) && CleanText(r.privilege, 64) && !r.privilege.empty();
}
}

[[nodiscard]] inline Finding EvaluatePrivileges(PrivilegeFacts const& f, PrivilegeExpectation const& e)
{
    using namespace PrivilegeDetail;
    if (!CleanText(e.account, 300) || e.account.empty() || !CleanText(e.schema, 64) || e.schema.empty())
        return {Verdict::Refused, "expectation incomplete"};
    for (std::size_t i = 0; i < e.tables.size(); ++i)
    {
        if (e.tables[i].empty() || !CleanText(e.tables[i], 64))
            return {Verdict::Refused, "expectation incomplete"};
        for (std::size_t j = 0; j < i; ++j)
            if (e.tables[i] == e.tables[j])
                return {Verdict::Refused, "expectation incomplete"};
    }

    // 1. Observed facts that refuse, checked before anything unknown can mask them.
    if (f.currentUser && (!CleanText(*f.currentUser, 300) || *f.currentUser != e.account))
        return {Verdict::Refused, "wrong account identity"};
    if (f.anyProxyGrant.value_or(false))
        return {Verdict::Refused, "proxy grant present"};
    if (f.anyRoleGranted.value_or(false) || f.anyRoleActive.value_or(false))
        return {Verdict::Refused, "role present (inherited privileges unknown)"};
    for (auto const* rows : {&f.global, &f.schemaLevel, &f.tableLevel, &f.columnLevel})
        if (*rows)
            for (auto const& r : **rows)
            {
                if (!CleanRow(r))
                    return {Verdict::Refused, "privilege fact malformed or carries authentication material"};
                if (r.grantee != e.account)
                    return {Verdict::Refused, "privilege fact for another grantee"};
                if (r.grantable)
                    return {Verdict::Refused, "grant option present"};
            }
    if (f.global)
        for (auto const& r : *f.global)
            if (r.privilege != "USAGE" || !r.schema.empty() || !r.table.empty() || !r.column.empty())
                return {Verdict::Refused, "global privilege beyond USAGE"};
    if (f.schemaLevel && !f.schemaLevel->empty())
        return {Verdict::Refused, "schema-level privilege present"};
    if (f.columnLevel && !f.columnLevel->empty())
        return {Verdict::Refused, "column-level privilege present"};
    if (f.tableLevel)
    {
        std::array<int, 3> seen{};
        for (auto const& r : *f.tableLevel)
        {
            if (r.schema != e.schema || r.privilege != "SELECT" || !r.column.empty())
                return {Verdict::Refused, "table privilege outside the exact three-table SELECT"};
            std::size_t i = 0;
            while (i < e.tables.size() && e.tables[i] != r.table)
                ++i;
            if (i == e.tables.size())
                return {Verdict::Refused, "table privilege outside the exact three-table SELECT"};
            if (++seen[i] > 1)
                return {Verdict::Refused, "duplicate table privilege fact"};
        }
        for (int count : seen)
            if (count != 1)
                return {Verdict::Refused, "required SELECT missing"};
    }

    // 2. Completeness: every fact must be known.
    if (!f.flavor || !f.currentUser || !f.global || !f.schemaLevel || !f.tableLevel || !f.columnLevel ||
        !f.anyRoleGranted || !f.anyRoleActive || !f.anyProxyGrant)
        return {Verdict::Unknown, "privilege evidence incomplete"};
    if (f.global->size() != 1)
        return {Verdict::Unknown, "global USAGE fact missing or repeated"};
    return {Verdict::LeastPrivilege, ""};
}
}
