#pragma once

#include "PB59RecoveryProofPolicy.h"

namespace PB59::Custody::RecoveryProof
{
struct MySqlRecoveryPrimary
{
    ClearanceDigest timeline;
    std::string serverUuid;

    bool operator==(MySqlRecoveryPrimary const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return RestartGrantDetail::Nonzero(timeline) && serverUuid.size() == 36 &&
            serverUuid.find('\0') == std::string::npos;
    }
};

struct PhysicalRecoveryIdentity
{
    ExecutionLease execution;
    MySqlRecoveryPrimary primary;
    std::uint64_t workerThread, observerConnection, observerThread;

    bool operator==(PhysicalRecoveryIdentity const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return execution.Valid() && primary.Valid() && execution.timeline == primary.timeline &&
            workerThread && observerConnection && observerThread && workerThread != observerThread &&
            execution.transaction.connection != observerConnection;
    }
};
}
