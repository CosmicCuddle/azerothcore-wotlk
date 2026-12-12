/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogLoadStatus.h"
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using uint32 = std::uint32_t;
using uint64 = std::uint64_t;
using MySQLBool = bool;

enum
{
    MYSQL_TYPE_LONG,
    MYSQL_TYPE_TINY_BLOB,
    MYSQL_TYPE_MEDIUM_BLOB,
    MYSQL_TYPE_LONG_BLOB,
    MYSQL_TYPE_BLOB,
    MYSQL_TYPE_STRING,
    MYSQL_TYPE_VAR_STRING,
    MYSQL_DATA_TRUNCATED = 101,
    UNSIGNED_FLAG = 32
};

struct MySQLField
{
    int type;
    uint32 flags;
};
struct MySQLResult
{
    uint64 rows = 0;
    MySQLField field{};
};
struct RawConnection
{
    MySQLResult result;
    bool executeFailure = false;
    bool storeFailure = false;
};

int mysql_query(RawConnection* conn, char const*) { return conn->executeFailure; }
int mysql_errno(RawConnection*) { return 1; }
char const* mysql_error(RawConnection*) { return "fixture"; }
MySQLResult* mysql_store_result(RawConnection* conn) { return conn->storeFailure ? nullptr : &conn->result; }
uint64 mysql_affected_rows(RawConnection* conn) { return conn->result.rows; }
uint32 mysql_field_count(RawConnection*) { return 1; }
uint64 mysql_num_rows(MySQLResult* result) { return result->rows; }
MySQLField* mysql_fetch_fields(MySQLResult* result) { return &result->field; }
void mysql_free_result(MySQLResult*) {}
uint32 getMSTime() { return 0; }
uint32 getMSTimeDiff(uint32, uint32) { return 0; }

template <typename... Args> void IgnoreLog(Args const&...) {}
#define LOG_INFO(...) IgnoreLog(__VA_ARGS__)
#define LOG_DEBUG(...) IgnoreLog(__VA_ARGS__)
#define LOG_WARN(...) IgnoreLog(__VA_ARGS__)
#define LOG_ERROR(...) IgnoreLog(__VA_ARGS__)

struct ResultSet
{
    ResultSet(MySQLResult*, MySQLField*, uint64, uint32) {}
};

struct MySQLConnection
{
    RawConnection* m_Mysql;
    ResultSet* Query(std::string_view, std::optional<uint64>*);
    bool _Query(std::string_view, MySQLResult**, MySQLField**, uint64*, uint32*, std::optional<uint64>*);
    bool _HandleMySQLErrno(uint32, char const*) { return false; }
};

struct MySQLBind
{
    int buffer_type;
    unsigned long buffer_length;
    unsigned long* length;
    MySQLBool* is_null;
    bool* error;
    bool is_unsigned;
    void* buffer;
};

struct MySQLStmt
{
    uint64 rows = 0;
    std::vector<int> fetchCodes;
    std::size_t nextFetch = 0;
    bool storeFailure = false;
    bool bindFailure = false;
    bool bind_result_done = false;
    MySQLBind* bind = nullptr;
    char* data = nullptr;

    ~MySQLStmt()
    {
        delete[] data;
        if (bind)
        {
            if (!bindFailure)
            {
                delete[] bind->length;
                delete[] bind->is_null;
            }
            delete[] bind;
        }
    }
};

int mysql_stmt_store_result(MySQLStmt* stmt) { return stmt->storeFailure; }
uint64 mysql_stmt_num_rows(MySQLStmt* stmt) { return stmt->rows; }
char const* mysql_stmt_error(MySQLStmt*) { return "fixture"; }
int mysql_stmt_bind_result(MySQLStmt* stmt, MySQLBind* bind)
{
    stmt->bind = bind;
    stmt->data = static_cast<char*>(bind->buffer);
    return stmt->bindFailure;
}
void mysql_stmt_free_result(MySQLStmt*) {}
int mysql_stmt_fetch(MySQLStmt* stmt) { return stmt->fetchCodes.at(stmt->nextFetch++); }
uint32 SizeForType(MySQLField*) { return 4; }
void InitializeDatabaseFieldMetadata(int*, MySQLField*, uint32) {}

struct Field
{
    void SetMetadata(int const*) {}
    void SetByteValue(char const*, unsigned long) {}
};

struct PreparedResultSet
{
    std::vector<int> m_fieldMetadata;
    std::vector<Field> m_rows;
    uint64 m_rowCount;
    uint64 m_rowPosition;
    uint32 m_fieldCount;
    MySQLBind* m_rBind;
    MySQLStmt* m_stmt;
    MySQLResult* m_metadataResult;

    PreparedResultSet(MySQLStmt*, MySQLResult*, uint64, uint32, std::optional<uint64>*);
    bool _NextRow(bool& truncated);
    void CleanUp() {}
};

#include "QueryStatusFixture.inc"

namespace
{
unsigned checks = 0;
unsigned failures = 0;

void Check(bool condition, char const* message)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        std::cerr << message << '\n';
    }
}

void TestRaw()
{
    RawConnection fake;
    MySQLConnection connection{&fake};
    std::optional<uint64> rows = 42;
    Check(!std::unique_ptr<ResultSet>(connection.Query("fixture", &rows)) && rows == 0,
          "A successful empty raw read retains the legacy null result and reports zero");
    fake.result.rows = 2;
    Check(std::unique_ptr<ResultSet>(connection.Query("fixture", &rows)) && rows == 2,
          "Buffered raw rows report their count");
    fake.executeFailure = true;
    Check(!std::unique_ptr<ResultSet>(connection.Query("fixture", &rows)) && !rows,
          "Raw execution failure clears prior evidence");
    fake.executeFailure = false;
    fake.storeFailure = true;
    Check(!std::unique_ptr<ResultSet>(connection.Query("fixture", &rows)) && !rows,
          "Raw store failure leaves the count unknown");
}

void TestPrepared()
{
    MySQLResult metadata;
    auto const check = [&](uint64 count, std::vector<int> codes, bool storeFailure, bool bindFailure,
                           std::optional<uint64> expected, char const* message)
    {
        std::optional<uint64> evidence;
        MySQLStmt stmt{count, std::move(codes), 0, storeFailure, bindFailure};
        PreparedResultSet actual(&stmt, &metadata, count, 1, &evidence);
        Check(evidence == expected, message);
    };
    check(0, {}, false, false, 0, "Prepared store and bind success confirm a zero-row result");
    check(2, {0, 0}, false, false, 2, "A complete prepared buffer confirms all rows");
    check(0, {}, true, false, std::nullopt, "A prepared store failure leaves count unknown");
    check(0, {}, false, true, std::nullopt, "A prepared bind failure leaves count unknown");
    check(2, {0, 1}, false, false, std::nullopt, "A short read must leave the advertised count unconfirmed");
    check(1, {MYSQL_DATA_TRUNCATED}, false, false, std::nullopt, "Truncation must leave count unconfirmed");
}

void TestLoaderCompletion()
{
    Check(CatalogLoadStatus{0, 0, 0, true}.IsComplete(), "A finished loader with proven zero rows is complete");
    Check(!CatalogLoadStatus{2, 2, 0, false}.IsComplete(), "Rows read before a loader finishes are incomplete");
    Check(!CatalogLoadStatus{2, 1, 0, true}.IsComplete(), "Fewer visits than buffered rows are incomplete");
    Check(!CatalogLoadStatus{2, 2, 1, true}.IsComplete(), "Rejected evidence prevents completion");
    Check(!CatalogLoadStatus{std::nullopt, 0, 0, true}.IsComplete(), "Unknown zero is incomplete");
}
} // namespace

int main()
{
    TestRaw();
    TestPrepared();
    TestLoaderCompletion();
    std::cout << checks - failures << '/' << checks << " Core query evidence checks passed\n";
    return failures ? 1 : 0;
}
