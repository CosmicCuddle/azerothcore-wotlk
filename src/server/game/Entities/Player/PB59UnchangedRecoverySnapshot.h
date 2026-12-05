#pragma once

#include "PB59GatewayReconciliation.h"
#include "PB59WholeInventoryCollector.h"

namespace PB59::Custody::RecoveryProof
{
namespace UnchangedSnapshotDetail
{
using namespace InventoryCollector;

inline constexpr std::string_view StoreKey = "installation_id = ? AND realm_id = ?";
inline constexpr std::string_view RootKey = "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ?";
inline constexpr std::string_view ChildKey =
    "installation_id = ? AND realm_id = ? AND root_generation = ? AND root_ordinal = ?";
inline constexpr std::string_view MemberKey =
    "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? "
    "ORDER BY pb59_custody_member.`position`";
inline constexpr std::array StoreColumns{
    QueryColumn{"last_generation", 20}, QueryColumn{"format_version", 20}, QueryColumn{"restore_epoch", 16}};
inline constexpr std::array RootColumns{QueryColumn{"kind", 3},
    QueryColumn{"root_generation", 20}, QueryColumn{"root_ordinal", 20}, QueryColumn{"owner_guid", 10},
    QueryColumn{"owner_incarnation", 20}, QueryColumn{"session_incarnation", 20}, QueryColumn{"operation_ticket", 20},
    QueryColumn{"stamp_session", 20}, QueryColumn{"stamp_revision", 20}, QueryColumn{"item_count", 3},
    QueryColumn{"receipt_slot", 3}, QueryColumn{"receipt_serial", 20}, QueryColumn{"save_sequence", 20},
    QueryColumn{"cleared_at", 26}, QueryColumn{"resolved_by", 128}, QueryColumn{"resolution_code", 3},
    QueryColumn{"evidence_digest", 32}};
inline constexpr std::array MemberColumns{QueryColumn{"position", 3}, QueryColumn{"item_guid", 10}};
inline constexpr std::array OwnerColumn{QueryColumn{"owner_guid", 10}};
inline constexpr std::array ItemColumn{QueryColumn{"item_guid", 10}};
inline constexpr std::array ArtifactColumn{QueryColumn{"ordinal", 20}};

template<std::size_t N, std::size_t Keys, class Reader>
auto ReadRows(Reader& reader, std::array<QueryColumn, N> const& columns, std::string_view table,
    std::string_view predicate, std::array<std::uint64_t, Keys> const& keys, std::size_t maxRows)
{
    std::array<std::uint64_t, Keys + 1> parameters{};
    std::ranges::copy(keys, parameters.begin());
    parameters.back() = maxRows + 1;
    auto rows = reader.Query(Select(columns, table, predicate, {}, ReadMode::ConsistentSnapshot),
        columns, parameters, std::max<std::size_t>(1, maxRows));
    if (rows && rows->size() > maxRows)
        rows.reset();
    return rows;
}

inline bool ReadRoot(CompleteReadbackResult<RootColumns.size()>::OwnedRow const& row,
    CustodyStatusSnapshot& snapshot, std::uint32_t& itemCount)
{
    auto const cells = Views<RootColumns.size()>(row);
    unsigned kind = 0;
    auto& original = snapshot.original;
    if (!Integer(cells[0], kind) || kind != 1 || cells[1] || cells[2] ||
        !Integer(cells[3], original.owner) || !Integer(cells[4], original.ownerIncarnation) ||
        !Integer(cells[5], original.sessionIncarnation) || !Integer(cells[6], original.ticket) ||
        !Integer(cells[7], original.stampSession) || !Integer(cells[8], original.stampRevision) ||
        !Integer(cells[9], itemCount) || itemCount > MaximumMembers || cells[10] || cells[11] || cells[12])
        return false;

    auto& audit = snapshot.audit;
    if (!cells[13] && !cells[14] && !cells[15] && !cells[16])
    {
        audit = {AuditState::Unresolved, {}, {}, {}};
        return true;
    }
    std::uint8_t resolution = 0;
    if (!cells[13] || cells[13]->empty() || !cells[14] || cells[14]->empty() ||
        cells[14]->size() > 128 || cells[14]->find('\0') != std::string_view::npos ||
        !Integer(cells[15], resolution) || resolution < static_cast<std::uint8_t>(Resolution::VerifiedUnchanged) ||
        resolution > static_cast<std::uint8_t>(Resolution::VerifiedRestartRecovered) ||
        !cells[16] || cells[16]->size() != audit.reviewDigest.size())
        return false;
    audit.state = AuditState::Complete;
    audit.resolution = static_cast<Resolution>(resolution);
    audit.operatorId = *cells[14];
    std::ranges::copy(*cells[16], audit.reviewDigest.begin());
    return RestartGrantDetail::Nonzero(audit.reviewDigest);
}

inline bool ReadOriginals(CompleteReadbackResult<2>::Rows const& rows, ReviewedItemWrite& original)
{
    for (auto const& row : rows)
    {
        auto const cells = Views<2>(row);
        std::uint32_t position = 0, item = 0;
        if (!Integer(cells[0], position) || position != original.items.size() ||
            !Integer(cells[1], item) || !item ||
            std::ranges::find(original.items, item) != original.items.end())
            return false;
        original.items.push_back(item);
    }
    return ItemWriteEvidence{original.owner, original.ownerIncarnation, original.sessionIncarnation, original.ticket,
        original.stampSession, original.stampRevision, original.items}.Valid();
}

inline bool ReadActive(CompleteReadbackResult<1>::Rows const& rows, std::vector<std::uint32_t>& active)
{
    for (auto const& row : rows)
    {
        auto const cells = Views<1>(row);
        std::uint32_t key = 0;
        if (!Integer(cells[0], key) || !key || std::ranges::find(active, key) != active.end())
            return false;
        active.push_back(key);
    }
    return true;
}
}

// Read the exact unchanged-clearance evidence from a single attested
// snapshot. Unsupported purposes fail before touching the database.
// Authentication, physical termination and classification stay with
// the enclosing RecoveryStatusReader.
template<class Reader>
[[nodiscard]] std::optional<CustodyStatusSnapshot> ReadUnchangedRecoverySnapshot(Reader& reader,
    ReconciliationAttempt const& expected, ClearanceDigest const& timeline)
{
    using namespace UnchangedSnapshotDetail;
    auto const& target = expected.approved.target;
    auto const& scope = target.scope;
    if (!expected.approved.Valid() || expected.approved.purpose != Purpose::ClearUnchanged ||
        expected.approved.marker || expected.child || expected.journal || !expected.execution.Valid() ||
        timeline != expected.execution.timeline)
        return std::nullopt;

    auto const store = ReadRows(reader, StoreColumns, "pb59_custody_store", StoreKey,
        std::array<std::uint64_t, 2>{scope.installation, scope.realm}, 1);
    if (!store || store->size() != 1)
        return std::nullopt;
    auto const state = Views<StoreColumns.size()>(store->front());
    std::uint64_t generation = 0, version = 0;
    if (!Integer(state[0], generation) || generation < target.root.generation ||
        !Integer(state[1], version) || version != Format || !state[2] ||
        !std::ranges::equal(*state[2], scope.epoch, {}, [](char byte) { return static_cast<std::uint8_t>(byte); }))
        return std::nullopt;

    std::array<std::uint64_t, 4> const rootKey{
        scope.installation, scope.realm, target.root.generation, target.root.ordinal};
    auto const root = ReadRows(reader, RootColumns, "pb59_custody_attempt", RootKey, rootKey, 1);
    CustodyStatusSnapshot result{target, timeline, {}, {}, {}, {}, {}, {}, {}};
    std::uint32_t count = 0;
    if (!root || root->size() != 1 || !ReadRoot(root->front(), result, count))
        return std::nullopt;
    auto const originals = ReadRows(reader, MemberColumns, "pb59_custody_member", MemberKey, rootKey, count);
    if (!originals || originals->size() != count || !ReadOriginals(*originals, result.original))
        return std::nullopt;

    auto noRows = [&](std::string_view table, std::string_view key)
    {
        auto const rows = ReadRows(reader, ArtifactColumn, table, key, rootKey, 0);
        return rows && rows->empty();
    };
    if (!noRows("pb59_custody_attempt", ChildKey) || !noRows("pb59_custody_restart_marker", RootKey) ||
        !noRows("pb59_custody_grant_write_set", RootKey) || !noRows("pb59_custody_grant_write_member", RootKey))
        return std::nullopt;
    auto const owners = ReadRows(reader, OwnerColumn, "pb59_custody_active_owner", RootKey, rootKey, 1);
    auto const items = ReadRows(reader, ItemColumn, "pb59_custody_active_item", RootKey, rootKey, MaximumMembers);
    if (!owners || !items || !ReadActive(*owners, result.activeOwners) || !ReadActive(*items, result.activeItems))
        return std::nullopt;
    return result;
}
}
