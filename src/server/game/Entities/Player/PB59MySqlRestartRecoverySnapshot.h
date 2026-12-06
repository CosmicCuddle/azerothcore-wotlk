#pragma once

#include "PB59MySqlUnchangedRecoverySnapshot.h"
#include "PB59RestartRecoverySnapshot.h"

namespace PB59::Custody::RecoveryProof
{
template<MySqlReadOnlyRecoverySession Session>
[[nodiscard]] std::optional<CustodyStatusSnapshot> ReadNativeRestartRecoverySnapshot(Session& session,
    ClearanceTransaction const& observer, StartupFence const& fence, ReconciliationAttempt const& expected)
{
    auto const purpose = expected.approved.purpose;
    if (purpose != Purpose::RecordRestartMarker && purpose != Purpose::ClearRestart)
        return std::nullopt;
    return UnchangedSnapshotDetail::ReadNativeSnapshot(session, observer, fence, expected,
        [](auto& reader, auto const& attempt, auto const& timeline)
        {
            return ReadRestartRecoverySnapshot(reader, attempt, timeline);
        });
}
}
