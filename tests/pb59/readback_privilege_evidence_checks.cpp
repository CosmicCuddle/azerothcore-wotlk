// Synthetic checks for PB59ReadbackPrivilegeEvidence.h (U6). No database, SQL, grants or credentials.
// Build: g++ -std=c++20 -Wall -Wextra -Werror -Isrc/server/game/Entities/Player tests/pb59/readback_privilege_evidence_checks.cpp
#include "PB59ReadbackPrivilegeEvidence.h"
#include <iostream>
using namespace PB59::Recovery::ReadbackPrivilege;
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
std::string const A = "'agreadback'@'localhost'";
PrivilegeExpectation const E{A, "acore_characters", {"character_inventory", "item_instance", "character_gifts"}};
PrivilegeRow Row(std::string table, std::string priv = "SELECT", std::string schema = "acore_characters")
{
    return {A, std::move(schema), std::move(table), {}, std::move(priv), false};
}
PrivilegeFacts Good(Flavor flavor = Flavor::MySQL)
{
    PrivilegeFacts f;
    f.flavor = flavor;
    f.currentUser = A;
    f.global = std::vector<PrivilegeRow>{{A, {}, {}, {}, "USAGE", false}};
    f.schemaLevel = std::vector<PrivilegeRow>{};
    f.tableLevel = std::vector<PrivilegeRow>{Row("character_inventory"), Row("item_instance"), Row("character_gifts")};
    f.columnLevel = std::vector<PrivilegeRow>{};
    f.anyRoleGranted = false;
    f.anyRoleActive = false;
    f.anyProxyGrant = false;
    return f;
}
Verdict V(PrivilegeFacts const& f, PrivilegeExpectation const& e = E)
{
    return EvaluatePrivileges(f, e).verdict;
}
}

int main()
{
    Check(V(Good()) == Verdict::LeastPrivilege, "control: exact least privilege (MySQL)");
    Check(V(Good(Flavor::MariaDB)) == Verdict::LeastPrivilege, "control: exact least privilege (MariaDB)");

    // Wrong identity.
    auto f = Good();
    f.currentUser = "'agreadback'@'%'";
    Check(V(f) == Verdict::Refused, "wrong host part refused");
    f = Good();
    f.tableLevel->at(1).grantee = "'other'@'localhost'";
    Check(V(f) == Verdict::Refused, "fact for another grantee refused");

    // Global, schema, column and grant option.
    for (std::string priv : {"SELECT", "SUPER", "PROCESS", "FILE", "ALL PRIVILEGES", "SHOW DATABASES"})
    {
        f = Good();
        f.global->push_back({A, {}, {}, {}, priv, false});
        Check(V(f) == Verdict::Refused, "global privilege beyond USAGE refused");
    }
    f = Good();
    f.global->at(0).column = "durability";
    Check(V(f) == Verdict::Refused, "global row scoped to a column refused");
    f = Good();
    f.schemaLevel->push_back(Row("", "SELECT"));
    Check(V(f) == Verdict::Refused, "schema-level SELECT refused");
    f = Good();
    f.columnLevel->push_back({A, "acore_characters", "item_instance", "durability", "SELECT", false});
    Check(V(f) == Verdict::Refused, "column-level privilege refused");
    f = Good();
    f.tableLevel->at(0).grantable = true;
    Check(V(f) == Verdict::Refused, "grant option refused");
    f = Good();
    f.global->at(0).grantable = true;
    Check(V(f) == Verdict::Refused, "grant option on USAGE refused");

    // Exact three-table SELECT.
    for (std::string priv : {"INSERT", "UPDATE", "DELETE", "LOCK TABLES", "TRIGGER", "UNKNOWN_FUTURE_PRIV"})
    {
        f = Good();
        f.tableLevel->push_back(Row("item_instance", priv));
        Check(V(f) == Verdict::Refused, "extra or unknown table privilege refused");
    }
    f = Good();
    f.tableLevel->at(0).privilege = "INSERT";
    Check(V(f) == Verdict::Refused, "a required row with the wrong privilege refused");
    f = Good();
    f.tableLevel->push_back(Row("characters"));
    Check(V(f) == Verdict::Refused, "SELECT on a fourth table refused");
    f = Good();
    f.tableLevel->at(2) = Row("character_gifts", "SELECT", "acore_world");
    Check(V(f) == Verdict::Refused, "SELECT in another schema refused");
    f = Good();
    f.tableLevel->pop_back();
    Check(V(f) == Verdict::Refused, "missing required SELECT refused");
    f = Good();
    f.tableLevel->push_back(Row("item_instance"));
    Check(V(f) == Verdict::Refused, "duplicate table fact refused");

    // Roles and proxy.
    f = Good();
    f.anyRoleGranted = true;
    Check(V(f) == Verdict::Refused, "granted role refused");
    f = Good();
    f.anyRoleActive = true;
    Check(V(f) == Verdict::Refused, "active role refused");
    f = Good();
    f.anyProxyGrant = true;
    Check(V(f) == Verdict::Refused, "proxy grant refused");

    // Authentication material is never accepted or echoed.
    for (std::string text : {"GRANT USAGE ON *.* TO 'a'@'h' IDENTIFIED BY PASSWORD '*AB'", "x identified via unix_socket",
             "'a'@'h' USING 'secret'", "*6BB4837EB74329105EE4568DDA7DC67ED2CA2AD9"})
    {
        f = Good();
        f.tableLevel->at(0).grantee = text;
        auto finding = EvaluatePrivileges(f, E);
        Check(finding.verdict == Verdict::Refused && std::string(finding.reason).find(text) == std::string::npos,
            "authentication material refused without echo");
    }
    // Markers in a field that no other rule inspects (a global row's column), any case.
    for (std::string text : {"identified by 'x'", "Password('x')", "via ed25519", "x using 'y'", "x as 'hash'", "*AB12"})
    {
        f = Good();
        f.global->at(0).column = text;
        auto finding = EvaluatePrivileges(f, E);
        Check(finding.verdict == Verdict::Refused &&
                std::string_view(finding.reason) == "privilege fact malformed or carries authentication material",
            "authentication marker in any field refused, case-insensitive");
    }
    f = Good();
    f.currentUser = "'agreadback'@'localhost' IDENTIFIED BY 'x'";
    Check(V(f) == Verdict::Refused, "auth material in identity refused");
    f = Good();
    f.tableLevel->at(0).table = "item\ninstance";
    Check(V(f) == Verdict::Refused, "control character refused");

    // Unknown evidence never passes; observed refusals beat unknowns.
    for (int k = 0; k < 9; ++k)
    {
        f = Good();
        switch (k)
        {
            case 0: f.flavor.reset(); break;
            case 1: f.currentUser.reset(); break;
            case 2: f.global.reset(); break;
            case 3: f.schemaLevel.reset(); break;
            case 4: f.tableLevel.reset(); break;
            case 5: f.columnLevel.reset(); break;
            case 6: f.anyRoleGranted.reset(); break;
            case 7: f.anyRoleActive.reset(); break;
            case 8: f.anyProxyGrant.reset(); break;
        }
        Check(V(f) == Verdict::Unknown, "each missing fact is unknown");
    }
    f = Good();
    f.global->clear();
    Check(V(f) == Verdict::Unknown, "absent USAGE row is unknown");
    f = Good();
    f.global->push_back(f.global->front());
    Check(V(f) == Verdict::Unknown, "repeated USAGE row is unknown");
    f = Good();
    f.anyRoleGranted.reset();
    f.tableLevel->push_back(Row("item_instance", "UPDATE"));
    Check(V(f) == Verdict::Refused, "observed extra privilege beats unknown role facts");
    f = Good();
    f.tableLevel.reset();
    f.anyProxyGrant = true;
    Check(V(f) == Verdict::Refused, "observed proxy beats unknown table facts");

    // Expectation must be complete and unambiguous.
    for (PrivilegeExpectation bad : {PrivilegeExpectation{"", E.schema, E.tables}, PrivilegeExpectation{A, "", E.tables},
             PrivilegeExpectation{A, E.schema, {"character_inventory", "", "character_gifts"}},
             PrivilegeExpectation{A, E.schema, {"item_instance", "item_instance", "character_gifts"}}})
        Check(std::string_view(EvaluatePrivileges(Good(), bad).reason) == "expectation incomplete",
            "incomplete or duplicate expectation refused as such");

    std::cout << "checks=" << checks << " failures=" << failures << "\n";
    return failures ? 1 : 0;
}
