#pragma once

#include "PB59MySqlWholeInventoryCollector.h"
#include "PB59UnchangedRecoverySnapshot.h"

namespace PB59::Custody::RecoveryProof
{
template<class Session>
concept MySqlReadOnlyRecoverySession = requires(Session& session, ClearanceTransaction const& observer)
{
    { session.CurrentStatusFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { session.BorrowReadOnlyStatus(observer) } noexcept -> std::same_as<MYSQL*>;
};

namespace UnchangedSnapshotDetail
{
template<MySqlReadOnlyRecoverySession Session>
struct ReadOnlyPrimary
{
    Session& session;
    StartupFence const& fence;

    [[nodiscard]] MYSQL* Borrow(ClearanceTransaction const& observer) noexcept
    {
        if (session.CurrentStatusFence() != fence)
            return nullptr;
        auto* const connection = session.BorrowReadOnlyStatus(observer);
        constexpr auto required = SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY;
        using ClientBool = decltype(mysql_more_results(connection));
        ClientBool reconnect = true;
        if (!connection || (connection->server_status & required) != required ||
            mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || reconnect)
            return nullptr;
        return connection;
    }
};

// The authenticated owner keeps this separate observer in one attested
// read-only snapshot. The caller finishes or closes it before handing
// off this observation. No transaction or topology authority is created.
template<MySqlReadOnlyRecoverySession Session, class ReadSnapshot>
std::optional<CustodyStatusSnapshot> ReadNativeSnapshot(Session& session, ClearanceTransaction const& observer,
    StartupFence const& fence, ReconciliationAttempt const& expected, ReadSnapshot read)
{
    if (!observer.Valid() || !fence.token ||
        fence.scope != expected.approved.target.scope || fence.timeline != expected.execution.timeline ||
        observer.connection == expected.execution.transaction.connection)
        return std::nullopt;
    ReadOnlyPrimary<Session> primary{session, fence};
    InventoryCollector::MySqlReader<decltype(primary), &decltype(primary)::Borrow> reader(primary, observer);
    auto result = read(reader, expected, fence.timeline);
    return result && reader.Current() ? std::move(result) : std::nullopt;
}
}

template<MySqlReadOnlyRecoverySession Session>
[[nodiscard]] std::optional<CustodyStatusSnapshot> ReadNativeLegacyRecoverySnapshot(Session& session,
    ClearanceTransaction const& observer, StartupFence const& fence, ReconciliationAttempt const& expected)
{
    auto const purpose = expected.approved.purpose;
    if (purpose != Purpose::ClearUnchanged && purpose != Purpose::ClearRecovered)
        return std::nullopt;
    return UnchangedSnapshotDetail::ReadNativeSnapshot(session, observer, fence, expected,
        [](auto& reader, auto const& attempt, auto const& timeline)
        {
            return ReadLegacyRecoverySnapshot(reader, attempt, timeline);
        });
}

template<MySqlReadOnlyRecoverySession Session>
[[nodiscard]] std::optional<CustodyStatusSnapshot> ReadNativeUnchangedRecoverySnapshot(Session& session,
    ClearanceTransaction const& observer, StartupFence const& fence, ReconciliationAttempt const& expected)
{
    if (expected.approved.purpose != Purpose::ClearUnchanged)
        return std::nullopt;
    return ReadNativeLegacyRecoverySnapshot(session, observer, fence, expected);
}
}
