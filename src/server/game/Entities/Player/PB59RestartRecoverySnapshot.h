#pragma once

#include "PB59GrantJournalCodec.h"
#include "PB59UnchangedRecoverySnapshot.h"

namespace PB59::Custody::RecoveryProof
{
namespace RestartSnapshotDetail
{
using namespace UnchangedSnapshotDetail;

inline constexpr std::array SealColumns{QueryColumn{"allocator_incarnation", 16}, QueryColumn{"item_count", 4}};
inline constexpr std::array CandidateColumns{QueryColumn{"position", 4}, QueryColumn{"item_guid", 10}};
inline constexpr std::array JournalColumns{QueryColumn{"restore_epoch", 16}, QueryColumn{"allocator_incarnation", 16},
    QueryColumn{"selection_digest", 32}, QueryColumn{"format_version", 5}, QueryColumn{"selected_count", 4},
    QueryColumn{"plan_serial", 20}};
inline constexpr std::array JournalMemberColumns{QueryColumn{"position", 4}, QueryColumn{"item_guid", 10},
    QueryColumn{"payload", GrantJournalMaximumPayload}};
inline constexpr std::array MarkerColumns{QueryColumn{"restore_epoch", 16}, QueryColumn{"seal_allocator", 16},
    QueryColumn{"selection_digest", 32}, QueryColumn{"review_digest", 32}, QueryColumn{"operator_id", 128}};

template<std::size_t N>
bool ReadBytes(Cell const& cell, std::array<std::uint8_t, N>& value)
{
    if (!cell || cell->size() != N)
        return false;
    std::ranges::copy(*cell, value.begin());
    return RestartGrantDetail::Nonzero(value);
}

template<class Reader>
bool ReadMarker(Reader& reader, CustodyStatusSnapshot& snapshot, std::array<std::uint64_t, 4> const& key)
{
    auto const markers = ReadRows(reader, MarkerColumns, "pb59_custody_restart_marker", RootKey, key, 1);
    if (!markers)
        return false;
    if (markers->empty())
        return true;

    auto const cells = Views<MarkerColumns.size()>(markers->front());
    auto const& target = snapshot.target;
    RecordedRestartGrantMarker marker{target.scope, target.root, {}, {}, {}, {}};
    RestoreEpoch epoch{};
    if (!ReadBytes(cells[0], epoch) || epoch != target.scope.epoch || !ReadBytes(cells[1], marker.sealAllocator) ||
        !ReadBytes(cells[2], marker.selectionDigest) || !ReadBytes(cells[3], marker.markerApproval) ||
        !cells[4] || cells[4]->empty() || cells[4]->size() > 128 || cells[4]->find('\0') != std::string_view::npos)
        return false;
    marker.operatorId = *cells[4];
    snapshot.marker = std::move(marker);
    return true;
}

template<class Reader>
bool ReadSeal(Reader& reader, Materialization& materialized, std::array<std::uint64_t, 4> const& key)
{
    auto const seal = ReadRows(reader, SealColumns, "pb59_custody_grant_set", RootKey, key, 1);
    if (!seal || seal->size() != 1)
        return false;
    auto const header = Views<SealColumns.size()>(seal->front());
    std::uint32_t count = 0;
    if (!ReadBytes(header[0], materialized.sealAllocator) || !Integer(header[1], count) ||
        !count || count > MaximumGrantCandidates)
        return false;

    auto const candidates = ReadRows(reader, CandidateColumns, "pb59_custody_grant_candidate",
        "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? "
        "ORDER BY pb59_custody_grant_candidate.`position`", key, count);
    if (!candidates || candidates->size() != count)
        return false;
    materialized.sealed.reserve(count);
    std::uint32_t previous = 0;
    for (auto const& row : *candidates)
    {
        auto const cells = Views<CandidateColumns.size()>(row);
        std::uint32_t position = 0, item = 0;
        if (!Integer(cells[0], position) || position != materialized.sealed.size() ||
            !Integer(cells[1], item) || item <= previous)
            return false;
        materialized.sealed.push_back(item);
        previous = item;
    }
    return true;
}

template<class Reader>
bool ReadJournal(Reader& reader, Materialization& materialized, std::array<std::uint64_t, 4> const& key)
{
    auto const headers = ReadRows(reader, JournalColumns, "pb59_custody_grant_write_set", RootKey, key, 1);
    if (!headers || headers->size() != 1)
        return false;
    auto const header = Views<JournalColumns.size()>(headers->front());
    auto const& target = materialized.target;
    RestoreEpoch epoch{};
    AllocatorIncarnation allocator{};
    std::uint32_t format = 0, count = 0;
    if (!ReadBytes(header[0], epoch) || epoch != target.scope.epoch ||
        !ReadBytes(header[1], allocator) || allocator != materialized.sealAllocator ||
        !ReadBytes(header[2], materialized.journalDigest) ||
        !Integer(header[3], format) || format != GrantJournalFormat ||
        !Integer(header[4], count) || !count || count > materialized.sealed.size() ||
        !Integer(header[5], materialized.planSerial) || !materialized.planSerial)
        return false;

    auto rows = ReadRows(reader, JournalMemberColumns, "pb59_custody_grant_write_member",
        "installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? "
        "ORDER BY pb59_custody_grant_write_member.`position`", key, count);
    if (!rows || rows->size() != count)
        return false;
    std::vector<LockedGrantJournal::Member> members;
    members.reserve(count);
    materialized.selected.reserve(count);
    for (auto& row : *rows)
    {
        auto const cells = Views<JournalMemberColumns.size()>(row);
        std::uint32_t position = 0, item = 0;
        if (!Integer(cells[0], position) || position != members.size() || !Integer(cells[1], item) || !cells[2])
            return false;
        auto const decoded = GrantJournalCodec::Decode(*cells[2]);
        if (!decoded || decoded->item != item || decoded->owner != materialized.original.owner)
            return false;
        materialized.selected.push_back(item);
        members.push_back({item, std::move(*row[2])});
    }
    return materialized.Valid() && GrantJournalCodec::Digest(target.scope, target.root, allocator, members,
        format, materialized.planSerial) == materialized.journalDigest;
}
}

// Use the immutable journal bytes to reconstruct the complete observed
// materialization. Expected receipts and digests are compared separately
// by the status reader, after physical terminality is checked.
template<class Reader>
[[nodiscard]] std::optional<CustodyStatusSnapshot> ReadRestartRecoverySnapshot(Reader& reader,
    ReconciliationAttempt const& expected, ClearanceDigest const& timeline)
{
    using namespace RestartSnapshotDetail;
    auto const purpose = expected.approved.purpose;
    bool const clearing = purpose == Purpose::ClearRestart;
    if (!expected.approved.Valid() || (!clearing && purpose != Purpose::RecordRestartMarker) ||
        expected.approved.marker.has_value() != clearing || expected.child || !expected.journal ||
        !expected.execution.Valid() || timeline != expected.execution.timeline)
        return std::nullopt;

    auto const& target = expected.approved.target;
    auto result = ReadRootSnapshot(reader, target, timeline);
    auto const key = RootParameters(target);
    if (!result || !NoRows(reader, "pb59_custody_attempt", ChildKey, key))
        return std::nullopt;
    Materialization materialized{target, result->original, {}, {}, {}, {}, 0};
    if (!ReadSeal(reader, materialized, key) || !ReadJournal(reader, materialized, key) ||
        !ReadMarker(reader, *result, key) || !ReadActiveKeys(reader, key, *result))
        return std::nullopt;
    result->journal = std::move(materialized);
    return result;
}
}
