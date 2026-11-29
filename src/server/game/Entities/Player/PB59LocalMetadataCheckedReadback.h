#pragma once

#include "PB59ReadbackSessionIdentity.h"
#include "PB59ReadbackTransactionControl.h"

namespace PB59::Recovery::ReadbackWire
{
// Dormant, one-shot diagnostic. No connection or attestation is reusable.
// External endpoint trust, dedicated read-only privileges, exclusion of DDL
// and competing writers are still required; two matching metadata checks
// alone do not prove stability between them. No receipt/custody/hold authority.
// Raw captured rows still require strict decoding and exact request binding.
[[nodiscard]] inline std::optional<BufferedReadbackRows> ExecuteLocalMetadataCheckedReadback(
    LocalReadbackSettings const& settings, std::span<std::uint64_t const> items) noexcept
{
    try
    {
        auto plan = BuildReadbackQueryPlan(items);
        if (!plan)
            return std::nullopt;
        auto session = SessionIdentityDetail::Open(settings);
        if (!session)
            return std::nullopt;
        auto* connection = session->connection.get();
        auto thread = session->thread;
        if (!MetadataExecutionDetail::Inspect(connection, thread, settings.schema) ||
            !QueryExecutionDetail::BeginReadOnlySnapshot(connection, thread))
            return std::nullopt;
        auto rows = QueryExecutionDetail::CaptureReadbackQueries(connection, thread, *plan);
        if (!rows || !MetadataExecutionDetail::Inspect(connection, thread, settings.schema) ||
            !SessionIdentityDetail::MatchesIdentity(connection, thread, settings))
            return std::nullopt;
        // The owner closes the connection (discarding the read-only snapshot)
        // before the caller sees any rows. Never retry or commit.
        return rows;
    }
    catch (...)
    {
        return std::nullopt;
    }
}
}
