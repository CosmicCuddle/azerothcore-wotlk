#pragma once

#include "PB59ExecuteReadbackQueries.h"
#include "PB59WholeInventoryCollector.h"
#include <type_traits>

namespace PB59::Custody
{
template<class Session>
concept LockedInventorySession = requires(Session& session, ClearanceTransaction const& transaction)
{
    { session.BorrowLockedPrimary(transaction) } noexcept -> std::same_as<MYSQL*>;
};

namespace InventoryCollector
{
struct StatementCloser
{
    void operator()(MYSQL_STMT* statement) const noexcept { mysql_stmt_close(statement); }
};

using Statement = std::unique_ptr<MYSQL_STMT, StatementCloser>;
using BindFlag = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;

template<class Session, auto BorrowPrimary = &Session::BorrowLockedPrimary>
    requires requires(Session& session, ClearanceTransaction const& transaction)
    {
        { (session.*BorrowPrimary)(transaction) } noexcept -> std::same_as<MYSQL*>;
    }
class MySqlReader final
{
public:
    MySqlReader(Session& session, ClearanceTransaction const& transaction) noexcept
        : _session(session), _transaction(transaction), _connection((session.*BorrowPrimary)(transaction)) {}

    [[nodiscard]] bool Current() const noexcept
    {
        return _connection && (_session.*BorrowPrimary)(_transaction) == _connection &&
            Recovery::ReadbackWire::QueryExecutionDetail::SameConnection(_connection, _transaction.connection);
    }

    template<std::size_t N>
    [[nodiscard]] std::optional<typename CompleteReadbackResult<N>::Rows> Query(std::string const& sql,
        std::array<QueryColumn, N> const& columns, std::span<std::uint64_t const> parameters, std::size_t rowLimit)
    {
        if (!Current())
            return std::nullopt;

        Statement statement(mysql_stmt_init(_connection));
        if (!statement || mysql_stmt_prepare(statement.get(), sql.data(), static_cast<unsigned long>(sql.size())) ||
            mysql_stmt_param_count(statement.get()) != parameters.size() || !Current())
            return std::nullopt;

        // MYSQL_BIND accepts void* for input even though the parameter bytes
        // are owned here for this synchronous execution.
        std::vector<std::uint64_t> boundParameters(parameters.begin(), parameters.end());
        std::vector<MYSQL_BIND> inputs(parameters.size());
        for (std::size_t index = 0; index < inputs.size(); ++index)
        {
            inputs[index].buffer_type = MYSQL_TYPE_LONGLONG;
            inputs[index].buffer = &boundParameters[index];
            inputs[index].is_unsigned = true;
        }
#if MYSQL_VERSION_ID >= 80300
        if (mysql_stmt_bind_named_param(statement.get(), inputs.data(), inputs.size(), nullptr))
#else
        if (mysql_stmt_bind_param(statement.get(), inputs.data()))
#endif
            return std::nullopt;
        if (!Current() ||
            mysql_stmt_execute(statement.get()) || !Current() || mysql_stmt_field_count(statement.get()) != N ||
            mysql_stmt_store_result(statement.get()) || !Current())
            return std::nullopt;

        auto result = Fetch<N>(statement.get(), columns, rowLimit);
        if (mysql_stmt_close(statement.release()) || !Current())
            return std::nullopt;
        return result;
    }

private:
    template<std::size_t N>
    [[nodiscard]] std::optional<typename CompleteReadbackResult<N>::Rows> Fetch(MYSQL_STMT* statement,
        std::array<QueryColumn, N> const& columns, std::size_t rowLimit)
    {
        auto const count = mysql_stmt_num_rows(statement);
        if (count > rowLimit)
            return std::nullopt;

        using Recovery::ReadbackWire::QueryExecutionDetail::ResultCloser;
        std::unique_ptr<MYSQL_RES, ResultCloser> metadata(mysql_stmt_result_metadata(statement));
        if (!metadata || mysql_num_fields(metadata.get()) != N || !Current())
            return std::nullopt;
        auto const fields = mysql_fetch_fields(metadata.get());
        if (!fields)
            return std::nullopt;

        std::array<MYSQL_BIND, N> result{};
        std::array<std::vector<char>, N> buffers;
        std::array<unsigned long, N> lengths{};
        std::array<BindFlag, N> nulls{}, errors{};
        std::array<std::size_t, N> byteLimits{};
        for (std::size_t index = 0; index < N; ++index)
        {
            auto const& field = fields[index];
            auto const& column = columns[index];
            if (!field.name || std::string_view(field.name, field.name_length) != column.name ||
                !BinaryProjection(field))
                return std::nullopt;

            buffers[index].resize(column.bytes + 1);
            result[index].buffer_type = MYSQL_TYPE_BLOB;
            result[index].buffer = buffers[index].data();
            result[index].buffer_length = static_cast<unsigned long>(buffers[index].size());
            result[index].length = &lengths[index];
            result[index].is_null = &nulls[index];
            result[index].error = &errors[index];
            byteLimits[index] = column.bytes;
        }
        if (mysql_stmt_bind_result(statement, result.data()) || !Current())
            return std::nullopt;

        CompleteReadbackResult<N> captured(static_cast<std::size_t>(count), rowLimit, byteLimits);
        for (;;)
        {
            auto const status = mysql_stmt_fetch(statement);
            if (!Current() || mysql_stmt_errno(statement))
                return std::nullopt;
            if (status == MYSQL_NO_DATA)
            {
                if (!captured.Observe(FetchStatus::End))
                    return std::nullopt;
                return captured.Take();
            }
            if (status != 0)
                return std::nullopt;

            std::array<FetchedCell, N> cells{};
            for (std::size_t index = 0; index < N; ++index)
                cells[index] = {buffers[index], nulls[index] ? 0ul : lengths[index], bool(nulls[index]),
                    bool(errors[index])};
            if (!captured.Observe(FetchStatus::Row, cells))
                return std::nullopt;
        }
    }

    Session& _session;
    ClearanceTransaction const _transaction;
    MYSQL* const _connection;
};
}

// BorrowLockedPrimary must revalidate the exact primary connection and
// active transaction, schema and writer-exclusion witness on every call.
// The connection token for this adapter is mysql_thread_id(). The borrowed
// connection must have reconnect disabled and remain alive until the reader
// returns, even if the witness is lost. The enclosing operator attempt closes
// it on failure and retains control of commit and abandonment.
template<LockedInventorySession Session>
[[nodiscard]] std::optional<WholeInventoryObservation> ReadLockedMySqlInventory(Session& session,
    ClearanceTransaction const& transaction, std::uint32_t owner, std::span<std::uint32_t const> keys,
    std::string_view charactersSchema = {}) noexcept
{
    if (!transaction.Valid() || transaction.connection > std::numeric_limits<unsigned long>::max() ||
        charactersSchema.size() > 64 || charactersSchema.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string_view::npos)
        return std::nullopt;

    try
    {
        std::string schemaPrefix;
        if (!charactersSchema.empty())
            schemaPrefix = "`" + std::string(charactersSchema) + "`.";
        InventoryCollector::MySqlReader reader(session, transaction);
        auto observation = InventoryCollector::Collect(reader, owner, keys, schemaPrefix);
        if (!reader.Current())
            return std::nullopt;
        return observation;
    }
    catch (...)
    {
        return std::nullopt;
    }
}
}
