#pragma once

#include "PB59GatewayReconciliation.h"
#include "PB59RecoverySettlementAuthority.h"
#include "PB59SignedRecoveryEvidence.h"
#include <cstring>
#include <sqlite3.h>
#include <utility>

namespace PB59::Custody::RecoveryProof
{
enum class ApprovalSpend { Committed, AlreadySpent, Refused, Unconfirmed };
enum class ApprovalSpendStatus { Absent, ExactPendingSpend, ConflictingSpend, Unknown, ExactStillHeld, ExactSuccess };
enum class ApprovalReconciliation { Committed, AlreadyRecorded, Refused, Unconfirmed };
template<class Authority> class MySqlRecoveryStatusOwner;

// Isolated authority storage. The trusted provider authenticates the
// candidate before calling this class and hands it off only on Committed.
// The configured path and instance ID come from outside custody storage.
// Open never creates, restores or resets the ledger.
class DurableApprovalLedger final
{
public:
    DurableApprovalLedger(std::string path, ClearanceDigest instance)
        : _path(std::move(path)), _instance(instance) {}

    [[nodiscard]] ApprovalSpend TrySpend(SpentApproval const& candidate, ReviewIssuer const& issuer) const
    {
        if (candidate.binding.purpose == Purpose::ClearRestart)
            return ApprovalSpend::Refused;
        return Spend(candidate, issuer, nullptr);
    }

    [[nodiscard]] ApprovalSpend TrySpendRestartClearance(SpentApproval const& candidate, ReviewIssuer const& issuer,
        AcknowledgedMarker const& prior, SpentApproval const& markerReceipt) const
    {
        auto const& clear = candidate.binding;
        auto const& marker = markerReceipt.binding;
        if (clear.purpose != Purpose::ClearRestart || clear.marker != prior.marker ||
            marker.purpose != Purpose::RecordRestartMarker || marker.target != clear.target ||
            prior.marker.scope != marker.target.scope || prior.marker.root != marker.target.root ||
            marker.approval != prior.approval || marker.approval == clear.approval ||
            marker.reviewDigest != prior.marker.markerApproval || marker.reviewDigest == clear.reviewDigest ||
            marker.operatorId != prior.marker.operatorId ||
            markerReceipt.lease.timeline != prior.timeline || candidate.lease.timeline != prior.timeline)
            return ApprovalSpend::Refused;
        return Spend(candidate, issuer, &markerReceipt);
    }

private:
    [[nodiscard]] ApprovalSpend Spend(SpentApproval const& candidate, ReviewIssuer const& issuer,
        SpentApproval const* markerReceipt) const
    {
        auto evidence = EncodeSpentApproval(candidate, issuer);
        if (!evidence)
            return ApprovalSpend::Refused;

        // Attest the instance in the same transaction as the insertion.
        // The insert owns the global approval ID across every purpose.
        auto db = BeginWrite();
        if (!db)
            return ApprovalSpend::Unconfirmed;
        std::optional<std::string> marker;
        if (markerReceipt)
        {
            marker = EncodeSpentApproval(*markerReceipt, issuer);
            if (!marker)
                return ApprovalSpend::Refused;
            // Read the exact terminal disposition under the same write transaction
            // that will consume the clearance. A refused clearance stays unspent.
            auto const status = ReadEvidence(db.get(), markerReceipt->binding.approval, *marker);
            if (status != ApprovalSpendStatus::ExactSuccess)
                return status == ApprovalSpendStatus::Unknown ? ApprovalSpend::Unconfirmed : ApprovalSpend::Refused;
            // BEGIN IMMEDIATE serializes distinct approvals for the same prior
            // receipt. Only an exact StillHeld settlement opens another attempt.
            auto const sibling = HasBlockingSibling(db.get(), candidate.binding.approval,
                markerReceipt->binding.approval, *marker);
            if (!sibling)
                return ApprovalSpend::Unconfirmed;
            if (*sibling)
                return ApprovalSpend::Refused;
        }
        int changed = 0;
        {
            auto insert = Prepare(db.get(), "INSERT INTO approval_spend "
                "(approval_id, evidence, marker_approval_id, marker_evidence) VALUES (?1, ?2, ?3, ?4) "
                "ON CONFLICT (approval_id) DO NOTHING");
            if (!insert || !Bind(insert.get(), 1, candidate.binding.approval) ||
                !BindEvidence(insert.get(), 2, *evidence) ||
                (markerReceipt && (!Bind(insert.get(), 3, markerReceipt->binding.approval) ||
                    !BindEvidence(insert.get(), 4, *marker))) || sqlite3_step(insert.get()) != SQLITE_DONE)
                return ApprovalSpend::Unconfirmed;
            changed = sqlite3_changes(db.get());
        }
        if (changed == 0)
            return ApprovalSpend::AlreadySpent;
        if (changed != 1 ||
            ReadEvidence(db.get(), candidate.binding.approval, *evidence) != ApprovalSpendStatus::ExactPendingSpend ||
            !LinksIntact(db.get()) || !Commit(db.get()))
            return ApprovalSpend::Unconfirmed;
        return ApprovalSpend::Committed;
    }

public:
    [[nodiscard]] ApprovalSpendStatus Read(SpentApproval const& expected, ReviewIssuer const& issuer) const
    {
        auto const evidence = EncodeSpentApproval(expected, issuer);
        auto db = Open(SQLITE_OPEN_READONLY);
        if (!evidence || !db || !Execute(db.get(), "BEGIN") || !Attest(db.get()))
            return ApprovalSpendStatus::Unknown;

        return ReadEvidence(db.get(), expected.binding.approval, *evidence);
    }

private:
    template<class Authority> friend class MySqlRecoveryStatusOwner;

    // Only the single-use native owner can commit its observed result.
    // The grant lease serializes invalidation through the commit.
    template<class Current>
    [[nodiscard]] ApprovalReconciliation CommitSettlement(SpentApproval const& expected, ReviewIssuer const& issuer,
        ReconciliationResult result, RecoverySettlementAuthority::Lease const& lease, Current const& current) const
    {
        using Result = ApprovalReconciliation;
        auto const evidence = EncodeSpentApproval(expected, issuer);
        auto const digest = evidence ? EvidenceDigest(*evidence) : std::nullopt;
        GatewayRequest const request{expected.binding.target, expected.binding.purpose, expected.binding.approval};
        if (!digest || !lease.Matches(request, *digest) || !current() ||
            (result != ReconciliationResult::StillHeld && result != ReconciliationResult::MatchingDurableSuccess))
            return Result::Refused;
        auto const wanted = result == ReconciliationResult::StillHeld
            ? ApprovalSpendStatus::ExactStillHeld : ApprovalSpendStatus::ExactSuccess;
        auto db = BeginWrite();
        if (!db)
            return Result::Unconfirmed;
        auto const stored = ReadEvidence(db.get(), expected.binding.approval, *evidence);
        if (!current() || !lease.Current())
            return Result::Refused;
        if (stored == wanted)
            return Result::AlreadyRecorded;
        if (stored != ApprovalSpendStatus::ExactPendingSpend)
            return Result::Unconfirmed;
        {
            auto insert = Prepare(db.get(),
                "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (?1, ?2, ?3) "
                "ON CONFLICT (approval_id) DO NOTHING");
            if (!insert || !Bind(insert.get(), 1, expected.binding.approval) ||
                sqlite3_bind_blob(insert.get(), 2, evidence->data(), static_cast<int>(evidence->size()),
                    SQLITE_STATIC) != SQLITE_OK ||
                sqlite3_bind_int(insert.get(), 3, static_cast<int>(result)) != SQLITE_OK ||
                sqlite3_step(insert.get()) != SQLITE_DONE || sqlite3_changes(db.get()) != 1)
                return Result::Unconfirmed;
        }
        if (ReadEvidence(db.get(), expected.binding.approval, *evidence) != wanted)
            return Result::Unconfirmed;
        if (!current() || !lease.Current())
            return Result::Refused;
        return Commit(db.get()) ? Result::Committed : Result::Unconfirmed;
    }

public:
    // The caller must already hold the startup exclusion fence. Include
    // every retained timeline so an old, pending receipt still blocks.
    [[nodiscard]] std::optional<ExecutionDisposition> ReadExecutionDisposition() const noexcept
    {
        auto db = Open(SQLITE_OPEN_READONLY);
        if (!db || !Execute(db.get(), "BEGIN") || !Attest(db.get()))
            return std::nullopt;
        auto pending = Prepare(db.get(),
            "SELECT EXISTS (SELECT 1 FROM approval_spend AS s LEFT JOIN approval_resolution AS r "
            "ON s.approval_id = r.approval_id AND s.evidence = r.evidence "
            "WHERE r.approval_id IS NULL OR typeof(r.outcome) != 'integer' OR r.outcome NOT IN (1, 2)) "
            "OR EXISTS (SELECT 1 FROM approval_resolution AS r LEFT JOIN approval_spend AS s "
            "ON s.approval_id = r.approval_id AND s.evidence = r.evidence WHERE s.approval_id IS NULL) "
            "OR EXISTS (SELECT 1 FROM approval_resolution GROUP BY approval_id HAVING COUNT(*) != 1) "
            "OR EXISTS (SELECT 1 FROM approval_spend AS s JOIN approval_resolution AS r "
            "ON s.approval_id = r.approval_id AND s.evidence = r.evidence "
            "WHERE s.marker_approval_id IS NOT NULL AND r.outcome = ?1 "
            "GROUP BY s.marker_approval_id HAVING COUNT(*) > 1)");
        if (!pending ||
            sqlite3_bind_int(pending.get(), 1, static_cast<int>(ReconciliationResult::MatchingDurableSuccess)) !=
                SQLITE_OK || sqlite3_step(pending.get()) != SQLITE_ROW ||
            sqlite3_column_type(pending.get(), 0) != SQLITE_INTEGER)
            return std::nullopt;
        bool const held = sqlite3_column_int(pending.get(), 0);
        if (sqlite3_step(pending.get()) != SQLITE_DONE)
            return std::nullopt;
        return held ? ExecutionDisposition::PendingOrUnknown : ExecutionDisposition::AllReconciled;
    }

private:
    using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
    using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

    [[nodiscard]] Connection Open(int flags) const noexcept
    {
        sqlite3* handle = nullptr;
        if (!_path.empty() && _path.find('\0') == std::string::npos && RestartGrantDetail::Nonzero(_instance) &&
            sqlite3_open_v2(_path.c_str(), &handle, flags | SQLITE_OPEN_NOFOLLOW, nullptr) == SQLITE_OK)
            return Connection(handle, sqlite3_close);
        Connection failed(handle, sqlite3_close);
        return Connection(nullptr, sqlite3_close);
    }

    static bool Execute(sqlite3* db, char const* sql) noexcept
    {
        return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    }

    [[nodiscard]] Connection BeginWrite() const noexcept
    {
        auto db = Open(SQLITE_OPEN_READWRITE);
        if (!db || !ConfiguredForDurableWrites(db.get()) || !Execute(db.get(), "BEGIN IMMEDIATE") || !Attest(db.get()))
            return Connection(nullptr, sqlite3_close);
        return db;
    }

    static bool Commit(sqlite3* db) noexcept
    {
        return Execute(db, "COMMIT") && sqlite3_get_autocommit(db);
    }

    static Statement Prepare(sqlite3* db, char const* sql) noexcept
    {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK)
            return Statement(statement, sqlite3_finalize);
        return Statement(nullptr, sqlite3_finalize);
    }

    static bool Bind(sqlite3_stmt* statement, int index, ClearanceDigest const& bytes) noexcept
    {
        return sqlite3_bind_blob(statement, index, bytes.data(), static_cast<int>(bytes.size()), SQLITE_STATIC) ==
            SQLITE_OK;
    }

    static bool BindEvidence(sqlite3_stmt* statement, int index, std::string_view bytes) noexcept
    {
        return sqlite3_bind_blob(statement, index, bytes.data(), static_cast<int>(bytes.size()), SQLITE_STATIC) ==
            SQLITE_OK;
    }

    static bool SameBlob(sqlite3_stmt* statement, void const* expected, std::size_t size, int column = 0) noexcept
    {
        auto const data = sqlite3_column_blob(statement, column);
        return data && sqlite3_column_bytes(statement, column) == static_cast<int>(size) &&
            std::memcmp(data, expected, size) == 0;
    }

    static ApprovalSpendStatus ReadEvidence(sqlite3* db, ClearanceDigest const& approval,
        std::string_view expected) noexcept
    {
        auto select = Prepare(db, "SELECT s.evidence, r.approval_id, r.outcome, r.evidence FROM approval_spend AS s "
            "LEFT JOIN approval_resolution AS r ON s.approval_id = r.approval_id WHERE s.approval_id = ?1");
        if (!select || !Bind(select.get(), 1, approval))
            return ApprovalSpendStatus::Unknown;
        auto const result = sqlite3_step(select.get());
        if (result == SQLITE_DONE)
            return ApprovalSpendStatus::Absent;
        if (result != SQLITE_ROW || sqlite3_column_type(select.get(), 0) != SQLITE_BLOB)
            return ApprovalSpendStatus::Unknown;

        bool const exact = SameBlob(select.get(), expected.data(), expected.size());
        auto state = ApprovalSpendStatus::Unknown;
        if (sqlite3_column_type(select.get(), 1) == SQLITE_NULL)
            state = ApprovalSpendStatus::ExactPendingSpend;
        else if (sqlite3_column_type(select.get(), 2) == SQLITE_INTEGER &&
            sqlite3_column_type(select.get(), 3) == SQLITE_BLOB &&
            SameBlob(select.get(), expected.data(), expected.size(), 3))
        {
            switch (sqlite3_column_int64(select.get(), 2))
            {
                case static_cast<int>(ReconciliationResult::StillHeld):
                    state = ApprovalSpendStatus::ExactStillHeld;
                    break;
                case static_cast<int>(ReconciliationResult::MatchingDurableSuccess):
                    state = ApprovalSpendStatus::ExactSuccess;
                    break;
            }
        }
        if (sqlite3_step(select.get()) != SQLITE_DONE)
            return ApprovalSpendStatus::Unknown;
        return exact ? state : ApprovalSpendStatus::ConflictingSpend;
    }

    static std::optional<bool> HasBlockingSibling(sqlite3* db, ClearanceDigest const& candidate,
        ClearanceDigest const& markerApproval, std::string_view marker) noexcept
    {
        auto select = Prepare(db, "SELECT EXISTS (SELECT 1 FROM approval_spend AS s "
            "LEFT JOIN approval_resolution AS r ON r.approval_id = s.approval_id AND r.evidence = s.evidence "
            "WHERE s.marker_approval_id = ?1 AND s.approval_id != ?2 "
            "AND (s.marker_evidence IS NOT ?3 OR typeof(r.outcome) != 'integer' OR r.outcome != ?4))");
        if (!select || !Bind(select.get(), 1, markerApproval) || !Bind(select.get(), 2, candidate) ||
            !BindEvidence(select.get(), 3, marker) ||
            sqlite3_bind_int(select.get(), 4, static_cast<int>(ReconciliationResult::StillHeld)) != SQLITE_OK ||
            sqlite3_step(select.get()) != SQLITE_ROW || sqlite3_column_type(select.get(), 0) != SQLITE_INTEGER)
            return std::nullopt;
        bool const blocked = sqlite3_column_int(select.get(), 0);
        return sqlite3_step(select.get()) == SQLITE_DONE ? std::optional(blocked) : std::nullopt;
    }

    static bool LinksIntact(sqlite3* db) noexcept
    {
        // The child and its relationship are one row. Check for a missing link
        // or split restore before authorizing observation, settlement or spend.
        auto broken = Prepare(db, "SELECT 1 FROM approval_spend AS s "
            "LEFT JOIN approval_spend AS m ON m.approval_id = s.marker_approval_id AND m.evidence = s.marker_evidence "
            "LEFT JOIN approval_resolution AS r ON r.approval_id = m.approval_id AND r.evidence = m.evidence "
            "WHERE typeof(s.evidence) != 'blob' OR substr(s.evidence, 1, ?1) IS NOT ?2 "
            "OR length(s.evidence) < ?3 + ?5 OR substr(s.evidence, ?3, 1) NOT BETWEEN X'01' AND X'04' "
            "OR (substr(s.evidence, ?3, 1) = X'02' AND "
            "(m.approval_id IS NULL OR substr(m.evidence, ?3, 1) IS NOT X'01' "
            "OR substr(m.evidence, ?3 + 1, ?5) IS NOT substr(s.evidence, ?3 + 1, ?5) "
            "OR typeof(r.outcome) != 'integer' OR r.outcome != ?4)) "
            "OR (substr(s.evidence, ?3, 1) != X'02' AND "
            "(s.marker_approval_id IS NOT NULL OR s.marker_evidence IS NOT NULL)) LIMIT 1");
        return broken &&
            sqlite3_bind_int(broken.get(), 1, static_cast<int>(EvidenceEncoding::SpentApprovalDomain.size())) ==
                SQLITE_OK &&
            BindEvidence(broken.get(), 2, EvidenceEncoding::SpentApprovalDomain) &&
            sqlite3_bind_int(broken.get(), 3, EvidenceEncoding::SpentApprovalPurposePosition) == SQLITE_OK &&
            sqlite3_bind_int(broken.get(), 4, static_cast<int>(ReconciliationResult::MatchingDurableSuccess)) ==
                SQLITE_OK &&
            sqlite3_bind_int(broken.get(), 5, EvidenceEncoding::SpentApprovalScopeSize) == SQLITE_OK &&
            sqlite3_step(broken.get()) == SQLITE_DONE;
    }

    [[nodiscard]] bool Attest(sqlite3* db) const noexcept
    {
        auto unsafeObjects = Prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE type IN ('trigger', 'view') LIMIT 1");
        auto const primaryKey = [](sqlite3* session, char const* query)
        {
            auto column = Prepare(session, query);
            return column && sqlite3_step(column.get()) == SQLITE_ROW && sqlite3_step(column.get()) == SQLITE_DONE;
        };
        return MatchesInstance(db) && unsafeObjects && sqlite3_step(unsafeObjects.get()) == SQLITE_DONE &&
            primaryKey(db, "SELECT 1 FROM pragma_table_info('approval_spend') WHERE name = 'approval_id' AND pk = 1 "
                "AND NOT EXISTS (SELECT 1 FROM pragma_table_info('approval_spend') WHERE pk > 1)") &&
            primaryKey(db, "SELECT 1 FROM pragma_table_info('approval_resolution') "
                "WHERE name = 'approval_id' AND pk = 1 "
                "AND NOT EXISTS (SELECT 1 FROM pragma_table_info('approval_resolution') WHERE pk > 1)") &&
            LinksIntact(db);
    }

    [[nodiscard]] bool MatchesInstance(sqlite3* db) const noexcept
    {
        auto meta = Prepare(db, "SELECT instance_id, format FROM approval_ledger_identity");
        return meta && sqlite3_step(meta.get()) == SQLITE_ROW &&
            sqlite3_column_type(meta.get(), 0) == SQLITE_BLOB &&
            SameBlob(meta.get(), _instance.data(), _instance.size()) &&
            sqlite3_column_type(meta.get(), 1) == SQLITE_INTEGER && sqlite3_column_int64(meta.get(), 1) == 3 &&
            sqlite3_step(meta.get()) == SQLITE_DONE;
    }

    static bool ConfiguredForDurableWrites(sqlite3* db) noexcept
    {
        auto mode = Prepare(db, "PRAGMA journal_mode");
        if (!mode || sqlite3_step(mode.get()) != SQLITE_ROW)
            return false;
        auto const name = sqlite3_column_text(mode.get(), 0);
        if (!name || std::string_view(reinterpret_cast<char const*>(name)) != "delete" ||
            sqlite3_step(mode.get()) != SQLITE_DONE ||
            !Execute(db, "PRAGMA synchronous = EXTRA"))
            return false;
        auto synchronous = Prepare(db, "PRAGMA synchronous");
        return synchronous && sqlite3_step(synchronous.get()) == SQLITE_ROW &&
            sqlite3_column_int(synchronous.get(), 0) == 3 && sqlite3_step(synchronous.get()) == SQLITE_DONE;
    }

    std::string _path;
    ClearanceDigest _instance;
};

template<class FenceSource>
class LedgerBootAuthority final
{
public:
    LedgerBootAuthority(FenceSource& source, DurableApprovalLedger const& ledger) noexcept
        : _source(source), _ledger(ledger) {}

    [[nodiscard]] std::optional<StartupFence> CurrentStartupFence() noexcept
    {
        return _source.CurrentStartupFence();
    }

    [[nodiscard]] std::optional<ExecutionDisposition> ReadExecutionDisposition(StartupFence const& expected) noexcept
    {
        if (CurrentStartupFence() != expected)
            return std::nullopt;
        auto const disposition = _ledger.ReadExecutionDisposition();
        return CurrentStartupFence() == expected ? disposition : std::nullopt;
    }

private:
    FenceSource& _source;
    DurableApprovalLedger const& _ledger;
};
}
