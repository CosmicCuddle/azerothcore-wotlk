#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace PB59::Custody
{
// Read-only transaction-event pin for the protected CALL path. The caller
// supplies the physical thread already pinned by the exclusive native lease.
// This is not a permit, a definition fence, a commit receipt or proof of rollback.
// Connection must expose Current(), ReadBound(), Bind() and Close(). The
// observer must have the required Performance Schema visibility; no fallback.
// The connection owner must outlive this pin. No other connection can be used.
template<class Connection>
class PreparedCallTransactionIdentity final
{
public:
    explicit PreparedCallTransactionIdentity(Connection& connection) noexcept : _connection(connection) {}
    PreparedCallTransactionIdentity(PreparedCallTransactionIdentity const&) = delete;
    PreparedCallTransactionIdentity& operator=(PreparedCallTransactionIdentity const&) = delete;

    [[nodiscard]] bool Capture(std::uint64_t physicalThread) noexcept
    {
        if (std::exchange(_attempted, true) || !physicalThread)
            return Refuse();
        auto const event = Observe(_connection, physicalThread);
        if (!event || !*event)
            return Refuse();
        _thread = physicalThread;
        _event = *event;
        return true;
    }

    [[nodiscard]] bool Verify() noexcept
    {
        if (!_thread || !_event)
            return Refuse();
        auto const event = Observe(_connection, _thread);
        if (!event || *event != _event)
            return Refuse();
        return true;
    }

    // Observation only. Revalidate the original event before copying it;
    // never export a cached event after a refused or closed lease.
    [[nodiscard]] std::optional<std::uint64_t> VerifiedEvent() noexcept
    {
        return Verify() ? std::optional<std::uint64_t>(_event) : std::nullopt;
    }

private:
    static std::optional<std::uint64_t> Observe(Connection& connection, std::uint64_t thread) noexcept
    {
        if (!connection.Current())
            return std::nullopt;
        constexpr std::string_view sql =
            "SELECT tx.EVENT_ID FROM performance_schema.events_transactions_current AS tx "
            "JOIN performance_schema.threads AS worker ON worker.THREAD_ID = tx.THREAD_ID "
            "WHERE tx.THREAD_ID = ? AND tx.THREAD_ID = PS_CURRENT_THREAD_ID() "
            "AND tx.END_EVENT_ID IS NULL AND tx.STATE = 'ACTIVE' "
            "AND tx.ACCESS_MODE = 'READ WRITE' AND tx.AUTOCOMMIT = 'NO' "
            "AND worker.INSTRUMENTED = 'YES' "
            "AND EXISTS (SELECT 1 FROM performance_schema.setup_instruments "
            "WHERE NAME = 'transaction' AND ENABLED = 'YES') "
            "AND 3 = (SELECT COUNT(*) FROM performance_schema.setup_consumers WHERE ENABLED = 'YES' "
            "AND NAME IN ('global_instrumentation', 'thread_instrumentation', 'events_transactions_current'))";
        auto inputs = Connection::Bind(thread);
        auto const event = connection.ReadBound(sql, inputs);
        return connection.Current() ? event : std::nullopt;
    }

    bool Refuse() noexcept
    {
        _attempted = true;
        _thread = _event = 0;
        _connection.Close();
        return false;
    }

    Connection& _connection;
    std::uint64_t _thread = 0, _event = 0;
    bool _attempted = false;
};
}
