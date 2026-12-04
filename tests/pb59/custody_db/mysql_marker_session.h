#pragma once

// TEST-ONLY MySQL session for the custody store acceptance run. It is not a native store provider, has no caller in
// the server, and is compiled only by run_custody_db_acceptance.py against a disposable, socket-only MySQL instance.
//
// It satisfies PB59::Custody::MarkerSession and StartupSession over one libmysqlclient connection:
// - reconnect is never enabled, and a lost connection is never reopened;
// - every statement is a server-side prepared statement with typed bound parameters;
// - ReadInteger accepts exactly one row with exactly one non-NULL integer column;
// - BeginAttested refuses unless the connection is the one opened (same thread id, client and server side) and the
//   server reports the reviewed durability settings;
// - CommitDurably re-checks the same connection before COMMIT and reports only the COMMIT result;
// - Abandon closes the connection without ROLLBACK, retry or reconnect (the server rolls back an open transaction).
// The fault hooks let a case kill the connection or the server at an exact statement, or simulate a lost COMMIT
// acknowledgement. They exist only in this file.

#include "PB59CustodyBoot.h"
#if __has_include("PB59CustodyClearance.h")
#include "PB59CustodyClearance.h"
#define PB59_CUSTODY_DB_CLEARANCE 1
#endif

#include <mysql.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace PB59::CustodyDb
{
using PB59::Custody::GrantIsolation;
using PB59::Custody::Parameter;
using PB59::Custody::RestoreEpoch;

struct Durability
{
    std::string version;            // exact VERSION() the run was approved for
    std::uint64_t flushLogAtCommit = 1;
};

enum class CommitFault { None, AcknowledgementLost };

class MySqlSession
{
public:
    // Hook called before each statement the Writer or boot scan issues (index counts from 0 per session).
    std::function<void(std::string_view sql, std::size_t index)> beforeStatement;
    // Hook called after COMMIT returned (with its result), before CommitDurably reports.
    std::function<void(bool committed)> afterCommit;
    CommitFault commitFault = CommitFault::None;
    GrantIsolation grantIsolation = GrantIsolation::Accepted;

    MySqlSession(std::string socket, std::string database, Durability durability, std::string user = "root",
        std::string password = {})
        : _socket(std::move(socket)), _database(std::move(database)), _durability(std::move(durability))
    {
        _mysql = mysql_init(nullptr);
        if (!_mysql)
            return;
        unsigned int const timeout = 30;
        mysql_options(_mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
        mysql_options(_mysql, MYSQL_OPT_READ_TIMEOUT, &timeout);
        mysql_options(_mysql, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
        unsigned int const protocol = MYSQL_PROTOCOL_SOCKET;
        mysql_options(_mysql, MYSQL_OPT_PROTOCOL, &protocol);
        if (!mysql_real_connect(_mysql, nullptr, user.c_str(), password.empty() ? nullptr : password.c_str(),
                _database.c_str(), 0, _socket.c_str(), 0))
        {
            Record(mysql_errno(_mysql));
            mysql_close(_mysql);
            _mysql = nullptr;
            return;
        }
        _thread = mysql_thread_id(_mysql);
    }

    ~MySqlSession() { Abandon(); }
    MySqlSession(MySqlSession const&) = delete;
    MySqlSession& operator=(MySqlSession const&) = delete;

    [[nodiscard]] bool Open() const noexcept { return _mysql != nullptr; }
    // The raw handle, for test transports that lend this exact connection to a Core reader.
    [[nodiscard]] MYSQL* Handle() const noexcept { return _mysql; }
    [[nodiscard]] unsigned long Thread() const noexcept { return _thread; }
    [[nodiscard]] std::vector<unsigned int> const& Errors() const noexcept { return _errors; }
    [[nodiscard]] std::size_t Statements() const noexcept { return _statements; }

    // MarkerSession
    [[nodiscard]] bool BeginAttested() noexcept
    {
        return SameConnection() && DurabilityAttested() && Simple("START TRANSACTION");
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(std::string_view sql,
        std::span<Parameter const> params) noexcept
    {
        return Run(sql, params, true);
    }

    [[nodiscard]] std::optional<std::uint64_t> Execute(std::string_view sql, std::span<Parameter const> params) noexcept
    {
        return Run(sql, params, false);
    }

    [[nodiscard]] bool CommitDurably() noexcept
    {
        if (!SameConnection())
            return false;
        bool const committed = Simple("COMMIT");
        if (afterCommit)
            afterCommit(committed);
        return committed && commitFault == CommitFault::None;
    }

    void Abandon() noexcept
    {
        if (_mysql)
            mysql_close(_mysql);
        _mysql = nullptr;
    }


    // StartupSession
    [[nodiscard]] GrantIsolation CheckGrantIsolation(PB59::Custody::StoreScope const&) noexcept
    {
        return grantIsolation;
    }

    [[nodiscard]] bool BeginReadOnlyAttested() noexcept
    {
        return SameConnection() && DurabilityAttested() &&
            Simple("START TRANSACTION READ ONLY, WITH CONSISTENT SNAPSHOT");
    }

    [[nodiscard]] bool FinishReadOnly() noexcept { return SameConnection() && Simple("COMMIT"); }

    // Raw access for fixture provisioning and readback (never used by the Writer or boot scan).
    [[nodiscard]] bool Raw(std::string const& sql) noexcept { return Simple(sql); }

    [[nodiscard]] std::optional<std::string> Scalar(std::string const& sql) noexcept
    {
        if (!_mysql || mysql_real_query(_mysql, sql.data(), sql.size()))
            return Fail();
        MYSQL_RES* result = mysql_store_result(_mysql);
        if (!result)
            return Fail();
        std::optional<std::string> value;
        if (mysql_num_rows(result) == 1 && mysql_num_fields(result) == 1)
        {
            MYSQL_ROW row = mysql_fetch_row(result);
            unsigned long* lengths = mysql_fetch_lengths(result);
            if (row && row[0])
                value = std::string(row[0], lengths[0]);
            else if (row)
                value = std::string("NULL");
        }
        mysql_free_result(result);
        return value;
    }

protected:
    std::nullopt_t Fail() noexcept
    {
        if (_mysql)
            Record(mysql_errno(_mysql));
        return std::nullopt;
    }

    void Record(unsigned int error) noexcept
    {
        if (error)
            _errors.push_back(error);
    }

    [[nodiscard]] bool SameConnection() noexcept
    {
        if (!_mysql || mysql_thread_id(_mysql) != _thread)
            return false;
        auto const server = Scalar("SELECT CONNECTION_ID()");
        return server && *server == std::to_string(_thread);
    }

    [[nodiscard]] bool DurabilityAttested() noexcept
    {
        auto const version = Scalar("SELECT VERSION()");
        auto const flush = Scalar("SELECT @@GLOBAL.innodb_flush_log_at_trx_commit");
        auto const engine = Scalar("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() "
                                   "AND TABLE_NAME IN ('pb59_custody_store', 'pb59_custody_attempt', "
                                   "'pb59_custody_member', 'pb59_custody_active_owner', "
                                   "'pb59_custody_active_item') AND ENGINE = 'InnoDB'");
        return version && *version == _durability.version && flush &&
            *flush == std::to_string(_durability.flushLogAtCommit) && engine && *engine == "5";
    }

    [[nodiscard]] bool Simple(std::string_view sql) noexcept
    {
        if (!_mysql)
            return false;
        if (beforeStatement)
            beforeStatement(sql, _statements);
        ++_statements;
        if (!_mysql || mysql_real_query(_mysql, sql.data(), sql.size()))
        {
            Fail();
            return false;
        }
        if (MYSQL_RES* result = mysql_store_result(_mysql))
            mysql_free_result(result);
        return mysql_errno(_mysql) == 0;
    }

protected:
    template<class P>
    [[nodiscard]] std::optional<std::uint64_t> Run(std::string_view sql, std::span<P const> params,
        bool read) noexcept
    {
        if (!_mysql)
            return std::nullopt;
        if (beforeStatement)
            beforeStatement(sql, _statements);
        ++_statements;
        if (!_mysql)
            return std::nullopt;
        MYSQL_STMT* stmt = mysql_stmt_init(_mysql);
        if (!stmt)
            return Fail();
        struct Closer
        {
            MYSQL_STMT* stmt;
            ~Closer() { mysql_stmt_close(stmt); }
        } closer{stmt};
        if (mysql_stmt_prepare(stmt, sql.data(), sql.size()) || mysql_stmt_param_count(stmt) != params.size())
        {
            Record(mysql_stmt_errno(stmt));
            return std::nullopt;
        }
        std::vector<MYSQL_BIND> binds(params.size());
        std::vector<std::uint64_t> integers(params.size());
        std::vector<std::string> bytes(params.size());
        std::vector<unsigned long> lengths(params.size());
        for (std::size_t i = 0; i < params.size(); ++i)
        {
            std::memset(&binds[i], 0, sizeof(MYSQL_BIND));
            bool integer = false;
            std::visit([&](auto const& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::uint64_t>)
                {
                    integers[i] = value;
                    integer = true;
                }
                else if constexpr (std::is_same_v<T, std::string_view>)
                    bytes[i].assign(value.data(), value.size());
                else
                    bytes[i].assign(reinterpret_cast<char const*>(value.data()), value.size());
            }, params[i]);
            if (integer)
            {
                binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
                binds[i].buffer = &integers[i];
                binds[i].is_unsigned = true;
            }
            else
            {
                lengths[i] = bytes[i].size();
                binds[i].buffer_type = MYSQL_TYPE_BLOB;
                binds[i].buffer = bytes[i].data();
                binds[i].buffer_length = lengths[i];
                binds[i].length = &lengths[i];
            }
        }
        if ((!binds.empty() && mysql_stmt_bind_param(stmt, binds.data())) || mysql_stmt_execute(stmt))
        {
            Record(mysql_stmt_errno(stmt));
            return std::nullopt;
        }
        if (!read)
        {
            my_ulonglong const affected = mysql_stmt_affected_rows(stmt);
            if (affected == static_cast<my_ulonglong>(-1))
                return std::nullopt;
            return static_cast<std::uint64_t>(affected);
        }
        MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
        if (!meta)
            return std::nullopt;
        unsigned int const columns = mysql_num_fields(meta);
        MYSQL_FIELD const* field = mysql_fetch_field_direct(meta, 0);
        bool const integral = columns == 1 && field &&
            (field->type == MYSQL_TYPE_TINY || field->type == MYSQL_TYPE_SHORT || field->type == MYSQL_TYPE_INT24 ||
                field->type == MYSQL_TYPE_LONG || field->type == MYSQL_TYPE_LONGLONG);
        mysql_free_result(meta);
        if (!integral)
            return std::nullopt;
        std::uint64_t value = 0;
        bool isNull = false;
        bool error = false;
        MYSQL_BIND result;
        std::memset(&result, 0, sizeof(result));
        result.buffer_type = MYSQL_TYPE_LONGLONG;
        result.buffer = &value;
        result.is_unsigned = true;
        result.is_null = &isNull;
        result.error = &error;
        if (mysql_stmt_bind_result(stmt, &result) || mysql_stmt_store_result(stmt))
        {
            Record(mysql_stmt_errno(stmt));
            return std::nullopt;
        }
        if (mysql_stmt_num_rows(stmt) != 1 || mysql_stmt_fetch(stmt) != 0 || isNull || error)
            return std::nullopt;
        return value;
    }

    std::string _socket;
    std::string _database;
    Durability _durability;
    MYSQL* _mysql = nullptr;
    unsigned long _thread = 0;
    std::size_t _statements = 0;
    std::vector<unsigned int> _errors;
};
#ifdef PB59_CUSTODY_DB_CLEARANCE
// ClearanceSession, as a separate type: Core's InspectBeforeUpdates calls ReadInteger(sql, {}), which becomes
// ambiguous if one session type also offers the ClearanceParameter overload. HARNESS ONLY: this session neither
// authenticates an operator principal nor proves writer exclusion; VerifyWholeInventory returns the fixture's verdict.
class MySqlClearanceSession : public MySqlSession
{
public:
    using MySqlSession::MySqlSession;
    bool inventoryVerified = true;
    std::size_t inventoryChecks = 0;

    [[nodiscard]] bool BeginOperatorReconciliation(PB59::Custody::StoreScope const&) noexcept
    {
        return SameConnection() && DurabilityAttested() && Simple("START TRANSACTION");
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(std::string_view sql,
        std::span<PB59::Custody::ClearanceParameter const> params) noexcept
    {
        return Run(sql, params, true);
    }

    [[nodiscard]] std::optional<std::uint64_t> Execute(std::string_view sql,
        std::span<PB59::Custody::ClearanceParameter const> params) noexcept
    {
        return Run(sql, params, false);
    }

    [[nodiscard]] bool VerifyWholeInventory(PB59::Custody::ClearanceRequest const&) noexcept
    {
        ++inventoryChecks;
        return SameConnection() && inventoryVerified;
    }
};
#endif
}
