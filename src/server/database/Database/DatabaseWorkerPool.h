/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _DATABASEWORKERPOOL_H
#define _DATABASEWORKERPOOL_H

#include "CharacterWriteFence.h"
#include "RepairProducerActivityObservation.h"
#include "RepairPublicationInterruption.h"
#include "DatabaseEnvFwd.h"
#include "Define.h"
#include "StringFormat.h"
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

/** @file DatabaseWorkerPool.h */

/**
* @def MIN_MYSQL_CLIENT_VERSION
* The minimum MySQL Client Version
*/
#define MIN_MYSQL_CLIENT_VERSION 80000u

/**
* @def MIN_MYSQL_SERVER_VERSION
* The minimum MySQL Server Version
*/
#define MIN_MYSQL_SERVER_VERSION "8.0.0"

template <typename T>
class ProducerConsumerQueue;

class SQLOperation;
class WorldSession;
class WorldSessionMgr;
class SQLQueryHolderTask;
struct MySQLConnectionInfo;
namespace Acore::CharacterWriteOrdering { template<class Pool> class TransactionDispatcher; class ManagedNeutralRepairRead; class ManagedCharacterCoordinator; class CharacterLoadLease; }
namespace IndividualProgressionNokhorRouteRead { struct Preimage; }
namespace Acore::AltProgressionTrustedSave { struct DurableSettlementIntentPlan; struct QuestAllocationIdentity; struct NokhorRetryCursor; struct OccurrenceStart; struct RecipientStart; struct RecipientCredit; struct NativeSourceMarkerSave; struct RegisteredOccurrenceCompletion; struct NormalOccurrenceAbort; struct CompletedNoncreditDisposition; }

template <class T>
class DatabaseWorkerPool
{
private:
    enum InternalIndex
    {
        IDX_ASYNC,
        IDX_SYNCH,
        IDX_SIZE
    };

public:
    /* Activity state */
    DatabaseWorkerPool();
    ~DatabaseWorkerPool();

    void SetConnectionInfo(std::string_view infoString, uint8 const asyncThreads, uint8 const synchThreads);

    uint32 Open();
    void Close();

    //! Prepares all prepared statements
    bool PrepareStatements();

    [[nodiscard]] inline MySQLConnectionInfo const* GetConnectionInfo() const
    {
        return _connectionInfo.get();
    }

    /**
        Delayed one-way statement methods.
    */

    //! Enqueues a one-way SQL operation in string format that will be executed asynchronously.
    //! This method should only be used for queries that are only executed once, e.g during startup.
    void Execute(std::string_view sql);

    //! Enqueues a one-way SQL operation in string format -with variable args- that will be executed asynchronously.
    //! This method should only be used for queries that are only executed once, e.g during startup.
    template<typename... Args>
    void Execute(std::string_view sql, Args&&... args)
    {
        if (sql.empty())
            return;

        Execute(Acore::StringFormat(sql, std::forward<Args>(args)...));
    }

    //! Enqueues a one-way SQL operation in prepared statement format that will be executed asynchronously.
    //! Statement must be prepared with CONNECTION_ASYNC flag.
    void Execute(PreparedStatement<T>* stmt);

    /**
        Direct synchronous one-way statement methods.
    */

    //! Directly executes a one-way SQL operation in string format, that will block the calling thread until finished.
    //! This method should only be used for queries that are only executed once, e.g during startup.
    void DirectExecute(std::string_view sql);

    //! Directly executes a one-way SQL operation in string format -with variable args-, that will block the calling thread until finished.
    //! This method should only be used for queries that are only executed once, e.g during startup.
    template<typename... Args>
    void DirectExecute(std::string_view sql, Args&&... args)
    {
        if (sql.empty())
            return;

        DirectExecute(Acore::StringFormat(sql, std::forward<Args>(args)...));
    }

    //! Directly executes a one-way SQL operation in prepared statement format, that will block the calling thread until finished.
    //! Statement must be prepared with the CONNECTION_SYNCH flag.
    void DirectExecute(PreparedStatement<T>* stmt);

    /**
        Synchronous query (with resultset) methods.
    */

    //! Directly executes an SQL query in string format that will block the calling thread until finished.
    //! Returns reference counted auto pointer, no need for manual memory management in upper level code.
    QueryResult Query(std::string_view sql);

    //! Directly executes an SQL query in string format -with variable args- that will block the calling thread until finished.
    //! Returns reference counted auto pointer, no need for manual memory management in upper level code.
    template<typename... Args>
    QueryResult Query(std::string_view sql, Args&&... args)
    {
        if (sql.empty())
            return QueryResult(nullptr);

        return Query(Acore::StringFormat(sql, std::forward<Args>(args)...));
    }

    //! Directly executes an SQL query in prepared format that will block the calling thread until finished.
    //! Returns reference counted auto pointer, no need for manual memory management in upper level code.
    //! Statement must be prepared with CONNECTION_SYNCH flag.
    PreparedQueryResult Query(PreparedStatement<T>* stmt);

    /**
        Asynchronous query (with resultset) methods.
    */

    //! Enqueues a query in string format that will set the value of the QueryResultFuture return object as soon as the query is executed.
    //! The return value is then processed in ProcessQueryCallback methods.
    QueryCallback AsyncQuery(std::string_view sql);

    //! Enqueues a query in prepared format that will set the value of the PreparedQueryResultFuture return object as soon as the query is executed.
    //! The return value is then processed in ProcessQueryCallback methods.
    //! Statement must be prepared with CONNECTION_ASYNC flag.
    QueryCallback AsyncQuery(PreparedStatement<T>* stmt);

    //! Enqueues a vector of SQL operations (can be both adhoc and prepared) that will set the value of the QueryResultHolderFuture
    //! return object as soon as the query is executed.
    //! The return value is then processed in ProcessQueryCallback methods.
    //! Any prepared statements added to this holder need to be prepared with the CONNECTION_ASYNC flag.
    SQLQueryHolderCallback DelayQueryHolder(std::shared_ptr<SQLQueryHolder<T>> holder);
    // Diagnostic opt-in for fresh holders containing reviewed SELECTs only.
    // Completion requires GetBufferStatus() == Complete. Not a snapshot,
    // no ordering/lease guarantee; legacy reconnect/retry policy applies.
    SQLQueryHolderCallback DelayQueryHolderChecked(std::shared_ptr<SQLQueryHolder<T>> holder);
    // A fresh holder of reviewed InnoDB non-locking SELECTs only.
    SQLQueryHolderCallback DelayQueryHolderSnapshotOnce(std::shared_ptr<SQLQueryHolder<T>> holder);

    /**
        Transaction context methods.
    */

    //! Begins an automanaged transaction pointer that will automatically rollback if not commited. (Autocommit=0)
    SQLTransaction<T> BeginTransaction();

    //! Enqueues a collection of one-way SQL operations (can be both adhoc and prepared). The order in which these operations
    //! were appended to the transaction will be respected during execution.
    void CommitTransaction(SQLTransaction<T> transaction);

    //! Enqueues a collection of one-way SQL operations (can be both adhoc and prepared). The order in which these operations
    //! were appended to the transaction will be respected during execution.
    TransactionCallback AsyncCommitTransaction(SQLTransaction<T> transaction);

    //! Explicit opt-in, no automatic transaction retry. Only reviewed
    //! transactional DML; caller must reconcile durable effects.
    TransactionCallback AsyncCommitTransactionOnce(SQLTransaction<T> transaction,
        std::optional<uint64> expectedIdlePublication=std::nullopt);

    //! Directly executes a collection of one-way SQL operations (can be both adhoc and prepared). The order in which these operations
    //! were appended to the transaction will be respected during execution.
    void DirectCommitTransaction(SQLTransaction<T>& transaction);

    // Purchase-scoped database boundary, not a replacement for ordinary
    // saves. Character pool only. Caller must also establish world-owner
    // quiescence, no external DB writers and a durable recovery plan.
    // Predicates are trusted server-built, read-only scalar SQL expressions;
    // transaction must contain only reviewed server-built raw DML.
    // No waiting for queue drain, no legacy transaction retry.
    enum class ExclusiveIdleResult { Unavailable, Busy, PreconditionRejected, VerifiedCommit, Uncertain };
    // Actual connection count; pool lifecycle is fixed while sessions run.
    [[nodiscard]] bool HasSingleAsyncConnection() const { return _connections[IDX_ASYNC].size()==1; }
    // Legacy reviewed (non-purchase) form. Its raw DML cannot be attributed,
    // so it reports Busy (never runs) while a raw write could taint or
    // quarantine a purchase; the caller's existing Busy handling applies.
    [[nodiscard]] ExclusiveIdleResult TryExclusiveIdleTransactionOnce(
        std::string_view precondition,SQLTransaction<T> const& transaction,
        std::string_view committedProof);

    /*
     * CSA-CLA-001 character write fence (character pool only; other pools
     * return Unavailable/Invalid/false and keep legacy scheduling).
     *
     * Load lifecycle (every load of character G, online or offline):
     *  - AdmitCharacterLoad(G) before reading G's state. Issues a fresh token
     *    only to a detached character; a second admission while attached is
     *    refused (no reacquisition). Bind the token to every protected write.
     *  - ReleaseCharacterLoad(token) after the load's final write has been
     *    published (logout/detach). The token is then stale.
     *
     * One protected offline purchase of G (G released/detached first):
     *  1. BeginCharacterPurchaseProtection(G, op): advances G's epoch under
     *     the publication gate; earlier producers of G are stale from here.
     *  2. TryAuthorizedPurchaseStepOnce(G, op, step, ...) in the order
     *     Hold -> [Reserve] -> SettleDebit | Cancel. Pool must be idle; the
     *     outcome is recorded before publication resumes. Uncertain stops
     *     every further step in this process.
     *  3. EndCharacterPurchaseProtection(G, op): refused while a verified
     *     hold has no verified settle/cancel, or after an uncertain step.
     *  4. After a cancel, the successor's AdmitCharacterLoad(G) gets the
     *     next epoch. After a settle the hold row is retained:
     *     AdmitCharacterLoad reports HoldRetained and the successor is
     *     admitted only by TryAdmitSuccessorAfterReleaseOnce, which deletes
     *     the settled row (verified) and issues the token atomically. It is
     *     refused while G is quarantined, so the row keeps blocking loads.
     *
     * TRUSTED CALLER CONTRACT for TryAuthorizedPurchaseStepOnce. The fence
     * authorises the GUID, operation key and step order only; it cannot
     * inspect the SQL. The caller (IP purchase code, reviewed by DEV-01)
     * must supply, for exactly this buyer and operation id:
     *  - Hold: one transaction that inserts the durable active-operation
     *    row (production: ip_alt_active_operation for buyer_guid) and moves
     *    no money; proof = that exact row exists with this operation id.
     *  - Reserve (optional): ledger reservation only, no money; proof = the
     *    exact reservation and the hold row.
     *  - SettleDebit: debit, receipt and the exact resolution (settled,
     *    production ip_alt_resolution outcome 1) in ONE transaction; the
     *    hold row is KEPT. Precondition = hold row, no resolution, no
     *    receipt, exact money; proof = receipt, resolution and hold row
     *    present, exact money.
     *  - Cancel: release of any reservation and the exact resolution (no
     *    effect, outcome 2) in ONE transaction, no money; the hold row is
     *    KEPT. Proof = resolution and hold row present, no receipt.
     *  - ReleaseHold (TryAdmitSuccessorAfterReleaseOnce only): exact DELETE
     *    of this buyer's hold row for this operation; precondition = hold
     *    row, exact resolution and outcome, exact owner and postimage;
     *    proof = hold row absent, resolution present. Refused while the
     *    buyer is quarantined or uncertain, so the row keeps blocking
     *    admission across any restart.
     * Never a generic or caller-chosen statement, never another GUID, never
     * a retry after Uncertain. Raw DML outside these steps is ordinary raw
     * SQL and taints an unresolved purchase.
     *
     * Refused writes are never published, partly applied or retried. The
     * future/result-returning forms report failure (false/null); void forms
     * can only log. Diagnostics are not an attestation; writers outside
     * this process are unproven.
     */
    using CharacterWriteToken = Acore::CharacterWriteOrdering::Fence::Token;
    using CharacterPurchaseStep = Acore::CharacterWriteOrdering::Fence::Step;
    enum class PurchaseStepResult { NotAuthorized, Unavailable, Busy, PreconditionRejected, VerifiedCommit, Uncertain };
    struct CharacterWriteDiagnostics
    {
        Acore::CharacterWriteOrdering::Fence::Diagnostics fence;
        std::size_t outstanding{0};
        std::size_t asyncConnections{0}, syncConnections{0};
        bool externalWritersProven{false}; // never set by code
    };

    // Read the existing settings rows only with the caller's original
    // lease and no outstanding character writes. False means unavailable;
    // true with an empty result means a verified empty result set.
    [[nodiscard]] bool TryReadIdleCharacterSettings(CharacterWriteToken token, PreparedQueryResult& result);
    Acore::CharacterWriteOrdering::Fence::Admission AdmitCharacterLoad(uint32 guid);
    Acore::CharacterWriteOrdering::Fence::ReleaseResult ReleaseCharacterLoad(CharacterWriteToken token);
    Acore::CharacterWriteOrdering::Fence::BeginResult BeginCharacterPurchaseProtection(uint32 guid, uint64 operationId);
    [[nodiscard]] PurchaseStepResult TryAuthorizedPurchaseStepOnce(uint32 guid, uint64 operationId,
        CharacterPurchaseStep step, std::string_view precondition, SQLTransaction<T> const& transaction,
        std::string_view committedProof,
        Acore::CharacterWriteOrdering::Fence::StepAuthorization* refusal = nullptr,
        uint32 forwardAccount = 0);
    Acore::CharacterWriteOrdering::Fence::EndResult EndCharacterPurchaseProtection(uint32 guid, uint64 operationId);
    //! Operation whose settled hold the successor must release, if any.
    [[nodiscard]] std::optional<uint64> PendingCharacterHoldRelease(uint32 guid) const;
    //! Successor admission after a verified settle: verified deletion of the
    //! retained hold and token issuance in one exclusive critical section.
    [[nodiscard]] PurchaseStepResult TryAdmitSuccessorAfterReleaseOnce(uint32 guid, uint64 operationId,
        std::string_view precondition, SQLTransaction<T> const& transaction, std::string_view committedProof,
        Acore::CharacterWriteOrdering::Fence::Admission& admission,
        Acore::CharacterWriteOrdering::Fence::StepAuthorization* refusal = nullptr);
    // Isolated shared boss allocation, before individual registration.
    // An uncertain allocation has no verified sequence; hold its exact
    // request/start identities before releasing the submission gate.
    // No native caller, certification or authorization from lookup.
    [[nodiscard]] ExclusiveIdleResult TryAllocateTrustedBossOccurrenceOnce(
        Acore::AltProgressionTrustedSave::OccurrenceStart const& request);
    // Atomic quest start and sole original attached recipient; sequence must
    // be zero before allocation. No later independent quest registration.
    [[nodiscard]] ExclusiveIdleResult TryAllocateTrustedQuestOnce(CharacterWriteToken token,
        Acore::AltProgressionTrustedSave::RecipientStart const& request,
        IndividualProgressionNokhorRouteRead::Preimage const* nokhor=nullptr,
        Acore::AltProgressionTrustedSave::QuestAllocationIdentity* allocated=nullptr,
        Acore::AltProgressionTrustedSave::NokhorRetryCursor const* cursor=nullptr);
    // Isolated forward-authority registration candidate, no live caller.
    // Existing attached load token must match the original recipient
    // preparation epoch. Only the reviewed typed builder's DML is accepted.
    // Busy/rejected/uncertain are not authority. Never blindly retry an
    // uncertain registration; exact readback and reviewed recovery required.
    [[nodiscard]] ExclusiveIdleResult TryRegisterTrustedRecipientOnce(CharacterWriteToken token,
        Acore::AltProgressionTrustedSave::RecipientStart const& request);
    // Shared boss completion has no single controlling recipient. Quest
    // completion requires its sole original attached owner. Canonical
    // native completion and complete registration proof remain mandatory
    // before any actual gameplay caller can use this isolated candidate.
    [[nodiscard]] ExclusiveIdleResult TryCompleteTrustedOccurrenceOnce(
        Acore::AltProgressionTrustedSave::RegisteredOccurrenceCompletion const& request,
        CharacterWriteToken questOwner = {});
    // Separate shared boss reset and completed noncredit transitions.
    // Native observation/semantic attestation and durable recovery remain
    // mandatory; a process-local hold cannot be cleared through either.
    [[nodiscard]] ExclusiveIdleResult TryAbortTrustedBossOccurrenceOnce(
        Acore::AltProgressionTrustedSave::NormalOccurrenceAbort const& request);
    [[nodiscard]] ExclusiveIdleResult TryDisposeTrustedBossNoncreditOnce(
        Acore::AltProgressionTrustedSave::CompletedNoncreditDisposition const& request);
    // Isolated recipient-credit recording, no native producer caller.
    // Requires the exact attached original owner and a completed occurrence.
    [[nodiscard]] ExclusiveIdleResult TryCreditTrustedRecipientOnce(CharacterWriteToken token,
        Acore::AltProgressionTrustedSave::RecipientCredit const& request);
    // Isolated attached owner settlement; no gameplay caller. Only typed
    // reward-row DML, never caller-provided SQL or a generic transaction.
    [[nodiscard]] ExclusiveIdleResult TrySettleTrustedRecipientOnce(CharacterWriteToken token,
        Acore::AltProgressionTrustedSave::NativeSourceMarkerSave const& request);

    [[nodiscard]] bool BlocksCharacterAdmission(uint32 guid) const;
    [[nodiscard]] CharacterWriteDiagnostics DescribeCharacterWriteDiagnostics() const;

    // Diagnostic only: arm a non-reused pool publication stamp when no
    // tracked operation is outstanding. Not an ownership or write token.
    [[nodiscard]] std::optional<uint64> TryObserveRepairReleasePoolIdle();

    //! Token-carrying forms for producers of protected state of a character.
    void CommitCharacterTransaction(SQLTransaction<T> transaction, std::vector<CharacterWriteToken> const& tokens);
    TransactionCallback AsyncCommitCharacterTransaction(SQLTransaction<T> transaction,
        std::vector<CharacterWriteToken> const& tokens);
    void ExecuteCharacterWrite(PreparedStatement<T>* stmt, std::vector<CharacterWriteToken> const& tokens);
    void DirectExecuteCharacterWrite(PreparedStatement<T>* stmt, std::vector<CharacterWriteToken> const& tokens);

    //! Method used to execute ad-hoc statements in a diverse context.
    //! Will be wrapped in a transaction if valid object is present, otherwise executed standalone.
    void ExecuteOrAppend(SQLTransaction<T>& trans, std::string_view sql);

    //! Method used to execute prepared statements in a diverse context.
    //! Will be wrapped in a transaction if valid object is present, otherwise executed standalone.
    void ExecuteOrAppend(SQLTransaction<T>& trans, PreparedStatement<T>* stmt);

    /**
        Other
    */

    typedef typename T::Statements PreparedStatementIndex;

    //! Automanaged (internally) pointer to a prepared statement object for usage in upper level code.
    //! Pointer is deleted in this->DirectExecute(PreparedStatement*), this->Query(PreparedStatement*) or PreparedStatementTask::~PreparedStatementTask.
    //! This object is not tied to the prepared statement on the MySQL context yet until execution.
    PreparedStatement<T>* GetPreparedStatement(PreparedStatementIndex index);

    //! Apply escape string'ing for current collation. (utf8)
    void EscapeString(std::string& str);

    //! Keeps all our MySQL connections alive, prevent the server from disconnecting us.
    void KeepAlive();

    void WarnAboutSyncQueries([[maybe_unused]] bool warn)
    {
#ifdef ACORE_DEBUG
        _warnSyncQueries = warn;
#endif
    }

    [[nodiscard]] std::size_t QueueSize() const;

private:
    uint32 OpenConnections(InternalIndex type, uint8 numConnections);

    unsigned long EscapeString(char* to, char const* from, unsigned long length);

    void Enqueue(SQLOperation* op,bool keepAliveOnly=false);

    // Character pool: classify and publish atomically under the gate.
    // Returns false (nothing published) if the fence refuses the write.
    // Private, typed reservation/effect publication only. No general
    // caller-supplied predicate or alternative SQL submission authority.
    template<class Pool> friend class Acore::CharacterWriteOrdering::TransactionDispatcher;
    using RepairInterruption=Acore::CharacterWriteOrdering::RepairPublicationInterruption;
    struct RepairClaim
    {
        RepairInterruption& token;
        uint64 operation,generation;
        RepairInterruption::Phase phase;
        bool refused=false;
    };
    // Private ordered dispatcher only, not a generic module commit API.
    TransactionCallback AsyncCommitNativeCharacterOnce(SQLTransaction<T> transaction,
        CharacterWriteToken originalOwner,std::optional<uint64> expectedIdlePublication);
    TransactionCallback AsyncCommitFrozenRepairOnce(SQLTransaction<T> transaction,
        std::optional<uint64> expectedIdlePublication,RepairClaim& claim,
        std::optional<CharacterWriteToken> originalOwner=std::nullopt);
    bool PublishCharacterWrite(SQLOperation* op, std::vector<Acore::CharacterWriteOrdering::Fence::Element> const& elements,
        std::vector<CharacterWriteToken> const& tokens, char const* api,bool reviewedReadOnly=false,
        std::optional<uint64> expectedIdlePublication=std::nullopt,RepairClaim* claim=nullptr,
        std::optional<CharacterWriteToken> originalOwner=std::nullopt);
    // Direct (synchronous) writes and possibly-writing sync queries: check
    // under the gate and count as outstanding until finished, so an
    // exclusive step cannot overlap them.
    bool AdmitDirectCharacterWrite(std::vector<Acore::CharacterWriteOrdering::Fence::Element> const& elements,
        std::vector<CharacterWriteToken> const& tokens, char const* api);
    void FinishDirectCharacterWrite();
    void ObserveDirectCharacterAccess(bool reviewedReadOnly=false);
    // Fixed typed reader only; never a public raw-SQL exemption.
    friend class Acore::CharacterWriteOrdering::ManagedNeutralRepairRead;
    QueryResult QueryRawInternal(std::string_view sql,bool reviewedReadOnly);

    // Only the exact native terminal release callback may hold this short
    // gate across local completion. No SQL, hooks or other pool calls while
    // the returned lock is owned. Never waits for a worker or connection.
    friend class WorldSession;
    friend class WorldSessionMgr; // cold-start readback under existing publication gate
    friend class Acore::CharacterWriteOrdering::ManagedCharacterCoordinator;
    friend class Acore::CharacterWriteOrdering::CharacterLoadLease;
    [[nodiscard]] bool BeginNativeCharacterOwnership(CharacterWriteToken token);
    [[nodiscard]] bool EndNativeCharacterOwnership(CharacterWriteToken token);
    friend struct RepairReleasePoolFixtureAccess; // disposable connector harness only
    [[nodiscard]] std::unique_lock<std::mutex> TryAcquireRepairReleasePoolGate(uint64 stamp,bool& changed);
    void LogRawEffect(Acore::CharacterWriteOrdering::Fence::Publication const& decision, char const* api);
    // Character pool: classify every holder statement, then publish.
    bool PublishHolder(SQLQueryHolderTask* task, SQLQueryHolderBase const* holder, char const* api);

    template <typename Authorize, typename Record>
    ExclusiveIdleResult ExclusiveIdleCore(std::string_view precondition, SQLTransaction<T> const& transaction,
        std::string_view committedProof, Authorize&& authorize, Record&& record,
        Acore::AltProgressionTrustedSave::DurableSettlementIntentPlan const* durable = nullptr,
        bool requireAcknowledgement=false,
        std::string_view allocationIdentitySql={},
        Acore::AltProgressionTrustedSave::QuestAllocationIdentity* allocated=nullptr);

    //! Gets a free connection in the synchronous connection pool.
    //! Caller MUST call t->Unlock() after touching the MySQL context to prevent deadlocks.
    T* GetFreeConnection();

    [[nodiscard]] std::string_view GetDatabaseName() const;

    // Serialize only CharacterDatabase task publication versus a short
    // exclusive idle attempt. The shared counter outlives canceled tasks.
    std::mutex _characterSubmissionGate;
    // All routed publications are conservatively observed, except explicitly
    // reviewed pure reads and keepalive pings (still counted until drained).
    // Never a new ownership registry.
    Acore::CharacterWriteOrdering::RepairProducerActivityObservation _repairReleasePublication;
    std::shared_ptr<std::atomic<std::size_t>> _characterOutstanding =
        std::make_shared<std::atomic<std::size_t>>(0);
    // Lock order: _characterSubmissionGate, then the registry's own mutex.
    Acore::CharacterWriteOrdering::Fence::Registry _characterFence;
    // Process-local sticky evidence hold, protected by the EXISTING submission
    // gate. Not a second character ownership registry or a durable recovery
    // implementation. No readback-based or automatic clearing.
    struct TrustedOccurrenceHold
    {
        uint64 domain,sequence,epoch;
        uint32 guid;
        std::string requestKey,canonicalStart;
        std::vector<CharacterWriteToken> originalRecipients{};
        uint32 settlementAccount=0; // original immutable account for terminal settlement hold
    };
    std::vector<TrustedOccurrenceHold> _trustedOccurrenceHolds;
    [[nodiscard]] bool PrepareTrustedOccurrenceWrite(TrustedOccurrenceHold const& hold);


    //! Queue shared by async worker threads.
    std::unique_ptr<ProducerConsumerQueue<SQLOperation*>> _queue;
    std::array<std::vector<std::unique_ptr<T>>, IDX_SIZE> _connections;
    std::unique_ptr<MySQLConnectionInfo> _connectionInfo;
    std::vector<uint8> _preparedStatementSize;
    uint8 _async_threads, _synch_threads;
#ifdef ACORE_DEBUG
    static inline thread_local bool _warnSyncQueries = false;
#endif
};

#endif // _DATABASEWORKERPOOL_H
