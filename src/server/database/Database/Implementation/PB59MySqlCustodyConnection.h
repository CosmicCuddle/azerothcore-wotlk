#pragma once

#include "MySQLWorkaround.h"
#include "PB59PreparedCallCompletion.h"
#include "PB59PreparedCallTransactionIdentity.h"
#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace PB59::Custody
{
namespace RecoveryProof
{
class MySqlRecoveryFence;
template<class Authority, auto CurrentFence> class MySqlCustodyObserver;
}

// Physical lease for the typed grant and restart-marker adapters. The
// enclosing adapter owns the authenticated scope and statement allowlist.
class MySqlCustodyConnection final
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

    explicit MySqlCustodyConnection(Connection connection) noexcept : _connection(std::move(connection)) {}
    MySqlCustodyConnection(MySqlCustodyConnection const&) = delete;
    MySqlCustodyConnection& operator=(MySqlCustodyConnection const&) = delete;

    [[nodiscard]] bool Begin(std::uint64_t connectionId, bool repeatableRead = false) noexcept
    {
        return BeginTransaction(connectionId, repeatableRead, false);
    }

    // Restart marker and clearance leases pin a worker thread even on
    // direct calls. Independent termination still needs the separate fence.
    [[nodiscard]] bool BeginRestartRecovery(std::uint64_t connectionId) noexcept
    {
        return BeginTransaction(connectionId, true, true);
    }

    [[nodiscard]] bool Current() const noexcept
    {
        return _active && (!_physicalFenceRequested || _physicalThread) && Healthy() && InTransaction();
    }
    [[nodiscard]] MYSQL* Borrow() const noexcept { return Current() ? _connection.get() : nullptr; }
    void Invalidate() noexcept { _active = false; }
    void Close() noexcept
    {
        Invalidate();
        _connection.reset();
    }

    [[nodiscard]] bool Commit() noexcept
    {
        // Protected work must not use the ordinary commit path.
        if (_protectedCallStarted)
        {
            Close();
            return false;
        }
        bool const ready = Current() && ReadOne("SELECT CONNECTION_ID()", {}) == _connectionId &&
            MatchesPhysicalThread() && Current();
        bool const acknowledged = ready && mysql_commit(_connection.get()) == 0;
        Invalidate();
        bool const committed = acknowledged && Healthy() && !(_connection->server_status & SERVER_STATUS_IN_TRANS) &&
            MatchesPhysicalThread();
        Close();
        return committed;
    }

    template<class Parameter>
    [[nodiscard]] std::optional<std::uint64_t> Read(std::string_view sql,
        std::span<Parameter const> parameters) noexcept
    {
        std::array<MYSQL_BIND, 12> bindings{};
        if (!Current() || parameters.size() > bindings.size())
        {
            Invalidate();
            return std::nullopt;
        }
        return ReadBound(sql, BindParameters(parameters, bindings));
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadBound(std::string_view sql, std::span<MYSQL_BIND> inputs) noexcept
    {
        auto const result = Current() ? ReadOne(sql, inputs) : std::nullopt;
        if (result && Current())
            return result;
        Invalidate();
        return std::nullopt;
    }

    [[nodiscard]] bool Insert(std::string_view sql, std::span<MYSQL_BIND> inputs) noexcept
    {
        if (ExecuteMutation(sql, inputs) == 1)
            return true;
        Invalidate();
        return false;
    }

    [[nodiscard]] std::optional<std::uint64_t> ExecuteMutation(std::string_view sql,
        std::span<MYSQL_BIND> inputs) noexcept
    {
        // The protected adapter must use only its future fixed procedure path.
        if (_protectedCallStarted)
        {
            Close();
            return std::nullopt;
        }
        auto statement = Current() && MatchesPhysicalThread() ? Execute(sql, inputs) : Statement{};
        if (statement && !mysql_stmt_field_count(statement.get()))
        {
            auto const affected = mysql_stmt_affected_rows(statement.get());
            if (affected != static_cast<decltype(mysql_stmt_affected_rows(statement.get()))>(-1) &&
                mysql_stmt_close(statement.release()) == 0 && Current() && MatchesPhysicalThread())
                return affected;
        }
        Invalidate();
        return std::nullopt;
    }

    [[nodiscard]] static bool ValidSchema(std::string_view schema) noexcept
    {
        return !schema.empty() && schema.size() <= 64 && std::ranges::all_of(schema, [](char c)
        {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        });
    }

    [[nodiscard]] static MYSQL_BIND Param(std::string_view const& value) noexcept
    {
        auto bind = Bytes(value.data(), value.size());
        bind.buffer_type = MYSQL_TYPE_STRING;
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

    template<std::size_t N>
    [[nodiscard]] static MYSQL_BIND Param(std::array<std::uint8_t, N> const& value) noexcept
    {
        return Bytes(value.data(), value.size());
    }

    [[nodiscard]] static MYSQL_BIND Bytes(void const* data, std::size_t size) noexcept
    {
        MYSQL_BIND bind{};
        bind.buffer_type = MYSQL_TYPE_BLOB;
        bind.buffer = const_cast<void*>(size ? data : "");
        bind.buffer_length = static_cast<unsigned long>(size);
        return bind;
    }

    template<class... T>
    [[nodiscard]] static std::array<MYSQL_BIND, sizeof...(T)> Bind(T const&... values) noexcept
    {
        return {Param(values)...};
    }

    template<class Parameter, std::size_t N>
    [[nodiscard]] static std::span<MYSQL_BIND> BindParameters(std::span<Parameter const> parameters,
        std::array<MYSQL_BIND, N>& bindings) noexcept
    {
        if (parameters.size() > bindings.size())
            return {};
        for (std::size_t index = 0; index < parameters.size(); ++index)
            bindings[index] = std::visit([](auto const& value) { return Param(value); }, parameters[index]);
        return std::span(bindings).first(parameters.size());
    }

private:
    friend class RecoveryProof::MySqlRecoveryFence;
    template<class Authority, auto CurrentFence> friend class RecoveryProof::MySqlCustodyObserver;

    [[nodiscard]] bool BeginTransaction(std::uint64_t connectionId, bool repeatableRead,
        bool capturePhysicalThread) noexcept
    {
        if (std::exchange(_attempted, true))
            return false;

        _connectionId = connectionId;
        auto* const connection = _connection.get();
        using ClientBool = decltype(mysql_more_results(connection));
        ClientBool reconnect = true;
        if (!Healthy() || (connection->server_status & SERVER_STATUS_IN_TRANS) ||
            !(connection->server_status & SERVER_STATUS_AUTOCOMMIT) ||
            mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || reconnect ||
            ReadOne("SELECT CONNECTION_ID()", {}) != connectionId || !PreparePhysicalThread(capturePhysicalThread) ||
            (repeatableRead && (mysql_query(connection, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") ||
                !MatchesPhysicalThread())) ||
            !Healthy() || mysql_query(connection, "START TRANSACTION READ WRITE") || !InTransaction() || !Healthy() ||
            !MatchesPhysicalThread())
        {
            Close();
            return false;
        }
        _active = true;
        return true;
    }

    [[nodiscard]] bool PreparePhysicalThread(bool capture) noexcept
    {
        if (!capture || _physicalThread || _physicalFenceRequested)
            return MatchesPhysicalThread();
        _physicalThread = ReadOne("SELECT PS_CURRENT_THREAD_ID()", {}).value_or(0);
        return _physicalThread != 0;
    }

    [[nodiscard]] bool MatchesPhysicalThread() noexcept
    {
        if (_physicalThread)
            return ReadOne("SELECT PS_CURRENT_THREAD_ID()", {}) == _physicalThread;
        return !_physicalFenceRequested;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadIdleFenceScalar(std::uint64_t connectionId, std::string_view sql,
        std::span<MYSQL_BIND> inputs) noexcept
    {
        if (_attempted || (_connectionId && _connectionId != connectionId))
            return std::nullopt;
        _connectionId = connectionId;
        auto* const connection = _connection.get();
        using ClientBool = decltype(mysql_more_results(connection));
        ClientBool reconnect = true;
        if (!Healthy() || (connection->server_status & SERVER_STATUS_IN_TRANS) ||
            !(connection->server_status & SERVER_STATUS_AUTOCOMMIT) ||
            mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || reconnect)
            return std::nullopt;
        return ReadOne(sql, inputs);
    }

    [[nodiscard]] bool Healthy() const noexcept
    {
        auto* const connection = _connection.get();
        return connection && _connectionId && _connectionId == mysql_thread_id(connection) &&
            !mysql_errno(connection) && !mysql_warning_count(connection) && !mysql_more_results(connection);
    }

    [[nodiscard]] bool InTransaction() const noexcept
    {
        return _connection && (_connection->server_status & SERVER_STATUS_IN_TRANS) &&
            !(_connection->server_status & SERVER_STATUS_IN_TRANS_READONLY);
    }

    // Reserved for a future fixed protected-operation adapter. No existing
    // execution path calls these methods. Capture before the first CALL,
    // under the independently held recovery fence, and retain through commit.
    [[nodiscard]] bool CaptureProtectedCallIdentity(std::uint64_t expectedGeneration) noexcept
    {
        _protectedCallStarted = true;
        if (expectedGeneration && _physicalThread && Current() && MatchesPhysicalThread() &&
            _protectedCallIdentity.Capture(_physicalThread))
        {
            _protectedExpectedGeneration = expectedGeneration;
            _protectedCallPhase = ProtectedCallPhase::Captured;
            return true;
        }
        Close();
        return false;
    }

    enum class ProtectedCallPhase { None, Captured, LockInFlight, Locked, MutationInFlight, MutationComplete };
    enum class ProtectedCallKind { Lock, Mutation };

    // Private value-only observation for the future independent issuer.
    // This is neither a permit nor proof of the complete inventory or fence.
    struct MarkerHandoffObservation
    {
        std::uint64_t connection, thread, event, generation;
        std::optional<std::array<std::uint8_t, 32>> reservation;
        bool operator==(MarkerHandoffObservation const&) const = default;
    };

    [[nodiscard]] std::optional<MarkerHandoffObservation> ObserveMarkerHandoff(ProtectedCallKind next) noexcept
    {
        bool const ready = next == ProtectedCallKind::Lock ?
            _protectedCallPhase == ProtectedCallPhase::Captured && !_markerReservation :
            next == ProtectedCallKind::Mutation && _protectedCallPhase == ProtectedCallPhase::Locked &&
                _markerReservation.has_value();
        if (ready && Current() && _physicalThread && _protectedExpectedGeneration && MatchesPhysicalThread())
        {
            auto const event = _protectedCallIdentity.VerifiedEvent();
            if (event && Current())
                return MarkerHandoffObservation{_connectionId, _physicalThread, *event,
                    _protectedExpectedGeneration, _markerReservation};
        }
        Close();
        return std::nullopt;
    }

    // Data returned by the future independent issuer only after its final
    // authorization insert is durably acknowledged. This value check is
    // not authentication or proof of inventory verification or a held fence.
    struct MarkerFinalAuthorizationReceipt
    {
        MarkerHandoffObservation handoff;
        std::array<std::uint8_t, 32> permit;
    };

    // No polling or retry while holding the store lock. Missing, uncertain
    // or mismatched issuer acknowledgement terminates the worker lease.
    [[nodiscard]] bool AcceptMarkerFinalAuthorization(
        std::optional<MarkerFinalAuthorizationReceipt> const& acknowledged) noexcept
    {
        if (!_markerFinalPermit && acknowledged && _markerReservation &&
            acknowledged->permit != *_markerReservation &&
            std::ranges::any_of(acknowledged->permit, [](auto byte) { return byte != 0; }))
        {
            auto const current = ObserveMarkerHandoff(ProtectedCallKind::Mutation);
            if (current && *current == acknowledged->handoff)
            {
                _markerFinalPermit = acknowledged->permit;
                return true;
            }
        }
        Close();
        return false;
    }

    // Admission for the next fixed protected procedure. This is a private
    // preflight, not permission to execute arbitrary SQL. The future adapter
    // must hold its independent authority fence and use the same connection.
    template<class VerifyAuthority>
    [[nodiscard]] bool BeginProtectedCall(ProtectedCallKind kind, VerifyAuthority&& verifyAuthority) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<bool, VerifyAuthority&>);
        bool const lock = kind == ProtectedCallKind::Lock;
        bool const ordered = lock ? _protectedCallPhase == ProtectedCallPhase::Captured :
            kind == ProtectedCallKind::Mutation && _protectedCallPhase == ProtectedCallPhase::Locked;
        if (!ordered || !Current() || !MatchesPhysicalThread() || !_protectedCallIdentity.Verify() ||
            !verifyAuthority() || !_protectedCallIdentity.Verify() || !Current())
        {
            Close();
            return false;
        }
        _protectedCallPhase = lock ? ProtectedCallPhase::LockInFlight : ProtectedCallPhase::MutationInFlight;
        return true;
    }

    // The statement must have been executed on this exclusive connection,
    // using the future fixed protected-operation allowlist. Ordinary Execute
    // is deliberately unchanged: it rejects pending result sets.
    template<class VerifyAuthority>
    [[nodiscard]] std::optional<std::uint64_t> CompleteProtectedCall(
        Statement statement, ProtectedCallKind kind, VerifyAuthority&& verifyAuthority) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<bool, VerifyAuthority&>);
        bool const lock = kind == ProtectedCallKind::Lock;
        bool const ordered = lock ? _protectedCallPhase == ProtectedCallPhase::LockInFlight :
            kind == ProtectedCallKind::Mutation && _protectedCallPhase == ProtectedCallPhase::MutationInFlight;
        auto result = FinishPreparedCallScalar(_connection, std::move(statement), _connectionId,
            [&]() noexcept
            {
                return ordered && Current() && MatchesPhysicalThread() &&
                    _protectedCallIdentity.Verify() && verifyAuthority() &&
                    _protectedCallIdentity.Verify() && Current();
            }, [this, lock](std::uint64_t value) noexcept
            { return lock ? _protectedExpectedGeneration != 0 && value == _protectedExpectedGeneration : value == 1; });
        // The lock response must match the reviewed root generation pinned
        // at capture. The final mutation must return exactly one.
        if (!result)
        {
            Close();
            return std::nullopt;
        }
        _protectedCallPhase = lock ? ProtectedCallPhase::Locked : ProtectedCallPhase::MutationComplete;
        return result;
    }

    // Provisional marker-only routine names; no production procedure or
    // runtime caller exists yet. The independent issuer supplies each permit
    // and the trusted adapter holds the authority fence through commit.
    // Never accept SQL or routine identifiers from the caller.
    template<class VerifyAuthority>
    [[nodiscard]] std::optional<std::uint64_t> ExecuteProtectedMarkerCall(
        ProtectedCallKind kind, std::array<std::uint8_t, 32> const permit,
        VerifyAuthority&& verifyAuthority) noexcept
    {
        // Snapshot the input before authority callbacks; the second stage
        // requires a different token and a successful fixed lock CALL.
        bool const lock = kind == ProtectedCallKind::Lock;
        if (!std::ranges::any_of(permit, [](auto byte) { return byte != 0; }) ||
            (!lock && (!_markerReservation || *_markerReservation == permit ||
                !_markerFinalPermit || *_markerFinalPermit != permit)) ||
            !BeginProtectedCall(kind, verifyAuthority))
        {
            Close();
            return std::nullopt;
        }
        constexpr std::string_view lockSql = "CALL pb59_lock_restart_marker(?)";
        constexpr std::string_view recordSql = "CALL pb59_record_restart_marker(?)";
        auto const sql = kind == ProtectedCallKind::Lock ? lockSql : recordSql;
        auto inputs = Bind(permit);
        Statement statement(mysql_stmt_init(_connection.get()));
        auto refuse = [&]() noexcept -> std::optional<std::uint64_t>
        {
            statement.reset();
            Close();
            return std::nullopt;
        };
        if (!statement || mysql_stmt_prepare(statement.get(), sql.data(), static_cast<unsigned long>(sql.size())) ||
            mysql_stmt_param_count(statement.get()) != inputs.size() || !Current() || mysql_stmt_errno(statement.get()))
            return refuse();
#if MYSQL_VERSION_ID >= 80300
        if (mysql_stmt_bind_named_param(statement.get(), inputs.data(), inputs.size(), nullptr))
#else
        if (mysql_stmt_bind_param(statement.get(), inputs.data()))
#endif
            return refuse();
        if (!Current() || mysql_stmt_errno(statement.get()) || mysql_stmt_execute(statement.get()))
            return refuse();
        // Pending CALL results are expected here. Do not use ordinary Execute's
        // post-execute Healthy() check before the strict completion consumer.
        auto result = CompleteProtectedCall(std::move(statement), kind, verifyAuthority);
        if (result && lock)
            _markerReservation = permit;
        return result;
    }

    // Private, not wired to a runtime caller. The independent authority
    // fence must already be held across this entire call, including COMMIT.
    // False means not acknowledged, never proof that work was not applied.
    template<class VerifyAuthority>
    [[nodiscard]] bool CommitProtectedMutation(VerifyAuthority&& verifyAuthority) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<bool, VerifyAuthority&>);
        bool const ready = _protectedCallPhase == ProtectedCallPhase::MutationComplete &&
            Current() && MatchesPhysicalThread() && _protectedCallIdentity.Verify() &&
            verifyAuthority() && _protectedCallIdentity.Verify() && Current();
        bool const acknowledged = ready && mysql_commit(_connection.get()) == 0;
        // Match the ordinary commit path's post-commit physical-session
        // attestation. The transaction is over: retire the active lease
        // before the read-only identity query, and never retry COMMIT.
        Invalidate();
        bool const committed = acknowledged && Healthy() &&
            !(_connection->server_status & SERVER_STATUS_IN_TRANS) &&
            MatchesPhysicalThread() && Healthy() &&
            !(_connection->server_status & SERVER_STATUS_IN_TRANS);
        Close();
        return committed;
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
        if (!Healthy() || (_active && !InTransaction()) || mysql_stmt_execute(statement.get()) || !Healthy())
            return {};
        return statement;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadOne(std::string_view sql, std::span<MYSQL_BIND> inputs) noexcept
    {
        // The statement must be destroyed before its bound storage on
        // every error path, not only when explicit close succeeds.
        std::uint64_t value = 0;
        using BindFlag = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;
        BindFlag null = false, error = false;
        auto result = Param(value);
        result.is_null = &null;
        result.error = &error;
        auto statement = Execute(sql, inputs);
        if (!statement || mysql_stmt_field_count(statement.get()) != 1 || mysql_stmt_store_result(statement.get()) ||
            mysql_stmt_num_rows(statement.get()) != 1 || !Healthy())
            return std::nullopt;
        if (mysql_stmt_bind_result(statement.get(), &result) || mysql_stmt_fetch(statement.get()) || null || error ||
            mysql_stmt_fetch(statement.get()) != MYSQL_NO_DATA || mysql_stmt_close(statement.release()) || !Healthy())
            return std::nullopt;
        return value;
    }

    Connection _connection;
    std::uint64_t _connectionId = 0;
    std::uint64_t _physicalThread = 0;
    bool _physicalFenceRequested = false;
    bool _attempted = false;
    bool _active = false;
    std::optional<std::array<std::uint8_t, 32>> _markerReservation;
    std::optional<std::array<std::uint8_t, 32>> _markerFinalPermit;
    std::uint64_t _protectedExpectedGeneration = 0;
    bool _protectedCallStarted = false;
    ProtectedCallPhase _protectedCallPhase = ProtectedCallPhase::None;
    PreparedCallTransactionIdentity<MySqlCustodyConnection> _protectedCallIdentity{*this};
};

struct MySqlCustodySessionSettings
{
    std::string custodySchema, charactersSchema, mysqlAccount, mysqlRole;
    std::uint32_t metadataLockWaitSeconds = 0, rowLockWaitSeconds = 0;

    [[nodiscard]] bool Valid() const noexcept
    {
        return MySqlCustodyConnection::ValidSchema(custodySchema) &&
            MySqlCustodyConnection::ValidSchema(charactersSchema) && custodySchema != charactersSchema &&
            !mysqlAccount.empty() && mysqlAccount.size() <= 288 && mysqlAccount.find('\0') == std::string::npos &&
            !mysqlRole.empty() && mysqlRole != "NONE" && mysqlRole.size() <= 512 &&
            mysqlRole.find('\0') == std::string::npos &&
            metadataLockWaitSeconds && rowLockWaitSeconds;
    }

    [[nodiscard]] bool Verify(MySqlCustodyConnection& connection) const noexcept
    {
        if (!Valid())
            return false;

        constexpr std::string_view sql =
            "SELECT CAST(DATABASE() AS BINARY) = ? AND CAST(CURRENT_USER() AS BINARY) = ? "
            "AND CAST(CURRENT_ROLE() AS BINARY) = ? AND @@SESSION.lock_wait_timeout = ? "
            "AND @@SESSION.innodb_lock_wait_timeout = ? "
            "AND (FIND_IN_SET('STRICT_ALL_TABLES', @@SESSION.sql_mode) "
            "OR FIND_IN_SET('STRICT_TRANS_TABLES', @@SESSION.sql_mode))";
        auto input = MySqlCustodyConnection::Bind(std::string_view(custodySchema), std::string_view(mysqlAccount),
            std::string_view(mysqlRole), metadataLockWaitSeconds, rowLockWaitSeconds);
        return connection.ReadBound(sql, input) == 1;
    }
};
}
