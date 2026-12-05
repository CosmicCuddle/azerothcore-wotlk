#pragma once

#include "PB59SignedRecoveryEvidence.h"
#include <cstring>
#include <sqlite3.h>
#include <utility>

namespace PB59::Custody::RecoveryProof
{
enum class ApprovalSpend { Committed, AlreadySpent, Refused, Unconfirmed };
enum class ApprovalSpendStatus { Absent, ExactPendingSpend, ConflictingSpend, Unknown };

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
        auto evidence = EncodeSpentApproval(candidate, issuer);
        if (!evidence)
            return ApprovalSpend::Refused;

        auto db = Open(SQLITE_OPEN_READWRITE);
        if (!db || !ConfiguredForDurableWrites(db.get()) || !Execute(db.get(), "BEGIN IMMEDIATE"))
            return ApprovalSpend::Unconfirmed;

        // Attest the instance in the same transaction as the insertion.
        // The insert owns the global approval ID across every purpose.
        if (!MatchesInstance(db.get()) || HasTriggersOrUnknownSchema(db.get()))
            return ApprovalSpend::Unconfirmed;
        int changed = 0;
        {
            auto insert = Prepare(db.get(),
                "INSERT INTO approval_spend (approval_id, evidence) VALUES (?1, ?2) "
                "ON CONFLICT (approval_id) DO NOTHING");
            if (!insert || !Bind(insert.get(), 1, candidate.binding.approval) ||
                sqlite3_bind_blob(insert.get(), 2, evidence->data(), static_cast<int>(evidence->size()),
                    SQLITE_STATIC) != SQLITE_OK || sqlite3_step(insert.get()) != SQLITE_DONE)
                return ApprovalSpend::Unconfirmed;
            changed = sqlite3_changes(db.get());
        }
        if (changed == 0)
            return ApprovalSpend::AlreadySpent;
        if (changed != 1 ||
            ReadEvidence(db.get(), candidate.binding.approval, *evidence) != ApprovalSpendStatus::ExactPendingSpend ||
            !Execute(db.get(), "COMMIT") || !sqlite3_get_autocommit(db.get()))
            return ApprovalSpend::Unconfirmed;
        return ApprovalSpend::Committed;
    }

    [[nodiscard]] ApprovalSpendStatus Read(SpentApproval const& expected, ReviewIssuer const& issuer) const
    {
        auto const evidence = EncodeSpentApproval(expected, issuer);
        auto db = Open(SQLITE_OPEN_READONLY);
        if (!evidence || !db || !Execute(db.get(), "BEGIN") || !MatchesInstance(db.get()))
            return ApprovalSpendStatus::Unknown;

        return ReadEvidence(db.get(), expected.binding.approval, *evidence);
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

    static bool SameBlob(sqlite3_stmt* statement, void const* expected, std::size_t size) noexcept
    {
        auto const data = sqlite3_column_blob(statement, 0);
        return data && sqlite3_column_bytes(statement, 0) == static_cast<int>(size) &&
            std::memcmp(data, expected, size) == 0;
    }

    static ApprovalSpendStatus ReadEvidence(sqlite3* db, ClearanceDigest const& approval,
        std::string_view expected) noexcept
    {
        auto select = Prepare(db, "SELECT evidence FROM approval_spend WHERE approval_id = ?1");
        if (!select || !Bind(select.get(), 1, approval))
            return ApprovalSpendStatus::Unknown;
        auto const result = sqlite3_step(select.get());
        if (result == SQLITE_DONE)
            return ApprovalSpendStatus::Absent;
        if (result != SQLITE_ROW || sqlite3_column_type(select.get(), 0) != SQLITE_BLOB)
            return ApprovalSpendStatus::Unknown;

        bool const exact = SameBlob(select.get(), expected.data(), expected.size());
        if (sqlite3_step(select.get()) != SQLITE_DONE)
            return ApprovalSpendStatus::Unknown;
        return exact ? ApprovalSpendStatus::ExactPendingSpend : ApprovalSpendStatus::ConflictingSpend;
    }

    [[nodiscard]] bool MatchesInstance(sqlite3* db) const noexcept
    {
        auto meta = Prepare(db, "SELECT instance_id, format FROM approval_ledger_identity");
        return meta && sqlite3_step(meta.get()) == SQLITE_ROW &&
            sqlite3_column_type(meta.get(), 0) == SQLITE_BLOB &&
            SameBlob(meta.get(), _instance.data(), _instance.size()) &&
            sqlite3_column_type(meta.get(), 1) == SQLITE_INTEGER && sqlite3_column_int64(meta.get(), 1) == 1 &&
            sqlite3_step(meta.get()) == SQLITE_DONE;
    }

    static bool HasTriggersOrUnknownSchema(sqlite3* db) noexcept
    {
        auto triggers = Prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE type = 'trigger' LIMIT 1");
        return !triggers || sqlite3_step(triggers.get()) != SQLITE_DONE;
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
}
