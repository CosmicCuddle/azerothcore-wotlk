#include "PB59PreparedCallTransactionIdentity.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <type_traits>

struct Connection
{
    bool active = true, loseAfterRead = false;
    std::uint64_t thread = 7;
    std::optional<std::uint64_t> event = 42;
    unsigned reads = 0, closes = 0;
    bool Current() const noexcept { return active; }
    void Close() noexcept { active = false; ++closes; }
    static auto Bind(std::uint64_t thread) noexcept { return std::array{thread}; }
    std::optional<std::uint64_t> ReadBound(std::string_view sql, std::array<std::uint64_t, 1> inputs) noexcept
    {
        ++reads;
        // Validate the fixed query contract; SQL semantics are not simulated.
        for (auto term : {"tx.EVENT_ID", "tx.THREAD_ID = ?", "PS_CURRENT_THREAD_ID()", "END_EVENT_ID IS NULL",
            "STATE = 'ACTIVE'", "ACCESS_MODE = 'READ WRITE'", "AUTOCOMMIT = 'NO'", "worker.INSTRUMENTED = 'YES'",
            "NAME = 'transaction' AND ENABLED = 'YES'", "3 = (SELECT COUNT(*)", "global_instrumentation",
            "thread_instrumentation", "events_transactions_current"})
            if (sql.find(term) == std::string_view::npos) std::abort();
        if (loseAfterRead) active = false;
        return inputs[0] == thread ? event : std::nullopt;
    }
};

int main()
{
    using Pin = PB59::Custody::PreparedCallTransactionIdentity<Connection>;
    static_assert(!std::is_copy_constructible_v<Pin> && !std::is_move_constructible_v<Pin>);
    unsigned checks = 0;
    auto check = [&](bool ok) { if (!ok) std::abort(); ++checks; };
    {
        Connection c; Pin p(c);
        check(p.Capture(7)); check(p.Verify()); check(p.Verify());
        check(c.reads == 3 && c.closes == 0 && c.active);
        c.event = 43; // same connection and physical thread, new event
        check(!p.Verify()); check(!c.active && c.closes == 1);
        check(!p.Verify()); check(c.reads == 4);
    }
    for (unsigned fault = 0; fault < 6; ++fault)
    {
        Connection c; Pin p(c);
        if (fault == 0) c.active = false;
        if (fault == 1) c.event = std::nullopt;
        if (fault == 2) c.event = 0;
        if (fault == 3) c.thread = 8;
        if (fault == 4) c.loseAfterRead = true;
        check(!p.Capture(fault == 5 ? 0 : 7));
        check(!c.active && c.closes == 1);
        check(c.reads == (fault == 0 || fault == 5 ? 0u : 1u));
        check(!p.Capture(7));
    }
    for (unsigned fault = 0; fault < 4; ++fault)
    {
        Connection c; Pin p(c);
        check(p.Capture(7));
        if (fault == 0) c.event = std::nullopt;
        if (fault == 1) c.thread = 8;
        if (fault == 2) c.active = false;
        if (fault == 3) c.loseAfterRead = true;
        check(!p.Verify()); check(!c.active && c.closes == 1);
    }
    {
        Connection c; Pin p(c);
        check(p.Capture(7)); check(!p.Capture(7));
        check(c.reads == 1 && c.closes == 1);
    }
    {
        Connection a, b; Pin first(a), second(b);
        check(first.Capture(7)); check(second.Capture(7));
        a.event = 43; check(!first.Verify());
        check(a.closes == 1 && b.closes == 0);
        check(second.Verify()); check(b.reads == 2 && b.active);
    }
    {
        Connection c; Pin p(c);
        check(!p.Verify()); check(c.reads == 0 && c.closes == 1);
        check(!p.Capture(7));
    }
    std::cout << checks << " scripted identity assertions passed\n";
}
