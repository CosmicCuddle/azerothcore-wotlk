#pragma once

#include "MySQLWorkaround.h"
#include "PB59ProtectedGrantWriter.h"
#include <memory>
#include <string>
#include <type_traits>

namespace PB59::Custody
{
// Owns a dedicated, already attested writer connection. Its default schema
// must be the custody schema. The separately attested Characters schema
// is explicitly named for both inserts. The provider still owns attestation
// of the endpoint, principal, schema/triggers, durability and writer exclusion.
class MySqlGrantTransaction final
{
    struct CloseConnection
    {
        void operator()(MYSQL* connection) const noexcept { mysql_close(connection); }
    };
    struct CloseStatement
    {
        void operator()(MYSQL_STMT* statement) const noexcept { mysql_stmt_close(statement); }
    };
    using Statement = std::unique_ptr<MYSQL_STMT, CloseStatement>;

public:
    using Connection = std::unique_ptr<MYSQL, CloseConnection>;

    explicit MySqlGrantTransaction(Connection connection) noexcept : _connection(std::move(connection)) {}
    MySqlGrantTransaction(MySqlGrantTransaction const&) = delete;
    MySqlGrantTransaction& operator=(MySqlGrantTransaction const&) = delete;

    [[nodiscard]] bool Begin(InventoryWriterTransaction const& transaction, std::string_view characters) noexcept
    {
        if (std::exchange(_attempted, true))
            return false;

        _transaction = transaction;
        auto* const connection = _connection.get();
        using ClientBool = decltype(mysql_more_results(connection));
        ClientBool reconnect = true;
        if (!transaction.Valid() || !ValidSchema(characters) || !Healthy() ||
            (connection->server_status & SERVER_STATUS_IN_TRANS) ||
            !(connection->server_status & SERVER_STATUS_AUTOCOMMIT) ||
            mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || reconnect ||
            ReadOne("SELECT CONNECTION_ID()", {}) != transaction.connection ||
            mysql_query(connection, "START TRANSACTION READ WRITE") || !InTransaction() || !Healthy())
        {
            Abandon();
            return false;
        }

        std::ranges::copy(characters, _characters.begin());
        _charactersSize = characters.size();
        _active = true;
        return true;
    }

    [[nodiscard]] std::optional<InventoryWriterTransaction> CurrentInventoryWrite() const noexcept
    {
        if (!_active || !Healthy() || !InTransaction())
            return std::nullopt;
        return _transaction;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(InventoryWriterTransaction const& transaction,
        std::string_view sql, std::span<Parameter const> parameters) noexcept
    {
        constexpr std::array allowed{InventoryWriterStatement::LockGeneration,
            GrantStatement::LockRoot, GrantStatement::CountOriginals, GrantStatement::CountActiveOriginals,
            GrantStatement::LockOriginalAt, GrantStatement::LockSet, GrantStatement::CountCandidates,
            GrantStatement::LockCandidateAt, GrantStatement::IsActiveOriginal};
        if (CurrentInventoryWrite() != transaction || std::ranges::find(allowed, sql) == allowed.end())
            return FailRead();

        auto const value = ReadOne(sql, parameters);
        if (!value || CurrentInventoryWrite() != transaction)
            return FailRead();
        return value;
    }

    // No REPLACE and no upsert. A collision on the instance GUID or on the
    // inventory owner/bag/slot causes the entire transaction to be discarded.
    [[nodiscard]] bool InsertGrant(InventoryWriterTransaction const& transaction, GrantSavePermit& permit,
        GrantStorageRow row) noexcept
    {
        if (CurrentInventoryWrite() != transaction || !row.owner || !row.item || !row.entry ||
            !row.position || static_cast<std::uint8_t>(row.position) != row.slot || row.bag == row.item ||
            row.duration < 0 || row.charges.empty() || row.charges.size() > 255 ||
            row.enchantments.empty() || row.enchantments.size() > 65535 || row.text.size() > 65535 ||
            !permit.Consume(transaction, row.owner, row.item))
            return FailWrite();

        try
        {
            std::string const prefix = "INSERT INTO `" + std::string(_characters.data(), _charactersSize) + "`.";
            constexpr std::uint32_t singleItem = 1;
            std::string_view const charges = row.charges, enchantments = row.enchantments, itemText = row.text;
            auto instance = Bind(row.entry, row.owner, row.creator, row.giftCreator, singleItem,
                row.duration, charges, row.flags, enchantments, row.randomProperty,
                row.durability, row.playedTime, itemText, row.item);
            auto link = Bind(row.owner, row.bag, row.slot, row.item);
            if (!Insert(transaction, prefix + "item_instance "
                    "(itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, charges, flags, "
                    "enchantments, randomPropertyId, durability, playedTime, text, guid) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", instance) ||
                !Insert(transaction, prefix + "character_inventory (guid, bag, slot, item) VALUES (?, ?, ?, ?)", link))
                return FailWrite();
            _inserted = true;
            permit._staged.emplace(std::move(row));
            return true;
        }
        catch (...)
        {
            return FailWrite();
        }
    }

    [[nodiscard]] bool CommitDurably(InventoryWriterTransaction const& transaction) noexcept
    {
        bool const ready = _inserted && CurrentInventoryWrite() == transaction &&
            ReadOne("SELECT CONNECTION_ID()", {}) == transaction.connection &&
            CurrentInventoryWrite() == transaction;
        // Close even after a failed acknowledgement. Neither the connection
        // nor an unconfirmed commit is returned to a pool or retried.
        bool const committed = ready && mysql_commit(_connection.get()) == 0 && Healthy() && !InTransaction();
        Abandon();
        return committed;
    }

    void Abandon() noexcept
    {
        _active = false;
        _connection.reset();
    }

private:
    [[nodiscard]] static bool ValidSchema(std::string_view schema) noexcept
    {
        return !schema.empty() && schema.size() <= 64 && std::ranges::all_of(schema, [](char c)
        {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        });
    }

    [[nodiscard]] bool Healthy() const noexcept
    {
        auto* const connection = _connection.get();
        return connection && _transaction.connection == mysql_thread_id(connection) &&
            !mysql_errno(connection) && !mysql_warning_count(connection) && !mysql_more_results(connection);
    }

    [[nodiscard]] bool InTransaction() const noexcept
    {
        return _connection && (_connection->server_status & SERVER_STATUS_IN_TRANS) &&
            !(_connection->server_status & SERVER_STATUS_IN_TRANS_READONLY);
    }

    [[nodiscard]] static MYSQL_BIND Param(std::string_view const& value) noexcept
    {
        MYSQL_BIND bind{};
        bind.buffer_type = MYSQL_TYPE_STRING;
        bind.buffer = const_cast<char*>(value.empty() ? "" : value.data());
        bind.buffer_length = static_cast<unsigned long>(value.size());
        return bind;
    }

    template<std::integral T>
    [[nodiscard]] static MYSQL_BIND Param(T const& value) noexcept
    {
        static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
        MYSQL_BIND bind{};
        if constexpr (sizeof(T) == 1)
            bind.buffer_type = MYSQL_TYPE_TINY;
        else if constexpr (sizeof(T) == 2)
            bind.buffer_type = MYSQL_TYPE_SHORT;
        else if constexpr (sizeof(T) == 4)
            bind.buffer_type = MYSQL_TYPE_LONG;
        else
            bind.buffer_type = MYSQL_TYPE_LONGLONG;
        // The C API uses a mutable pointer for parameters it reads.
        bind.buffer = const_cast<T*>(&value);
        bind.is_unsigned = std::is_unsigned_v<T>;
        return bind;
    }

    template<class... T>
    [[nodiscard]] static std::array<MYSQL_BIND, sizeof...(T)> Bind(T const&... values) noexcept
    {
        return std::array{Param(values)...};
    }

    [[nodiscard]] Statement Execute(std::string_view sql, std::span<MYSQL_BIND> inputs) noexcept
    {
        if (!Healthy())
            return {};
        Statement statement(mysql_stmt_init(_connection.get()));
        if (!statement || mysql_stmt_prepare(statement.get(), sql.data(), static_cast<unsigned long>(sql.size())) ||
            mysql_stmt_param_count(statement.get()) != inputs.size() || !Healthy())
            return {};
        if (!inputs.empty())
        {
#if MYSQL_VERSION_ID >= 80300
            if (mysql_stmt_bind_named_param(statement.get(), inputs.data(), inputs.size(), nullptr))
#else
            if (mysql_stmt_bind_param(statement.get(), inputs.data()))
#endif
                return {};
        }
        // Healthy checks warnings on this connection immediately after execution.
        if (!Healthy() || (_active && !InTransaction()) || mysql_stmt_execute(statement.get()) || !Healthy())
            return {};
        return statement;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadOne(std::string_view sql,
        std::span<Parameter const> parameters) noexcept
    {
        std::array<MYSQL_BIND, 12> inputs{};
        if (parameters.size() > inputs.size())
            return std::nullopt;
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            if (auto number = std::get_if<std::uint64_t>(&parameters[i]))
                inputs[i] = Param(*number);
            else
            {
                auto const& bytes = std::get<RestoreEpoch>(parameters[i]);
                inputs[i].buffer_type = MYSQL_TYPE_BLOB;
                inputs[i].buffer = const_cast<std::uint8_t*>(bytes.data());
                inputs[i].buffer_length = bytes.size();
            }
        }
        auto statement = Execute(sql, std::span(inputs).first(parameters.size()));
        if (!statement || mysql_stmt_field_count(statement.get()) != 1 || mysql_stmt_store_result(statement.get()) ||
            mysql_stmt_num_rows(statement.get()) != 1 || !Healthy())
            return std::nullopt;
        std::uint64_t value = 0;
        auto result = Param(value);
        using BindFlag = std::remove_pointer_t<decltype(result.is_null)>;
        BindFlag null = false, error = false;
        result.is_null = &null;
        result.error = &error;
        if (mysql_stmt_bind_result(statement.get(), &result) || mysql_stmt_fetch(statement.get()) || null || error ||
            mysql_stmt_fetch(statement.get()) != MYSQL_NO_DATA || mysql_stmt_close(statement.release()) || !Healthy())
            return std::nullopt;
        return value;
    }

    [[nodiscard]] bool Insert(InventoryWriterTransaction const& transaction, std::string_view sql,
        std::span<MYSQL_BIND> inputs) noexcept
    {
        if (CurrentInventoryWrite() != transaction)
            return false;
        auto statement = Execute(sql, inputs);
        return statement && !mysql_stmt_field_count(statement.get()) && mysql_stmt_affected_rows(statement.get()) == 1 &&
            mysql_stmt_close(statement.release()) == 0 && CurrentInventoryWrite() == transaction;
    }

    [[nodiscard]] bool FailWrite() noexcept
    {
        _active = false;
        return false;
    }

    [[nodiscard]] std::nullopt_t FailRead() noexcept
    {
        _active = false;
        return std::nullopt;
    }

    Connection _connection;
    InventoryWriterTransaction _transaction;
    std::array<char, 64> _characters{};
    std::size_t _charactersSize = 0;
    bool _attempted = false;
    bool _active = false;
    bool _inserted = false;
};
}
