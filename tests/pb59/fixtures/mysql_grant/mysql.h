#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifndef MYSQL_VERSION_ID
#define MYSQL_VERSION_ID 80046
#endif
constexpr unsigned int SERVER_STATUS_IN_TRANS = 1, SERVER_STATUS_AUTOCOMMIT = 2;
constexpr unsigned int SERVER_STATUS_IN_TRANS_READONLY = 8192;
constexpr int MYSQL_NO_DATA = 100;
enum { MYSQL_OPT_RECONNECT };
enum { MYSQL_TYPE_TINY, MYSQL_TYPE_SHORT, MYSQL_TYPE_LONG, MYSQL_TYPE_LONGLONG, MYSQL_TYPE_STRING, MYSQL_TYPE_BLOB };
struct MYSQL_BIND
{
    void* buffer = nullptr;
    unsigned long buffer_length = 0;
    int buffer_type = 0;
    bool is_unsigned = false;
    bool* is_null = nullptr;
    bool* error = nullptr;
};

struct MYSQL
{
    enum class Fault { None, Begin, ConnectionId, ReadNull, ReadMultiple, ReadTruncated, DuplicateInstance,
        DuplicateSlot, JournalMember, StoredGrantChanged, ReconnectAfterInstance, ImplicitCommit, InsertWarning,
        ZeroAffected, CommitLost, JournalReadDenied, StoredJournalHeaderChanged, StoredJournalMemberChanged,
        StoredJournalMemberMissing, StoredJournalMemberExtra, StoredJournalMemberMoved };
    Fault fault = Fault::None;
    unsigned int server_status = SERVER_STATUS_AUTOCOMMIT, warnings = 0;
    unsigned long thread = 61;
    bool reconnect = false;
    std::uint64_t value = 0;
    unsigned long long affectedRows = 1;
    std::string defaultSchema = "test_custody", account = "fixture_writer@localhost", role = "fixture_write_role";
    unsigned metadataWait = 3, rowWait = 5, settingsReads = 0;
    bool strict = true;
    unsigned closes = 0, starts = 0, commits = 0, pendingRows = 0, durableRows = 0, identityReads = 0;
    unsigned storedGrantChecks = 0;
    std::uint64_t physicalThread = 0;
    std::uint64_t physicalThreadOnBegin = 0, physicalThreadOnCommit = 0;
    std::string serverUuid = "e2450afe-08dc-4e40-80e8-e5ac8e731ba9";
    bool performanceSchema = true;
    bool startupReader = false, missingReadOnlyFlag = false, rollbackFails = false;
    unsigned rollbacks = 0, startupReads = 0;
    std::uint64_t startupEngines = 4, startupStores = 1, startupGeneration = 0, startupUnresolved = 0;
    struct VisibleThread { std::uint64_t thread, connection; bool foreground = true; };
    std::vector<VisibleThread> visibleThreads;
    unsigned journalHeaderReads = 0, journalCountReads = 0, journalMemberReads = 0;
    std::vector<std::string> journalHeader;
    std::vector<std::vector<std::string>> journalMembers;
    std::vector<std::string> inserts;
    std::vector<std::vector<std::string>> parameters;
};

struct MYSQL_STMT
{
    MYSQL* connection;
    std::string sql;
    std::vector<std::string> parameters;
    MYSQL_BIND result;
    unsigned fetched = 0;
};

inline unsigned long mysql_thread_id(MYSQL* connection) { return connection->thread; }
inline unsigned int mysql_errno(MYSQL*) { return 0; }
inline unsigned int mysql_warning_count(MYSQL* connection) { return connection->warnings; }
inline bool mysql_more_results(MYSQL*) { return false; }
inline unsigned int mysql_field_count(MYSQL*) { return 0; }
inline unsigned long long mysql_affected_rows(MYSQL*) { return 0; }
inline int mysql_get_option(MYSQL* connection, int, bool* value) { *value = connection->reconnect; return 0; }
inline void mysql_close(MYSQL* connection)
{
    ++connection->closes;
    connection->pendingRows = 0;
}
inline int mysql_query(MYSQL* connection, char const* sql)
{
    ++connection->starts;
    if (connection->startupReader)
    {
        std::string_view const command(sql);
        if (command == "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
            return 0;
        if (command == "START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY")
        {
            connection->server_status |= SERVER_STATUS_IN_TRANS;
            if (!connection->missingReadOnlyFlag)
                connection->server_status |= SERVER_STATUS_IN_TRANS_READONLY;
            return 0;
        }
        if (command == "ROLLBACK")
        {
            ++connection->rollbacks;
            if (connection->rollbackFails)
                return 1;
            connection->server_status &= ~(SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY);
            return 0;
        }
        return 1;
    }
    if (std::string_view(sql) == "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
        return 0;
    if (std::string_view(sql) != "START TRANSACTION READ WRITE" || connection->fault == MYSQL::Fault::Begin)
        return 1;
    connection->server_status |= SERVER_STATUS_IN_TRANS;
    if (connection->physicalThreadOnBegin)
        connection->physicalThread = connection->physicalThreadOnBegin;
    return 0;
}
inline bool mysql_commit(MYSQL* connection)
{
    ++connection->commits;
    connection->durableRows = connection->pendingRows;
    connection->pendingRows = 0;
    connection->server_status &= ~SERVER_STATUS_IN_TRANS;
    if (connection->physicalThreadOnCommit)
        connection->physicalThread = connection->physicalThreadOnCommit;
    return connection->fault == MYSQL::Fault::CommitLost;
}

inline MYSQL_STMT* mysql_stmt_init(MYSQL* connection) { return new MYSQL_STMT{connection, {}, {}, {}, 0}; }
inline bool mysql_stmt_close(MYSQL_STMT* statement) { delete statement; return false; }
inline int mysql_stmt_prepare(MYSQL_STMT* statement, char const* sql, unsigned long length)
{
    statement->sql.assign(sql, length);
    return 0;
}
inline unsigned long mysql_stmt_param_count(MYSQL_STMT* statement)
{
    return static_cast<unsigned long>(std::ranges::count(statement->sql, '?'));
}
inline bool mysql_stmt_bind_param(MYSQL_STMT* statement, MYSQL_BIND* bindings)
{
    for (unsigned long i = 0; i < mysql_stmt_param_count(statement); ++i)
    {
        auto const& binding = bindings[i];
        if (!binding.buffer)
            return true;
        switch (binding.buffer_type)
        {
            case MYSQL_TYPE_TINY:
                if (!binding.is_unsigned)
                    return true;
                statement->parameters.push_back(std::to_string(*static_cast<std::uint8_t*>(binding.buffer)));
                break;
            case MYSQL_TYPE_SHORT:
                if (binding.is_unsigned)
                    statement->parameters.push_back(std::to_string(*static_cast<std::uint16_t*>(binding.buffer)));
                else
                    statement->parameters.push_back(std::to_string(*static_cast<std::int16_t*>(binding.buffer)));
                break;
            case MYSQL_TYPE_LONG:
                if (binding.is_unsigned)
                    statement->parameters.push_back(std::to_string(*static_cast<std::uint32_t*>(binding.buffer)));
                else
                    statement->parameters.push_back(std::to_string(*static_cast<std::int32_t*>(binding.buffer)));
                break;
            case MYSQL_TYPE_LONGLONG:
                if (!binding.is_unsigned)
                    return true;
                statement->parameters.push_back(std::to_string(*static_cast<std::uint64_t*>(binding.buffer)));
                break;
            case MYSQL_TYPE_STRING:
            case MYSQL_TYPE_BLOB:
                statement->parameters.emplace_back(static_cast<char const*>(binding.buffer), binding.buffer_length);
                break;
            default:
                return true;
        }
    }
    return false;
}
inline bool mysql_stmt_bind_named_param(MYSQL_STMT* statement, MYSQL_BIND* bindings, unsigned int count,
    char const**)
{
    return count != mysql_stmt_param_count(statement) || mysql_stmt_bind_param(statement, bindings);
}
inline int mysql_stmt_execute(MYSQL_STMT* statement)
{
    auto& connection = *statement->connection;
    connection.warnings = 0;
    if (statement->sql == "SELECT CONNECTION_ID()")
    {
        ++connection.identityReads;
        return 0;
    }
    if (!statement->sql.starts_with("INSERT"))
        return connection.fault == MYSQL::Fault::JournalReadDenied &&
            statement->sql.find("pb59_custody_grant_write_") != std::string::npos;

    bool instance = statement->sql.find(".item_instance") != std::string::npos;
    connection.inserts.push_back(statement->sql);
    connection.parameters.push_back(statement->parameters);
    if (statement->sql.starts_with("INSERT INTO pb59_custody_grant_write_member") &&
        connection.fault == MYSQL::Fault::JournalMember)
        return 1;
    if (connection.fault == (instance ? MYSQL::Fault::DuplicateInstance : MYSQL::Fault::DuplicateSlot))
        return 1;
    if (statement->sql.starts_with("INSERT INTO pb59_custody_grant_write_set"))
    {
        connection.journalHeader = statement->parameters;
        if (connection.fault == MYSQL::Fault::StoredJournalHeaderChanged)
            connection.journalHeader.back() += '0';
    }
    if (statement->sql.starts_with("INSERT INTO pb59_custody_grant_write_member"))
    {
        bool const first = statement->parameters[4] == "0";
        if (!first || connection.fault != MYSQL::Fault::StoredJournalMemberMissing)
            connection.journalMembers.push_back(statement->parameters);
        if (first && connection.fault == MYSQL::Fault::StoredJournalMemberChanged)
            connection.journalMembers.back().back().back() ^= 1;
        if (first && connection.fault == MYSQL::Fault::StoredJournalMemberMoved)
            connection.journalMembers.back()[4] = "7";
        if (first && connection.fault == MYSQL::Fault::StoredJournalMemberExtra)
        {
            connection.journalMembers.push_back(statement->parameters);
            connection.journalMembers.back()[4] = "2";
            connection.journalMembers.back()[5] = "1000";
        }
    }
    ++connection.pendingRows;
    if (connection.fault == MYSQL::Fault::ReconnectAfterInstance && instance)
        ++connection.thread;
    if (connection.fault == MYSQL::Fault::ImplicitCommit)
        connection.server_status &= ~SERVER_STATUS_IN_TRANS;
    if (connection.fault == MYSQL::Fault::InsertWarning)
        ++connection.warnings;
    return 0;
}
inline unsigned int mysql_stmt_field_count(MYSQL_STMT* statement) { return statement->sql.starts_with("SELECT"); }
inline int mysql_stmt_store_result(MYSQL_STMT*) { return 0; }
inline unsigned long long mysql_stmt_num_rows(MYSQL_STMT* statement)
{
    return statement->sql != "SELECT CONNECTION_ID()" && statement->connection->fault == MYSQL::Fault::ReadMultiple
        ? 2 : 1;
}
inline unsigned long long mysql_stmt_affected_rows(MYSQL_STMT* statement)
{
    return statement->connection->fault == MYSQL::Fault::ZeroAffected ? 0 : statement->connection->affectedRows;
}
inline bool mysql_stmt_bind_result(MYSQL_STMT* statement, MYSQL_BIND* result)
{
    statement->result = *result;
    return result->buffer_type != MYSQL_TYPE_LONGLONG || !result->is_unsigned;
}
inline int mysql_stmt_fetch(MYSQL_STMT* statement)
{
    if (statement->fetched++)
        return MYSQL_NO_DATA;
    auto& connection = *statement->connection;
    if (statement->sql == "SELECT CONNECTION_ID()")
    {
        auto const different = connection.fault == MYSQL::Fault::ConnectionId && connection.identityReads > 1;
        *static_cast<std::uint64_t*>(statement->result.buffer) = connection.thread + different;
    }
    else if (statement->sql == "SELECT PS_CURRENT_THREAD_ID()")
    {
        *statement->result.is_null = !connection.performanceSchema || !connection.physicalThread;
        *static_cast<std::uint64_t*>(statement->result.buffer) = connection.physicalThread;
    }
    else if (statement->sql.starts_with("SELECT CASE WHEN CAST(DATABASE() AS BINARY)"))
    {
        bool const matches = statement->parameters == std::vector<std::string>{connection.defaultSchema,
            connection.serverUuid, connection.account, connection.role, std::to_string(connection.thread)};
        *statement->result.is_null = !matches || !connection.performanceSchema || !connection.physicalThread;
        *static_cast<std::uint64_t*>(statement->result.buffer) = connection.physicalThread;
    }
    else if (statement->sql.starts_with("SELECT COUNT(*) FROM information_schema.tables"))
        *static_cast<std::uint64_t*>(statement->result.buffer) = connection.startupEngines;
    else if (connection.startupReader && statement->sql.find("pb59_custody_") != std::string::npos)
    {
        ++connection.startupReads;
        *statement->result.is_null = connection.fault == MYSQL::Fault::ReadNull;
        *statement->result.error = connection.fault == MYSQL::Fault::ReadTruncated;
        auto& value = *static_cast<std::uint64_t*>(statement->result.buffer);
        if (statement->sql.starts_with("SELECT COUNT(*) FROM (SELECT installation_id"))
            value = connection.startupStores;
        else if (statement->sql.starts_with("SELECT last_generation"))
            value = connection.startupGeneration;
        else
            value = connection.startupUnresolved;
    }
    else if (statement->sql.starts_with("SELECT CASE WHEN CAST(@@global.server_uuid AS BINARY)"))
    {
        auto const& params = statement->parameters;
        auto const physical = std::to_string(connection.physicalThread);
        auto const localId = std::to_string(connection.thread);
        auto& result = *static_cast<std::uint64_t*>(statement->result.buffer);
        bool const rightServer = connection.performanceSchema && params[0] == connection.serverUuid &&
            params[1] == localId;
        if (params.size() == 2)
        {
            *statement->result.is_null = !rightServer || !connection.physicalThread;
            result = connection.physicalThread;
        }
        else
        {
            result = 0;
            auto const& threads = connection.visibleThreads;
            auto const hasThread = [&](std::string const& thread, std::string const& id)
            {
                return std::ranges::any_of(threads, [&](auto const& row)
                {
                    return row.foreground && std::to_string(row.thread) == thread &&
                        std::to_string(row.connection) == id;
                });
            };
            if (rightServer && params.size() == 9 && params[2] == physical && params[3] == physical &&
                params[4] == localId && params[5] == params[7] && params[6] == params[8] &&
                hasThread(params[3], params[4]))
            {
                auto count = std::ranges::count_if(threads, [&](auto const& row)
                {
                    return std::to_string(row.thread) == params[5] || std::to_string(row.connection) == params[6];
                });
                if (count == 0)
                    result = 1;
                else if (count == 1 && hasThread(params[7], params[8]))
                    result = 2;
            }
        }
    }
    else if (statement->sql.starts_with("SELECT CAST(DATABASE() AS BINARY)"))
    {
        ++connection.settingsReads;
        *static_cast<std::uint64_t*>(statement->result.buffer) =
            statement->parameters == std::vector<std::string>{connection.defaultSchema, connection.account,
                connection.role, std::to_string(connection.metadataWait), std::to_string(connection.rowWait)} &&
            statement->sql.find("@@SESSION.lock_wait_timeout = ?") != std::string::npos &&
            statement->sql.find("@@SESSION.innodb_lock_wait_timeout = ?") != std::string::npos &&
            connection.strict;
    }
    else if (statement->sql.starts_with("SELECT EXISTS (SELECT 1 FROM `"))
    {
        ++connection.storedGrantChecks;
        *static_cast<std::uint64_t*>(statement->result.buffer) =
            connection.fault != MYSQL::Fault::StoredGrantChanged;
    }
    else if (statement->sql.starts_with("SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_set"))
    {
        ++connection.journalHeaderReads;
        *static_cast<std::uint64_t*>(statement->result.buffer) = statement->parameters == connection.journalHeader &&
            statement->sql.find("CAST(selection_digest AS BINARY) = ?") != std::string::npos &&
            statement->sql.find("plan_serial = ?") != std::string::npos;
    }
    else if (statement->sql.starts_with("SELECT COUNT(*) FROM (SELECT `position` FROM pb59_custody_grant_write_member"))
    {
        ++connection.journalCountReads;
        auto members = std::ranges::count_if(connection.journalMembers, [&](auto const& row)
        {
            return std::equal(row.begin(), row.begin() + 4, statement->parameters.begin());
        });
        auto const limit = std::stoll(statement->parameters.at(4));
        *static_cast<std::uint64_t*>(statement->result.buffer) = std::min<long long>(limit, members);
    }
    else if (statement->sql.starts_with("SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_member"))
    {
        ++connection.journalMemberReads;
        *static_cast<std::uint64_t*>(statement->result.buffer) =
            std::ranges::find(connection.journalMembers, statement->parameters) != connection.journalMembers.end() &&
            statement->sql.find("CAST(payload AS BINARY) = ?") != std::string::npos;
    }
    else
    {
        *statement->result.is_null = connection.fault == MYSQL::Fault::ReadNull;
        *statement->result.error = connection.fault == MYSQL::Fault::ReadTruncated;
        *static_cast<std::uint64_t*>(statement->result.buffer) = connection.value;
    }
    return 0;
}
