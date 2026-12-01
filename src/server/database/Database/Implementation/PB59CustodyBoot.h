#pragma once

#include "PB59CustodyWriter.h"

namespace PB59::Custody
{
enum class BootStatus { Unconfirmed, Unresolved, Ready };
enum class GrantIsolation { Unverified, Refused, Accepted };

namespace Statement
{
    inline constexpr std::string_view CountStores =
        "SELECT COUNT(*) FROM (SELECT installation_id FROM pb59_custody_store LIMIT 2) AS custody_scopes";
    inline constexpr std::string_view ReadStore =
        "SELECT last_generation FROM pb59_custody_store WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ?";
    inline constexpr std::string_view HasUnresolvedCustody =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_active_owner) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_active_item) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt WHERE kind = 1 AND cleared_at IS NULL) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt AS c "
        "WHERE c.kind = 2 AND NOT EXISTS (SELECT 1 FROM pb59_custody_attempt AS r "
        "WHERE r.installation_id = c.installation_id AND r.realm_id = c.realm_id "
        "AND r.generation = c.root_generation AND r.ordinal = c.root_ordinal AND r.kind = 1 "
        "AND r.owner_guid = c.owner_guid AND r.owner_incarnation = c.owner_incarnation "
        "AND r.session_incarnation = c.session_incarnation AND r.cleared_at IS NOT NULL))";
}

// The caller must prove that provisioning/restore identity and writer
// exclusion remain valid across boot. The session must own the authenticated
// primary connection. It must accept the effective grant audit for this
// scope and endpoint, then confirm identity continuity, the expected format,
// table shape and InnoDB engines before opening one read-only snapshot.
// Unavailable, incomplete, extra or nonnumeric results are not integers.
template<class Session>
concept StartupSession = requires(Session& session, StoreScope const& scope, std::string_view sql,
    std::span<Parameter const> params)
{
    { session.CheckGrantIsolation(scope) } noexcept -> std::same_as<GrantIsolation>;
    { session.BeginReadOnlyAttested() } noexcept -> std::same_as<bool>;
    { session.ReadInteger(sql, params) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.FinishReadOnly() } noexcept -> std::same_as<bool>;
    { session.Abandon() } noexcept -> std::same_as<void>;
};

template<StartupSession Session>
[[nodiscard]] BootStatus InspectBeforeUpdates(Session& session, StoreScope const& scope) noexcept
{
    if (!scope.Valid())
        return BootStatus::Unconfirmed;
    std::array const params{Parameter(scope.installation), Parameter(scope.realm),
        Parameter(Format), Parameter(scope.epoch)};
    if (session.CheckGrantIsolation(scope) != GrantIsolation::Accepted || !session.BeginReadOnlyAttested() ||
        session.ReadInteger(Statement::CountStores, {}) != 1 ||
        !session.ReadInteger(Statement::ReadStore, params))
    {
        session.Abandon();
        return BootStatus::Unconfirmed;
    }
    auto const unresolved = session.ReadInteger(Statement::HasUnresolvedCustody, {});
    if (!unresolved || *unresolved > 1 || !session.FinishReadOnly())
    {
        session.Abandon();
        return BootStatus::Unconfirmed;
    }
    return *unresolved ? BootStatus::Unresolved : BootStatus::Ready;
}
}
