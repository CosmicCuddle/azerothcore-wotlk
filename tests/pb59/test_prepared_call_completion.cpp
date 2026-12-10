// Scripted C API only; no actual database or native worldserver.
#include "PB59PreparedCallCompletion.h"
#include <cstdlib>
#include <iostream>
#include <string>

namespace
{
enum class Case { Good, WrongType, ExtraRow, StatusError, CloseError, ReattestFalse,
    MissingStatement, NoTransaction, ConnectionError, ChangedEvent, NullScalar, EndError, CloseWarning, CloseTransactionLost, ClosePending, VerifyTransactionLost };
Case scenario;
MYSQL connection{};
MYSQL_STMT statement{};
MYSQL_RES metadata{};
MYSQL_FIELD field{};
MYSQL_BIND* binding;
unsigned fetches, nexts;
std::string trace;
void check(bool ok) { if (!ok) std::abort(); }
void touchBinding()
{
    if (binding)
    {
        *static_cast<std::uint64_t*>(binding->buffer) = 91;
        *binding->is_null = false;
        *binding->error = false;
    }
}
struct ConnClose { void operator()(MYSQL*) const noexcept { trace += 'C'; touchBinding(); binding = nullptr; } };
struct StmtClose { void operator()(MYSQL_STMT*) const noexcept { std::abort(); } };
}
extern "C" {
unsigned long mysql_thread_id(MYSQL*) { return 7; }
unsigned int mysql_errno(MYSQL*) { return scenario == Case::ConnectionError ? 1 : 0; }
unsigned int mysql_stmt_errno(MYSQL_STMT*) { return 0; }
unsigned int mysql_warning_count(MYSQL*) { return scenario == Case::CloseWarning && trace == "S"; }
unsigned int mysql_stmt_field_count(MYSQL_STMT*) { return nexts ? 0 : 1; }
MYSQL_RES* mysql_stmt_result_metadata(MYSQL_STMT*) { return &metadata; }
unsigned int mysql_num_fields(MYSQL_RES*) { return 1; }
MYSQL_FIELD* mysql_fetch_fields(MYSQL_RES*) { return &field; }
void mysql_free_result(MYSQL_RES*) {}
decltype(mysql_stmt_bind_result(nullptr, nullptr)) mysql_stmt_bind_result(MYSQL_STMT*, MYSQL_BIND* b) { binding = b; return 0; }
int mysql_stmt_fetch(MYSQL_STMT*)
{
    if (++fetches == 2) return scenario == Case::ExtraRow ? 0 : MYSQL_NO_DATA;
    *static_cast<std::uint64_t*>(binding->buffer) = 42;
    *binding->is_null = scenario == Case::NullScalar;
    return 0;
}
decltype(mysql_stmt_free_result(nullptr)) mysql_stmt_free_result(MYSQL_STMT*) { return 0; }
int mysql_stmt_next_result(MYSQL_STMT*)
{
    if (++nexts == 1) return scenario == Case::StatusError ? 1 : 0;
    return scenario == Case::EndError ? 1 : -1;
}
decltype(mysql_more_results(nullptr)) mysql_more_results(MYSQL*) { return scenario == Case::ClosePending && trace == "S"; }
decltype(mysql_stmt_close(nullptr)) mysql_stmt_close(MYSQL_STMT*)
{
    trace += 'S'; touchBinding();
    if (scenario == Case::CloseTransactionLost) connection.server_status = 0;
    if (scenario != Case::CloseError) binding = nullptr;
    return scenario == Case::CloseError;
}
}
int main()
{
    unsigned checks = 0;
    for (int i = 0; i <= static_cast<int>(Case::VerifyTransactionLost); ++i)
    {
        scenario = static_cast<Case>(i);
        trace.clear(); binding = nullptr; fetches = nexts = 0;
        connection.server_status = scenario == Case::NoTransaction ? 0 : SERVER_STATUS_IN_TRANS;
        field.type = scenario == Case::WrongType ? MYSQL_TYPE_STRING : MYSQL_TYPE_LONGLONG;
        field.flags = UNSIGNED_FLAG;
        std::unique_ptr<MYSQL, ConnClose> conn(&connection);
        std::unique_ptr<MYSQL_STMT, StmtClose> stmt(scenario == Case::MissingStatement ? nullptr : &statement);
        auto result = PB59::Custody::FinishPreparedCallScalar(conn, std::move(stmt), 7, []() noexcept {
            trace += 'V';
            if (scenario == Case::VerifyTransactionLost) connection.server_status = 0;
            return scenario != Case::ReattestFalse && scenario != Case::ChangedEvent;
        });
        check(!stmt);
        if (scenario == Case::Good)
        {
            check(result == 42 && conn && trace == "SV");
            conn.reset();
            check(trace == "SVC");
        }
        else
        {
            check(!result && !conn);
            std::string expected = scenario == Case::MissingStatement ? "C" :
                (scenario == Case::ReattestFalse || scenario == Case::ChangedEvent || scenario == Case::VerifyTransactionLost) ? "SVC" : "SC";
            check(trace == expected);
        }
        checks += 3;
    }
    std::cout << checks << " ownership assertions passed (16 scripted scenarios)\n";
}
