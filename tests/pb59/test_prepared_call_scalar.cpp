// Standalone scripted C-API test; no server or database connection.
#include "PB59PreparedCallScalar.h"
#include <cstdlib>
#include <iostream>

namespace
{
enum class Fault { None, WrongThread, NoTransaction, ReadOnly, Warning, ConnectionError,
    StatementError, WrongColumns, NoMetadata, WrongMetadataCount, NoFields, Signed,
    String, Bind, MissingRow, Null, Truncated, ExtraRow, Free, NoStatus, StatusError,
    StatusRows, StatusWarning, LostTransaction, ExtraStatus, EndError, Pending };
Fault fault;
MYSQL connection{};
MYSQL_STMT statement{};
MYSQL_RES metadata{};
MYSQL_FIELD field{};
MYSQL_BIND bound{};
unsigned fetches, advances, frees;
}

extern "C" {
unsigned long mysql_thread_id(MYSQL*) { return fault == Fault::WrongThread ? 8 : 7; }
unsigned int mysql_errno(MYSQL*) { return fault == Fault::ConnectionError ? 1 : 0; }
unsigned int mysql_stmt_errno(MYSQL_STMT*) { return fault == Fault::StatementError ? 1 : 0; }
unsigned int mysql_warning_count(MYSQL*) { return fault == Fault::Warning || (fault == Fault::StatusWarning && advances) ? 1 : 0; }
unsigned int mysql_stmt_field_count(MYSQL_STMT*) { return advances ? (fault == Fault::StatusRows ? 1 : 0) : (fault == Fault::WrongColumns ? 2 : 1); }
MYSQL_RES* mysql_stmt_result_metadata(MYSQL_STMT*) { return fault == Fault::NoMetadata ? nullptr : &metadata; }
unsigned int mysql_num_fields(MYSQL_RES*) { return fault == Fault::WrongMetadataCount ? 2 : 1; }
MYSQL_FIELD* mysql_fetch_fields(MYSQL_RES*) { return fault == Fault::NoFields ? nullptr : &field; }
void mysql_free_result(MYSQL_RES*) {}
decltype(mysql_stmt_bind_result(nullptr, nullptr)) mysql_stmt_bind_result(MYSQL_STMT*, MYSQL_BIND* output) { bound = *output; return fault == Fault::Bind; }
int mysql_stmt_fetch(MYSQL_STMT*)
{
    ++fetches;
    if (fetches == 2) return fault == Fault::ExtraRow ? 0 : MYSQL_NO_DATA;
    if (fault == Fault::MissingRow) return MYSQL_NO_DATA;
    if (fault == Fault::Truncated) return MYSQL_DATA_TRUNCATED;
    *static_cast<std::uint64_t*>(bound.buffer) = 42;
    *bound.is_null = fault == Fault::Null;
    return 0;
}
decltype(mysql_stmt_free_result(nullptr)) mysql_stmt_free_result(MYSQL_STMT*) { ++frees; return fault == Fault::Free; }
int mysql_stmt_next_result(MYSQL_STMT*)
{
    ++advances;
    if (advances == 1)
    {
        if (fault == Fault::LostTransaction) connection.server_status = 0;
        if (fault == Fault::NoStatus) return -1;
        if (fault == Fault::StatusError) return 1;
        return 0;
    }
    return fault == Fault::ExtraStatus ? 0 : fault == Fault::EndError ? 1 : -1;
}
decltype(mysql_more_results(nullptr)) mysql_more_results(MYSQL*) { return fault == Fault::Pending; }
}

int main()
{
    unsigned cases = 0;
    for (int i = 0; i <= static_cast<int>(Fault::Pending); ++i)
    {
        fault = static_cast<Fault>(i);
        fetches = advances = frees = 0;
        connection.server_status = fault == Fault::NoTransaction ? 0 : SERVER_STATUS_IN_TRANS;
        if (fault == Fault::ReadOnly) connection.server_status |= SERVER_STATUS_IN_TRANS_READONLY;
        field.type = fault == Fault::String ? MYSQL_TYPE_STRING : MYSQL_TYPE_LONGLONG;
        field.flags = fault == Fault::Signed ? 0 : UNSIGNED_FLAG;
        auto result = PB59::Custody::ReadPreparedCallScalar(&connection, &statement, 7);
        if (fault == Fault::None ? (result != 42 || fetches != 2 || advances != 2 || frees != 1) : result.has_value())
        {
            std::cerr << "Unexpected acceptance or call sequence at case " << i << '\n';
            return 1;
        }
        if (fetches > 2 || advances > 2 || frees > 1) return 2;
        ++cases;
    }
    std::cout << cases << " scripted CALL result cases passed\n";
}
