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

#include "DatabaseWorkerPool.h"
#include "AdhocStatement.h"
#include "AltProgressionTrustedSaveSql.h"
#include "CharacterDatabase.h"
#include "Errors.h"
#include "Log.h"
#include "LoginDatabase.h"
#include "MySQLPreparedStatement.h"
#include "MySQLWorkaround.h"
#include "PCQueue.h"
#include "PreparedStatement.h"
#include "QueryCallback.h"
#include "QueryHolder.h"
#include "QueryResult.h"
#include "SQLOperation.h"
#include "Transaction.h"
#include "WorldDatabase.h"
#include <limits>
#include <optional>
#include <variant>
#include <mysqld_error.h>
#include <sstream>
#include <type_traits>
#include <vector>

#ifdef ACORE_DEBUG
#include <boost/stacktrace.hpp>
#include <sstream>
#endif

namespace
{
    namespace Fence = Acore::CharacterWriteOrdering::Fence;

    // CSA-CLA-001 reviewed protected-statement set, version
    // Fence::ProtectedStatementSetVersion. Character-scoped writes of money,
    // ownership/deletion, rewarded quest markers, active hidden IP markers
    // (ordinary active quests remain neutral), and character settings.
    // Additive money is included on purpose: it is not a stale overwrite,
    // but it changes the debited balance and has no exemption while a
    // purchase is unresolved. Statements not listed here do not write these
    // columns/tables (mail, inventory, honour, position, at_login, ...).
    std::vector<Fence::ProtectedStatement> const& CharacterProtectedStatements()
    {
        static std::vector<Fence::ProtectedStatement> const table
        {
            {CHAR_INS_CHARACTER, 0},
            {CHAR_UPD_CHARACTER, Fence::LastParameter},
            {CHAR_UDP_CHAR_MONEY, 1},
            {CHAR_UDP_CHAR_MONEY_ACCUMULATIVE, 1},
            {CHAR_UPD_DELETE_INFO, 0},
            {CHAR_UDP_RESTORE_DELETE_INFO, 2},
            {CHAR_DEL_CHARACTER, 0},
            {CHAR_DEL_CHAR_QUESTSTATUS, 0},
            {CHAR_REP_CHAR_QUESTSTATUS, 0, 1},
            {CHAR_DEL_CHAR_QUESTSTATUS_BY_QUEST, 0, 1},
            {CHAR_DEL_CHAR_QUESTSTATUS_REWARDED, 0},
            {CHAR_INS_CHAR_QUESTSTATUS_REWARDED, 0},
            {CHAR_DEL_CHAR_QUESTSTATUS_REWARDED_BY_QUEST, 0},
            {CHAR_UPD_CHAR_QUESTSTATUS_REWARDED_FACTION_CHANGE, 2},
            {CHAR_UPD_CHAR_QUESTSTATUS_REWARDED_ACTIVE, 0},
            {CHAR_UPD_CHAR_QUESTSTATUS_REWARDED_ACTIVE_BY_QUEST, 1},
            {CHAR_REP_CHAR_SETTINGS, 0},
            {CHAR_INS_ALT_UNPAID_RECEIPT, 0},
            {CHAR_DEL_CHAR_SETTINGS, 0},
            {CHAR_UPD_CHAR_ACCOUNT_GUARDED, 1},
            {CHAR_INS_MANAGED_REWARD_ITEM, 1}, // new reward row is owner-keyed, not fence-neutral
        };
        return table;
    }

    std::optional<uint64> NonNegativeIntegral(PreparedStatementData const& parameter)
    {
        return std::visit([](auto const& value) -> std::optional<uint64>
        {
            using V = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<V, bool>)
                return std::nullopt;
            else if constexpr (std::is_integral_v<V> && std::is_unsigned_v<V>)
                return static_cast<uint64>(value);
            else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>)
                return value < 0 ? std::nullopt : std::optional<uint64>(static_cast<uint64>(value));
            else
                return std::nullopt;
        }, parameter.data);
    }

    Fence::Element ClassifyCharacterStatement(PreparedStatementBase const* statement)
    {
        if (!statement)
            return {Fence::ElementKind::Malformed, 0};
        std::vector<std::optional<uint64>> parameters;
        parameters.reserve(statement->GetParameters().size());
        for (auto const& parameter : statement->GetParameters())
            parameters.push_back(NonNegativeIntegral(parameter));
        auto element=Fence::ClassifyPrepared(CharacterProtectedStatements(), statement->GetIndex(), parameters);
        if (element.kind==Fence::ElementKind::Keyed)
            element.preparedToken=statement->GetCharacterWriteToken();
        return element;
    }

    // Only exact, reviewed prepared SELECT definitions in CharacterDatabase.cpp.
    // Do not derive a read-only exemption from CHAR_SEL_ naming or the
    // legacy fence's Unprotected classification. Public raw SQL is never exempt.
    // The separately reviewed typed neutral profile reader builds its own fixed SELECT.
    bool IsReviewedRepairReleaseRead(PreparedStatementBase const* statement)
    {
        return statement && (statement->GetIndex()==CHAR_SEL_CHAR_SETTINGS ||
            statement->GetIndex()==CHAR_SEL_CHARACTER_NAME_DATA);
    }

    // Raw text is never attributed. Plainly read-only text has no effect on
    // the fence; anything else counts as a possible character write.
    Fence::Element ClassifyCharacterRawSql(std::string_view sql)
    {
        return {Fence::IsPlainlyReadOnlySql(sql) ? Fence::ElementKind::Unprotected : Fence::ElementKind::Raw, 0};
    }

    Fence::Element ClassifyCharacterElement(SQLElementData const& element)
    {
        if (element.type == SQL_ELEMENT_RAW)
        {
            auto const* sql = std::get_if<std::string>(&element.element);
            return sql ? ClassifyCharacterRawSql(*sql) : Fence::Element{Fence::ElementKind::Raw, 0};
        }
        auto const* statement = std::get_if<PreparedStatementBase*>(&element.element);
        return ClassifyCharacterStatement(statement ? *statement : nullptr);
    }

    // True when the element cannot change the fence: no gate is needed.
    bool FenceNeutral(Fence::Element const& element)
    {
        return element.kind == Fence::ElementKind::Unprotected;
    }

    char const* DescribeRefusal(Fence::Publication const& p)
    {
        if (p.refusedKeyed)
            return "protected character write without a current fence token";
        return "protected character statement without a usable GUID";
    }
}

template <class T>
DatabaseWorkerPool<T>::DatabaseWorkerPool() :
    _queue(new ProducerConsumerQueue<SQLOperation*>()),
    _async_threads(0),
    _synch_threads(0)
{
    WPFatal(mysql_thread_safe(), "Used MySQL library isn't thread-safe.");

    bool isSupportClientDB = mysql_get_client_version() >= MIN_MYSQL_CLIENT_VERSION;
    bool isSameClientDB = mysql_get_client_version() == MYSQL_VERSION_ID;

    WPFatal(isSupportClientDB, "AzerothCore does not support MySQL versions below 8.0\n\nFound version: {} / {}. Server compiled with: {}.\nSearch the wiki for ACE00043 in Common Errors (https://www.azerothcore.org/wiki/common-errors#ace00043).",
        mysql_get_client_info(), mysql_get_client_version(), MYSQL_VERSION_ID);
    WPFatal(isSameClientDB, "Used MySQL library version ({} id {}) does not match the version id used to compile AzerothCore (id {}).\nSearch the wiki for ACE00046 in Common Errors (https://www.azerothcore.org/wiki/common-errors#ace00046).",
        mysql_get_client_info(), mysql_get_client_version(), MYSQL_VERSION_ID);
}

template <class T>
DatabaseWorkerPool<T>::~DatabaseWorkerPool()
{
    _queue->Cancel();
}

template <class T>
void DatabaseWorkerPool<T>::SetConnectionInfo(std::string_view infoString, uint8 const asyncThreads, uint8 const synchThreads)
{
    _connectionInfo = std::make_unique<MySQLConnectionInfo>(infoString);

    _async_threads = asyncThreads;
    _synch_threads = synchThreads;
}

template <class T>
uint32 DatabaseWorkerPool<T>::Open()
{
    WPFatal(_connectionInfo.get(), "Connection info was not set!");

    LOG_INFO("sql.driver", "Opening DatabasePool '{}'. Asynchronous connections: {}, synchronous connections: {}.",
        GetDatabaseName(), _async_threads, _synch_threads);

    _queue->Cancel();
    _connections[IDX_ASYNC].clear();
    _connections[IDX_SYNCH].clear();
    _queue->Reset();

    uint32 error = OpenConnections(IDX_ASYNC, _async_threads);

    if (error)
        return error;

    error = OpenConnections(IDX_SYNCH, _synch_threads);

    if (!error)
    {
        LOG_INFO("sql.driver", "DatabasePool '{}' opened successfully. {} total connections running.",
            GetDatabaseName(), (_connections[IDX_SYNCH].size() + _connections[IDX_ASYNC].size()));
    }

    LOG_INFO("sql.driver", " ");

    return error;
}

template <class T>
void DatabaseWorkerPool<T>::Close()
{
    LOG_INFO("sql.driver", "Closing down DatabasePool '{}'. Waiting for {} queries to finish...", GetDatabaseName(), _queue->Size());

    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        // The fence is process-local. Unresolved purchases are left to the
        // durable journal and recovery on the next start; never settle,
        // refund or clear them here.
        auto const fence = _characterFence.Describe();
        if (fence.protectedGuids || fence.awaitingSuccessor || fence.quarantined)
            LOG_WARN("sql.driver", "Character write fence at shutdown: {} protected ({} with an unresolved hold), {} awaiting successor, {} quarantined; the durable hold rows must be reconciled before sales resume",
                fence.protectedGuids, fence.unresolvedHolds, fence.awaitingSuccessor, fence.quarantined);
    }

    // Gracefully close async query queue, worker threads will block when the destructor
    // is called from the .clear() functions below until the queue is empty
    _queue->Shutdown();

    //! Closes the actualy MySQL connection.
    _connections[IDX_ASYNC].clear();

    LOG_INFO("sql.driver", "Asynchronous connections on DatabasePool '{}' terminated. Proceeding with synchronous connections.",
        GetDatabaseName());

    //! Shut down the synchronous connections
    //! There's no need for locking the connection, because DatabaseWorkerPool<>::Close
    //! should only be called after any other thread tasks in the core have exited,
    //! meaning there can be no concurrent access at this point.
    _connections[IDX_SYNCH].clear();

    LOG_INFO("sql.driver", "All connections on DatabasePool '{}' closed.", GetDatabaseName());
}

template <class T>
bool DatabaseWorkerPool<T>::PrepareStatements()
{
    for (auto const& connections : _connections)
    {
        for (auto const& connection : connections)
        {
            connection->LockIfReady();
            if (!connection->PrepareStatements())
            {
                connection->Unlock();
                Close();
                return false;
            }
            else
                connection->Unlock();

            std::size_t const preparedSize = connection->m_stmts.size();
            if (_preparedStatementSize.size() < preparedSize)
                _preparedStatementSize.resize(preparedSize);

            for (std::size_t i = 0; i < preparedSize; ++i)
            {
                // already set by another connection
                // (each connection only has prepared statements of it's own type sync/async)
                if (_preparedStatementSize[i] > 0)
                    continue;

                if (MySQLPreparedStatement* stmt = connection->m_stmts[i].get())
                {
                    uint32 const paramCount = stmt->GetParameterCount();

                    // WH only supports uint8 indices.
                    ASSERT(paramCount < std::numeric_limits<uint8>::max());

                    _preparedStatementSize[i] = static_cast<uint8>(paramCount);
                }
            }
        }
    }

    return true;
}

template <class T>
QueryResult DatabaseWorkerPool<T>::Query(std::string_view sql)
{
    return QueryRawInternal(sql,false);
}

template <class T>
QueryResult DatabaseWorkerPool<T>::QueryRawInternal(std::string_view sql,bool reviewedReadOnly)
{
    // Preserve outstanding accounting and connection unlock on every
    // exit, including exceptions after successful admission.
    struct DirectQuery
    {
        DatabaseWorkerPool* pool=nullptr;
        T* connection=nullptr;
        ~DirectQuery() { if (connection) connection->Unlock(); if (pool) pool->FinishDirectCharacterWrite(); }
    } guard;
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        auto element = ClassifyCharacterRawSql(sql);
        if (!FenceNeutral(element))
        {
            if (!AdmitDirectCharacterWrite({element}, {}, "Query(raw)"))
                return QueryResult(nullptr);
        }
        else
            ObserveDirectCharacterAccess(reviewedReadOnly);
        guard.pool=this;
    }
    guard.connection=GetFreeConnection();
    std::unique_ptr<ResultSet> result(guard.connection->Query(sql));
    if (!result || !result->GetRowCount() || !result->NextRow())
        return QueryResult(nullptr);
    return QueryResult(result.release());
}

template <class T>
PreparedQueryResult DatabaseWorkerPool<T>::Query(PreparedStatement<T>* stmt)
{
    std::unique_ptr<PreparedStatement<T>> statement(stmt);
    struct DirectQuery
    {
        DatabaseWorkerPool* pool=nullptr;
        T* connection=nullptr;
        ~DirectQuery() { if (connection) connection->Unlock(); if (pool) pool->FinishDirectCharacterWrite(); }
    } guard;
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        auto element=ClassifyCharacterStatement(stmt);
        if (!FenceNeutral(element))
        {
            if (!AdmitDirectCharacterWrite({element}, {}, "Query(prepared)"))
                return PreparedQueryResult(nullptr);
        }
        else
            ObserveDirectCharacterAccess(IsReviewedRepairReleaseRead(stmt));
        guard.pool=this;
    }
    guard.connection=GetFreeConnection();
    std::unique_ptr<PreparedResultSet> result(guard.connection->Query(statement.get()));
    if (!result || !result->GetRowCount())
        return PreparedQueryResult(nullptr);
    return PreparedQueryResult(result.release());
}

template <class T>
QueryCallback DatabaseWorkerPool<T>::AsyncQuery(std::string_view sql)
{
    BasicStatementTask* task = new BasicStatementTask(sql, true);
    // Store future result before enqueueing - task might get already processed and deleted before returning from this method
    QueryResultFuture result = task->GetFuture();
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        // Raw text is never refused; possible writes may taint a purchase.
        if (!PublishCharacterWrite(task, {ClassifyCharacterRawSql(sql)}, {}, "AsyncQuery(raw)"))
        {
            delete task;
            QueryResultPromise refused;
            refused.set_value(QueryResult(nullptr));
            return QueryCallback(refused.get_future());
        }
    }
    else
        Enqueue(task);
    return QueryCallback(std::move(result));
}

template <class T>
QueryCallback DatabaseWorkerPool<T>::AsyncQuery(PreparedStatement<T>* stmt)
{
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        auto element = ClassifyCharacterStatement(stmt);
        auto task = std::make_unique<PreparedStatementTask>(stmt, true);
        PreparedQueryResultFuture result = task->GetFuture();
        if (!PublishCharacterWrite(task.get(), {element}, {}, "AsyncQuery(prepared)",
            FenceNeutral(element) && IsReviewedRepairReleaseRead(stmt)))
        {
            // Refused: the task deletes its statement; report no result.
            PreparedQueryResultPromise refused;
            refused.set_value(PreparedQueryResult(nullptr));
            return QueryCallback(refused.get_future());
        }
        task.release();
        return QueryCallback(std::move(result));
    }
    PreparedStatementTask* task = new PreparedStatementTask(stmt, true);
    // Store future result before enqueueing - task might get already processed and deleted before returning from this method
    PreparedQueryResultFuture result = task->GetFuture();
    Enqueue(task);
    return QueryCallback(std::move(result));
}

namespace
{
    // A refused holder completes at once with no results; the holder's
    // buffer status stays NotChecked, so Checked/snapshot callers see it
    // as not complete.
    QueryResultHolderFuture RefusedHolder()
    {
        QueryResultHolderPromise refused;
        refused.set_value();
        return refused.get_future();
    }
}

template <class T>
bool DatabaseWorkerPool<T>::PublishHolder(SQLQueryHolderTask* task, SQLQueryHolderBase const* holder, char const* api)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)holder; (void)api;
        Enqueue(task);
        return true;
    }
    else
    {
        // Every queued statement is classified; unset slots are skipped.
        std::vector<Fence::Element> elements;
        if (holder)
            for (std::size_t i = 0; i < holder->GetPreparedQueryCount(); ++i)
                if (auto const* statement = holder->GetPreparedQuery(i))
                    elements.push_back(ClassifyCharacterStatement(statement));
        if (PublishCharacterWrite(task, elements, {}, api))
            return true;
        delete task; // the holder keeps its statements; nothing was executed
        return false;
    }
}

template <class T>
SQLQueryHolderCallback DatabaseWorkerPool<T>::DelayQueryHolder(std::shared_ptr<SQLQueryHolder<T>> holder)
{
    SQLQueryHolderTask* task = new SQLQueryHolderTask(holder);
    // Store future result before enqueueing - task might get already processed and deleted before returning from this method
    QueryResultHolderFuture result = task->GetFuture();
    if (!PublishHolder(task, holder.get(), "DelayQueryHolder"))
        return { std::move(holder), RefusedHolder() };
    return { std::move(holder), std::move(result) };
}

template <class T>
SQLQueryHolderCallback DatabaseWorkerPool<T>::DelayQueryHolderChecked(std::shared_ptr<SQLQueryHolder<T>> holder)
{
    SQLQueryHolderTask* task = new SQLQueryHolderTask(holder, QueryHolderMode::Checked);
    QueryResultHolderFuture result = task->GetFuture();
    if (!PublishHolder(task, holder.get(), "DelayQueryHolderChecked"))
        return { std::move(holder), RefusedHolder(), QueryHolderMode::Checked };
    return { std::move(holder), std::move(result), QueryHolderMode::Checked };
}

template <class T>
SQLQueryHolderCallback DatabaseWorkerPool<T>::DelayQueryHolderSnapshotOnce(std::shared_ptr<SQLQueryHolder<T>> holder)
{
    SQLQueryHolderTask* task = new SQLQueryHolderTask(holder, QueryHolderMode::ReadOnlySnapshot);
    QueryResultHolderFuture result = task->GetFuture();
    if (!PublishHolder(task, holder.get(), "DelayQueryHolderSnapshotOnce"))
        return { std::move(holder), RefusedHolder(), QueryHolderMode::ReadOnlySnapshot };
    return { std::move(holder), std::move(result), QueryHolderMode::ReadOnlySnapshot };
}

template <class T>
SQLTransaction<T> DatabaseWorkerPool<T>::BeginTransaction()
{
    return std::make_shared<Transaction<T>>();
}

template <class T>
void DatabaseWorkerPool<T>::CommitTransaction(SQLTransaction<T> transaction)
{
#ifdef ACORE_DEBUG
    //! Only analyze transaction weaknesses in Debug mode.
    //! Ideally we catch the faults in Debug mode and then correct them,
    //! so there's no need to waste these CPU cycles in Release mode.
    switch (transaction->GetSize())
    {
    case 0:
        LOG_DEBUG("sql.driver", "Transaction contains 0 queries. Not executing.");
        return;
    case 1:
        LOG_DEBUG("sql.driver", "Warning: Transaction only holds 1 query, consider removing Transaction context in code.");
        break;
    default:
        break;
    }
#endif // ACORE_DEBUG

    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        CommitCharacterTransaction(std::move(transaction), {});
    else
        Enqueue(new TransactionTask(transaction));
}

template <class T>
void DatabaseWorkerPool<T>::CommitCharacterTransaction(SQLTransaction<T> transaction,
    std::vector<CharacterWriteToken> const& tokens)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)tokens;
        Enqueue(new TransactionTask(transaction));
    }
    else
    {
        std::vector<Fence::Element> elements;
        if (transaction)
            for (auto const& query : transaction->m_queries)
                elements.push_back(ClassifyCharacterElement(query));
        auto task = std::make_unique<TransactionTask>(transaction);
        if (PublishCharacterWrite(task.get(), elements, tokens, "CommitTransaction"))
            task.release(); // the worker owns it once queued
        // Refused: no future exists on this legacy API; the refusal is
        // logged and the affected character quarantined by the fence.
    }
}

template <class T>
TransactionCallback DatabaseWorkerPool<T>::AsyncCommitTransaction(SQLTransaction<T> transaction)
{
#ifdef ACORE_DEBUG
    //! Only analyze transaction weaknesses in Debug mode.
    //! Ideally we catch the faults in Debug mode and then correct them,
    //! so there's no need to waste these CPU cycles in Release mode.
    switch (transaction->GetSize())
    {
        case 0:
            LOG_DEBUG("sql.driver", "Transaction contains 0 queries. Not executing.");
            break;
        case 1:
            LOG_DEBUG("sql.driver", "Warning: Transaction only holds 1 query, consider removing Transaction context in code.");
            break;
        default:
            break;
    }
#endif // ACORE_DEBUG

    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        return AsyncCommitCharacterTransaction(std::move(transaction), {});
    else
    {
        TransactionWithResultTask* task = new TransactionWithResultTask(transaction);
        TransactionFuture result = task->GetFuture();
        Enqueue(task);
        return TransactionCallback(std::move(result));
    }
}

namespace
{
    // A refused publication reports failure to the caller's callback.
    TransactionCallback RefusedTransaction()
    {
        TransactionPromise refused;
        refused.set_value(false);
        return TransactionCallback(refused.get_future());
    }
}

template <class T>
TransactionCallback DatabaseWorkerPool<T>::AsyncCommitCharacterTransaction(SQLTransaction<T> transaction,
    std::vector<CharacterWriteToken> const& tokens)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)tokens;
        TransactionWithResultTask* task = new TransactionWithResultTask(transaction);
        TransactionFuture result = task->GetFuture();
        Enqueue(task);
        return TransactionCallback(std::move(result));
    }
    else
    {
        std::vector<Fence::Element> elements;
        if (transaction)
            for (auto const& query : transaction->m_queries)
                elements.push_back(ClassifyCharacterElement(query));
        auto task = std::make_unique<TransactionWithResultTask>(transaction);
        TransactionFuture result = task->GetFuture();
        if (!PublishCharacterWrite(task.get(), elements, tokens, "AsyncCommitTransaction"))
            return RefusedTransaction();
        task.release();
        return TransactionCallback(std::move(result));
    }
}

template <class T>
TransactionCallback DatabaseWorkerPool<T>::AsyncCommitTransactionOnce(SQLTransaction<T> transaction,
    std::optional<uint64> expectedIdlePublication)
{
    std::vector<Fence::Element> elements;
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        if (transaction)
            for (auto const& query : transaction->m_queries)
                elements.push_back(ClassifyCharacterElement(query));
    auto task = std::make_unique<TransactionOnceTask>(std::move(transaction));
    TransactionFuture result = task->GetFuture();
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        if (!PublishCharacterWrite(task.get(), elements, {}, "AsyncCommitTransactionOnce",false,expectedIdlePublication))
            return RefusedTransaction();
    }
    else
    {
        if (expectedIdlePublication) return RefusedTransaction();
        Enqueue(task.get());
    }
    task.release(); // existing worker owns it once queued
    return TransactionCallback(std::move(result));
}

// The exact original attached load token is checked by the pool under
// the publication gate, even if the typed transaction contains only raw
// SQL. Raw classification/taint remains unchanged, never an exemption.
template <class T>
TransactionCallback DatabaseWorkerPool<T>::AsyncCommitNativeCharacterOnce(SQLTransaction<T> transaction,
    CharacterWriteToken originalOwner,std::optional<uint64> expectedIdlePublication)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
        return RefusedTransaction();
    else
    {
        if (!transaction || !originalOwner.guid || !originalOwner.epoch)
            return RefusedTransaction();
        std::vector<Fence::Element> elements;
        for (auto const& query:transaction->m_queries)
            elements.push_back(ClassifyCharacterElement(query));
        auto task=std::make_unique<TransactionOnceTask>(std::move(transaction));
        auto result=task->GetFuture();
        if (!PublishCharacterWrite(task.get(),elements,{originalOwner},"AsyncCommitNativeCharacterOnce",false,
            expectedIdlePublication,nullptr,originalOwner))
            return RefusedTransaction();
        task.release();
        return TransactionCallback(std::move(result));
    }
}

// Same original queue and one-shot transaction semantics. A claim refusal
// is explicitly distinguished; all other failures retain existing
// conservative recovery behavior. Nothing invokes gameplay under the gate.
template <class T>
TransactionCallback DatabaseWorkerPool<T>::AsyncCommitFrozenRepairOnce(SQLTransaction<T> transaction,
    std::optional<uint64> expectedIdlePublication,RepairClaim& claim,
    std::optional<CharacterWriteToken> originalOwner)
{
    claim.refused=false;
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
        return RefusedTransaction();
    else
    {
        std::vector<Fence::Element> elements;
        if (transaction)
            for (auto const& query : transaction->m_queries)
                elements.push_back(ClassifyCharacterElement(query));
        auto task=std::make_unique<TransactionOnceTask>(std::move(transaction));
        TransactionFuture result=task->GetFuture();
        std::vector<CharacterWriteToken> tokens;
        if (originalOwner) tokens.push_back(*originalOwner);
        if (!PublishCharacterWrite(task.get(),elements,tokens,"AsyncCommitFrozenRepairOnce",false,
                expectedIdlePublication,&claim,originalOwner))
            return RefusedTransaction();
        task.release();
        return TransactionCallback(std::move(result));
    }
}

template <class T>
void DatabaseWorkerPool<T>::DirectCommitTransaction(SQLTransaction<T>& transaction)
{
    struct DirectWrite
    {
        DatabaseWorkerPool* pool{nullptr};
        ~DirectWrite() { if (pool) pool->FinishDirectCharacterWrite(); }
    } directWrite;
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        std::vector<Fence::Element> elements;
        if (transaction)
            for (auto const& query : transaction->m_queries)
                elements.push_back(ClassifyCharacterElement(query));
        if (!AdmitDirectCharacterWrite(elements, {}, "DirectCommitTransaction"))
            return;
        directWrite.pool = this;
    }

    T* connection = GetFreeConnection();
    int errorCode = connection->ExecuteTransaction(transaction);

    if (!errorCode)
    {
        connection->Unlock();      // OK, operation succesful
        return;
    }

    //! Handle MySQL Errno 1213 without extending deadlock to the core itself
    /// @todo More elegant way
    if (errorCode == ER_LOCK_DEADLOCK)
    {
        //todo: handle multiple sync threads deadlocking in a similar way as async threads
        uint8 loopBreaker = 5;

        for (uint8 i = 0; i < loopBreaker; ++i)
        {
            if (!connection->ExecuteTransaction(transaction))
                break;
        }
    }

    //! Clean up now.
    transaction->Cleanup();

    connection->Unlock();
}

template <class T>
template <typename Authorize, typename Record>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::ExclusiveIdleCore(
    std::string_view precondition,SQLTransaction<T> const& transaction,std::string_view committedProof,
    Authorize&& authorize,Record&& record,
    Acore::AltProgressionTrustedSave::DurableSettlementIntentPlan const* durable,bool requireAcknowledgement,
    std::string_view allocationIdentitySql,Acore::AltProgressionTrustedSave::QuestAllocationIdentity* allocated)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)precondition; (void)transaction; (void)committedProof; (void)authorize; (void)record; (void)durable; (void)requireAcknowledgement; (void)allocationIdentitySql; (void)allocated;
        return Result::Unavailable;
    }
    else
    {
        if ((allocated && (allocationIdentitySql.empty() || !requireAcknowledgement)) ||
            (!allocated && !allocationIdentitySql.empty()))
            return Result::Unavailable;
        if (precondition.empty() || committedProof.empty() || !transaction || !transaction->GetSize())
            return Result::Unavailable;
        // Existing character prepared statements often exist only on
        // asynchronous connections. Do not pass them to a sync connection.
        // This narrow path accepts reviewed server-built raw DML only.
        for (auto const& element:transaction->m_queries)
            if (element.type!=SQL_ELEMENT_RAW)
                return Result::Unavailable;
        // Construct the two separate internal intent transactions before
        // taking the existing submission gate; no new pool submission.
        SQLTransaction<T> prepareIntent,finishIntent;
        if (durable)
        {
            prepareIntent=BeginTransaction();
            prepareIntent->Append(durable->prepare.statement);
            finishIntent=BeginTransaction();
            finishIntent->Append(durable->finish.statement);
        }
        // Pool lifecycle (open/close) is externally serialized, as for
        // all existing pool operations. Never hold a gate while waiting
        // for queued work or a synchronous connection to finish.
        // The gate is held until return: no publication can interleave
        // with the authorisation, the effect or the recorded outcome.
        std::unique_lock<std::mutex> gate(_characterSubmissionGate,std::try_to_lock);
        if (!gate.owns_lock() || _characterOutstanding->load()!=0 || !_queue->Empty())
            return Result::Busy;
        auto const& sync=_connections[IDX_SYNCH];
        if (sync.empty() || _connections[IDX_ASYNC].empty())
            return Result::Unavailable;
        if (!authorize())
            return Result::Unavailable;
        // Claim ALL synchronous connections without waiting. Ordinary
        // direct writers cannot race the exact predicate/effect/readback.
        struct Locks
        {
            std::vector<T*> connections;
            ~Locks() { for (auto* connection:connections) connection->Unlock(); }
        } locks;
        locks.connections.reserve(sync.size());
        for (auto const& connection:sync)
        {
            if (!connection->LockIfReady())
                return Result::Busy;
            locks.connections.push_back(connection.get());
        }
        auto* connection=locks.connections.front();
        auto read=[connection](std::string_view predicate)->int
        {
            std::unique_ptr<ResultSet> row(connection->Query(
                Acore::StringFormat("SELECT IF(({}),1,0)",predicate)));
            if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=1 || !row->NextRow())
                return -1;
            auto* f=row->Fetch();
            if (!f || f[0].IsNull()) return -1;
            auto const value=f[0].template Get<uint32>();
            return value<=1?static_cast<int>(value):-1;
        };
        // Count the direct exclusive lane as a publication too; it bypasses
        // the normal worker-queue and direct-write entry points.
        _repairReleasePublication.Record();
        // No gameplay callback, hook, or new pool submission under these
        // locks. The transaction itself must repeat its guarded preimage.
        try
        {
            // Caller must exclude any previously committed operation here,
            // and include its exact durable identity in committedProof.
            if (read(precondition)!=1)
            {
                record(Result::PreconditionRejected);
                return Result::PreconditionRejected;
            }
        }
        catch (...)
        {
            record(Result::PreconditionRejected);
            return Result::PreconditionRejected;
        }
        if (durable)
        {
            // Before the effect, require a newly persisted, exact pending
            // intent. A pre-existing intent is not permission to retry.
            try
            {
                if (read(durable->prepare.precondition)!=1)
                    return Result::Unavailable;
            }
            catch (...) { return Result::Unavailable; }
            try
            {
                // Readback cannot convert a lost commit acknowledgement
                // into authorization to submit a subsequent effect.
                if (!connection->ExecuteTransactionOnce(prepareIntent) ||
                    read(durable->prepare.committedProof)!=1)
                {
                    record(Result::Uncertain);
                    return Result::Uncertain;
                }
            }
            catch (...)
            {
                record(Result::Uncertain);
                return Result::Uncertain;
            }
        }
        // Even a false acknowledgement may hide a committed operation.
        // Never retry or infer rejection from missing acknowledgement.
        Result outcome=Result::Uncertain;
        Acore::AltProgressionTrustedSave::QuestAllocationIdentity originalIdentity{};
        try
        {
            bool const acknowledged=connection->ExecuteTransactionOnce(transaction);
            // Keep legacy checked-transaction semantics unchanged.
            // The durable native settlement lane requires BOTH original
            // commit acknowledgement and exact proof. A lost ack never
            // advances the intent, even if the effect may have committed.
            outcome=(!(durable || requireAcknowledgement) || acknowledged) && read(committedProof)==1 ?
                Result::VerifiedCommit : Result::Uncertain;
            if (allocated && outcome==Result::VerifiedCommit)
            {
                // Same original execution, connection and publication
                // gate as the commit and proof. Failure cannot authorize
                // another allocation or a later lookup-based continuation.
                outcome=Result::Uncertain;
                std::unique_ptr<ResultSet> row(connection->Query(allocationIdentitySql));
                if (row && row->GetRowCount()==1 && row->GetFieldCount()==2 && row->NextRow())
                {
                    auto* f=row->Fetch();
                    if (f && !f[0].IsNull() && !f[1].IsNull())
                    {
                        auto sequence=f[0].template Get<uint64>(),attempt=f[1].template Get<uint64>();
                        if (sequence && attempt)
                        {
                            originalIdentity={sequence,attempt};
                            outcome=Result::VerifiedCommit;
                        }
                    }
                }
            }
            if (durable && outcome==Result::VerifiedCommit)
            {
                // Only this original execution may finalize the retained
                // intent after acknowledged commit and exact effect proof.
                // Failure remains uncertain, never retry or authorize restart.
                outcome=Result::Uncertain;
                if (read(durable->finish.precondition)==1)
                {
                    if (connection->ExecuteTransactionOnce(finishIntent) &&
                        read(durable->finish.committedProof)==1)
                        outcome=Result::VerifiedCommit;
                }
            }
        }
        catch (...) { outcome=Result::Uncertain; }
        if (allocated && outcome==Result::VerifiedCommit)
            *allocated=originalIdentity;
        record(outcome);
        return outcome;
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryExclusiveIdleTransactionOnce(
    std::string_view precondition,SQLTransaction<T> const& transaction,std::string_view committedProof)
{
    // Unattributable raw DML: deferred (Busy) while it would taint or
    // quarantine a purchase, instead of running and harming it.
    auto result=ExclusiveIdleCore(precondition,transaction,committedProof,
        [this] { return !_characterFence.RawSensitive(); },
        [](ExclusiveIdleResult) {});
    if (result==ExclusiveIdleResult::Unavailable && _characterFence.RawSensitive())
        return ExclusiveIdleResult::Busy;
    return result;
}

template <class T>
bool DatabaseWorkerPool<T>::PrepareTrustedOccurrenceWrite(TrustedOccurrenceHold const& hold)
{
    // Called ONLY by ExclusiveIdleCore authorization under submission gate.
    // Match an affected occurrence, not just one recipient or session.
    for (auto const& prior:_trustedOccurrenceHolds)
        if (prior.domain==hold.domain && ((prior.sequence && hold.sequence && prior.sequence==hold.sequence) ||
            prior.requestKey==hold.requestKey || prior.canonicalStart==hold.canonicalStart))
            return false;
    // Reserve storage BEFORE any effect. Outcome recording then moves an
    // already constructed record without allocating after a possible commit.
    try
    {
        if (_trustedOccurrenceHolds.size()==_trustedOccurrenceHolds.max_size())
            return false;
        _trustedOccurrenceHolds.reserve(_trustedOccurrenceHolds.size()+1);
    }
    catch (...) { return false; }
    return true;
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryAllocateTrustedBossOccurrenceOnce(
    Acore::AltProgressionTrustedSave::OccurrenceStart const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)request;
        return Result::Unavailable;
    }
    else
    {
        if (request.kind!=0) return Result::Unavailable;
        auto plan=Acore::AltProgressionTrustedSave::BuildOccurrenceAllocation(request);
        if (!plan) return Result::Unavailable;
        auto transaction=BeginTransaction();
        transaction->Append(plan->statement);
        // The database, not the caller, allocates the sequence. Unknown
        // sequence is not a wildcard: retain the exact request/start.
        // Stable canonical producer identity and durable startup/consumer
        // containment remain required before using this in gameplay.
        TrustedOccurrenceHold hold{request.domain,0,0,0,request.requestKey,request.canonicalStart};
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,&hold] { return !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryAllocateTrustedQuestOnce(
    CharacterWriteToken token,Acore::AltProgressionTrustedSave::RecipientStart const& request,
    IndividualProgressionNokhorRouteRead::Preimage const* nokhor,
    Acore::AltProgressionTrustedSave::QuestAllocationIdentity* allocated,
    Acore::AltProgressionTrustedSave::NokhorRetryCursor const* cursor)
{
    using Result=ExclusiveIdleResult;
    if (allocated) *allocated={};
    if (bool(allocated)!=bool(nokhor) || (cursor && !nokhor)) return Result::Unavailable;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)token; (void)request; (void)nokhor; (void)cursor;
        return Result::Unavailable;
    }
    else
    {
        if (!token.guid || !token.epoch || token.guid!=request.guid || token.epoch!=request.epoch)
            return Result::Unavailable;
        auto plan=Acore::AltProgressionTrustedSave::BuildQuestAllocation(request,nokhor,false,cursor);
        if (!plan) return Result::Unavailable;
        std::string identitySql;
        auto initialPrecondition=plan->precondition;
        std::optional<Acore::AltProgressionTrustedSave::DurableSettlementIntentPlan> durable;
        if (allocated)
        {
            auto sql=Acore::AltProgressionTrustedSave::NokhorAllocationIdentitySql(request,*nokhor,cursor);
            durable=Acore::AltProgressionTrustedSave::BuildDurableNokhorAllocation(request,*nokhor,cursor);
            // Initial gate runs before intent creation; effect gate repeats
            // the exact pending intent in the mandatory recipient INSERT.
            plan=Acore::AltProgressionTrustedSave::BuildQuestAllocation(request,nokhor,true,cursor);
            if (!sql || !durable || !plan) return Result::Unavailable;
            identitySql=std::move(*sql);
        }
        auto transaction=BeginTransaction();
        for (auto const& sql:plan->statements) transaction->Append(sql);
        TrustedOccurrenceHold hold{request.occurrence.domain,0,token.epoch,token.guid,
            request.occurrence.requestKey,request.occurrence.canonicalStart};
        if (durable) hold.settlementAccount=request.account;
        return ExclusiveIdleCore(initialPrecondition,transaction,plan->committedProof,
            [this,token,&hold] { return _characterFence.OwnsLoad(token) &&
                !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            },durable?&*durable:nullptr,nokhor!=nullptr,identitySql,allocated);
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryRegisterTrustedRecipientOnce(
    CharacterWriteToken token,Acore::AltProgressionTrustedSave::RecipientStart const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)token; (void)request;
        return Result::Unavailable;
    }
    else
    {
        if (!token.guid || !token.epoch || token.guid!=request.guid || token.epoch!=request.epoch)
            return Result::Unavailable;
        if (request.occurrence.kind!=0) return Result::Unavailable;
        auto plan=Acore::AltProgressionTrustedSave::BuildRecipientAllocation(request,true);
        if (!plan) return Result::Unavailable;
        auto transaction=BeginTransaction();
        transaction->Append(plan->statement);
        TrustedOccurrenceHold hold{request.occurrence.domain,request.sequence,token.epoch,token.guid,
            request.occurrence.requestKey,request.occurrence.canonicalStart};
        // Same publication gate/registry as purchase protection. Native
        // provenance and durable startup recovery remain separate gates.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,token,&hold] { return _characterFence.OwnsLoad(token) &&
                !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryCompleteTrustedOccurrenceOnce(
    Acore::AltProgressionTrustedSave::RegisteredOccurrenceCompletion const& request,CharacterWriteToken questOwner)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)request; (void)questOwner;
        return Result::Unavailable;
    }
    else
    {
        auto plan=Acore::AltProgressionTrustedSave::BuildRegisteredOccurrenceCompletion(request);
        if (!plan) return Result::Unavailable;
        auto const& c=request.completed;
        bool const quest=c.start.kind==1;
        if (quest)
        {
            auto const& p=request.recipients.front().start;
            if (!questOwner.guid || !questOwner.epoch || questOwner.guid!=p.guid || questOwner.epoch!=p.epoch)
                return Result::Unavailable;
        }
        else if (questOwner.guid || questOwner.epoch) return Result::Unavailable;
        auto transaction=BeginTransaction();
        transaction->Append(plan->statement);
        TrustedOccurrenceHold hold{c.start.domain,c.sequence,questOwner.epoch,questOwner.guid,
            c.start.requestKey,c.start.canonicalStart};
        for (auto const& r:request.recipients)
            hold.originalRecipients.push_back({r.start.guid,r.start.epoch});
        // Boss completion is shared: do not require leavers to retain an
        // attached token. The exact durable original partition and reviewed
        // native producer must prove the event; no individual grant here.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,quest,questOwner,&hold] { return (!quest || _characterFence.OwnsLoad(questOwner)) &&
                !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryAbortTrustedBossOccurrenceOnce(
    Acore::AltProgressionTrustedSave::NormalOccurrenceAbort const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)request;
        return Result::Unavailable;
    }
    else
    {
        auto plan=Acore::AltProgressionTrustedSave::BuildNormalOccurrenceAbort(request,true);
        if (!plan) return Result::Unavailable;
        auto const& start=request.start;
        auto transaction=BeginTransaction();
        for (auto const& statement:plan->statements) transaction->Append(statement);
        TrustedOccurrenceHold hold{start.domain,request.sequence,0,0,start.requestKey,start.canonicalStart};
        for (auto const& r:request.recipients)
            hold.originalRecipients.push_back({r.start.guid,r.start.epoch});
        // Shared terminal disposition uses exact original durable identities,
        // not an arbitrary live controlling character. Never resolve an
        // uncertain occurrence here; audited recovery is separate.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,&hold] { return !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryDisposeTrustedBossNoncreditOnce(
    Acore::AltProgressionTrustedSave::CompletedNoncreditDisposition const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)request;
        return Result::Unavailable;
    }
    else
    {
        auto plan=Acore::AltProgressionTrustedSave::BuildCompletedNoncreditDisposition(request);
        if (!plan) return Result::Unavailable;
        auto const& start=request.completed.start;
        auto transaction=BeginTransaction();
        for (auto const& statement:plan->statements) transaction->Append(statement);
        TrustedOccurrenceHold hold{start.domain,request.completed.sequence,0,0,start.requestKey,start.canonicalStart};
        for (auto const& r:request.recipients)
            hold.originalRecipients.push_back({r.start.guid,r.start.epoch});
        // Shared terminal disposition uses exact original durable identities,
        // not an arbitrary live controlling character. Never resolve an
        // uncertain occurrence here; audited recovery is separate.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,&hold] { return !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TryCreditTrustedRecipientOnce(
    CharacterWriteToken token,Acore::AltProgressionTrustedSave::RecipientCredit const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)token; (void)request;
        return Result::Unavailable;
    }
    else
    {
        auto const& original=request.start;
        if (!token.guid || !token.epoch || token.guid!=original.guid || token.epoch!=original.epoch)
            return Result::Unavailable;
        auto plan=Acore::AltProgressionTrustedSave::BuildRecipientCredit(request,true);
        if (!plan) return Result::Unavailable;
        auto transaction=BeginTransaction();
        transaction->Append(plan->statement);
        TrustedOccurrenceHold hold{original.occurrence.domain,original.sequence,token.epoch,token.guid,
            original.occurrence.requestKey,original.occurrence.canonicalStart};
        // Credit recording is not settlement or proof of native eligibility.
        // Use exactly the existing publication/owner and uncertainty boundary.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,token,&hold] { return _characterFence.OwnsLoad(token) &&
                !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            });
    }
}

template <class T>
typename DatabaseWorkerPool<T>::ExclusiveIdleResult DatabaseWorkerPool<T>::TrySettleTrustedRecipientOnce(
    CharacterWriteToken token,Acore::AltProgressionTrustedSave::NativeSourceMarkerSave const& request)
{
    using Result=ExclusiveIdleResult;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)token; (void)request;
        return Result::Unavailable;
    }
    else
    {
        auto const& original=request.settlement.credit.start;
        if (!token.guid || !token.epoch || token.guid!=original.guid || token.epoch!=original.epoch)
            return Result::Unavailable;
        auto plan=Acore::AltProgressionTrustedSave::BuildNativeSourceMarkerSettlement(request);
        auto durable=Acore::AltProgressionTrustedSave::BuildDurableSettlementIntent(request);
        if (!plan || !durable) return Result::Unavailable;
        auto transaction=BeginTransaction();
        for (auto const& statement:plan->statements) transaction->Append(statement);
        TrustedOccurrenceHold hold{original.occurrence.domain,original.sequence,token.epoch,token.guid,
            original.occurrence.requestKey,original.occurrence.canonicalStart};
        hold.settlementAccount=original.account;
        // No gameplay callbacks under the gate. This candidate is not
        // permission to bypass native dirty capture, canonical provenance,
        // durable unresolved-state reconciliation or other lifecycle checks.
        return ExclusiveIdleCore(plan->precondition,transaction,plan->committedProof,
            [this,token,&hold] { return _characterFence.OwnsLoad(token) &&
                !_characterFence.RawSensitive() && PrepareTrustedOccurrenceWrite(hold); },
            [this,&hold](Result outcome) {
                if (outcome==Result::Uncertain)
                    _trustedOccurrenceHolds.push_back(std::move(hold));
            },&*durable);
    }
}

template <class T>
Fence::BeginResult DatabaseWorkerPool<T>::BeginCharacterPurchaseProtection(uint32 guid, uint64 operationId)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid; (void)operationId;
        return Fence::BeginResult::Invalid;
    }
    else
    {
        // Same gate as publication: every write published after this
        // returns is checked against the new epoch.
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        auto result = _characterFence.BeginProtection(guid, operationId);
        if (result == Fence::BeginResult::Protected)
            LOG_INFO("sql.sql", "Character write fence: protection begun for character {} operation {}", guid, operationId);
        return result;
    }
}

template <class T>
typename DatabaseWorkerPool<T>::PurchaseStepResult DatabaseWorkerPool<T>::TryAuthorizedPurchaseStepOnce(
    uint32 guid, uint64 operationId, CharacterPurchaseStep step, std::string_view precondition,
    SQLTransaction<T> const& transaction, std::string_view committedProof, Fence::StepAuthorization* refusal,
    uint32 forwardAccount)
{
    if (refusal)
        *refusal = Fence::StepAuthorization::Authorized;
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid; (void)operationId; (void)step; (void)precondition; (void)transaction; (void)committedProof;
        (void)forwardAccount;
        return PurchaseStepResult::Unavailable;
    }
    else
    {
        // Authorisation is decided under the gate, after the idle check,
        // so no publication can interleave with it or with the effect.
        auto authorization = Fence::StepAuthorization::Authorized;
        bool reached = false;
        auto result = ExclusiveIdleCore(precondition, transaction, committedProof,
            [&]
            {
                // Same gate as trusted settlement publication. Refuse new
                // forward payment steps even when durable intent creation
                // itself was uncertain and no row exists. Do not prevent
                // cancellation or release of an already protected purchase.
                // Account comes from the immutable server-built quote, whose
                // SQL preimage verifies the current buyer/account binding.
                if (forwardAccount && (step==Fence::Step::Hold || step==Fence::Step::Reserve ||
                    step==Fence::Step::SettleDebit))
                    for (auto const& held:_trustedOccurrenceHolds)
                        if (held.settlementAccount==forwardAccount || (held.guid==guid && held.settlementAccount))
                            return false;
                reached = true;
                authorization = _characterFence.AuthorizeStep(guid, operationId, step);
                return authorization == Fence::StepAuthorization::Authorized;
            },
            [&](ExclusiveIdleResult outcome)
            {
                auto recorded = outcome == ExclusiveIdleResult::VerifiedCommit ? Fence::StepOutcome::VerifiedCommit :
                    outcome == ExclusiveIdleResult::PreconditionRejected ? Fence::StepOutcome::PreconditionRejected :
                    Fence::StepOutcome::Uncertain;
                _characterFence.RecordStep(guid, operationId, step, recorded);
                if (recorded == Fence::StepOutcome::Uncertain)
                    LOG_ERROR("sql.sql", "Character write fence: uncertain purchase step {} for character {} operation {}; character quarantined",
                        static_cast<uint32>(step), guid, operationId);
            });
        switch (result)
        {
            case ExclusiveIdleResult::Busy: return PurchaseStepResult::Busy;
            case ExclusiveIdleResult::PreconditionRejected: return PurchaseStepResult::PreconditionRejected;
            case ExclusiveIdleResult::VerifiedCommit: return PurchaseStepResult::VerifiedCommit;
            case ExclusiveIdleResult::Uncertain: return PurchaseStepResult::Uncertain;
            case ExclusiveIdleResult::Unavailable: break;
        }
        if (reached && authorization != Fence::StepAuthorization::Authorized)
        {
            if (refusal)
                *refusal = authorization;
            return PurchaseStepResult::NotAuthorized;
        }
        return PurchaseStepResult::Unavailable;
    }
}

template <class T>
Fence::EndResult DatabaseWorkerPool<T>::EndCharacterPurchaseProtection(uint32 guid, uint64 operationId)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid; (void)operationId;
        return Fence::EndResult::NotProtected;
    }
    else
    {
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        return _characterFence.EndProtection(guid, operationId);
    }
}

template <class T>
std::optional<uint64> DatabaseWorkerPool<T>::PendingCharacterHoldRelease(uint32 guid) const
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid;
        return std::nullopt;
    }
    else
        return _characterFence.PendingRelease(guid);
}

template <class T>
typename DatabaseWorkerPool<T>::PurchaseStepResult DatabaseWorkerPool<T>::TryAdmitSuccessorAfterReleaseOnce(
    uint32 guid, uint64 operationId, std::string_view precondition, SQLTransaction<T> const& transaction,
    std::string_view committedProof, Fence::Admission& admission, Fence::StepAuthorization* refusal)
{
    admission = {Fence::AdmitResult::Invalid, {}};
    if (refusal)
        *refusal = Fence::StepAuthorization::Authorized;
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid; (void)operationId; (void)precondition; (void)transaction; (void)committedProof;
        return PurchaseStepResult::Unavailable;
    }
    else
    {
        auto authorization = Fence::StepAuthorization::Authorized;
        bool reached = false;
        auto result = ExclusiveIdleCore(precondition, transaction, committedProof,
            [&]
            {
                reached = true;
                authorization = _characterFence.AuthorizeRelease(guid, operationId);
                return authorization == Fence::StepAuthorization::Authorized;
            },
            [&](ExclusiveIdleResult outcome)
            {
                auto recorded = outcome == ExclusiveIdleResult::VerifiedCommit ? Fence::StepOutcome::VerifiedCommit :
                    outcome == ExclusiveIdleResult::PreconditionRejected ? Fence::StepOutcome::PreconditionRejected :
                    Fence::StepOutcome::Uncertain;
                admission = _characterFence.RecordReleaseAndAdmit(guid, operationId, recorded);
                if (recorded == Fence::StepOutcome::Uncertain)
                    LOG_ERROR("sql.sql", "Character write fence: uncertain hold release for character {} operation {}; character quarantined",
                        guid, operationId);
            });
        switch (result)
        {
            case ExclusiveIdleResult::Busy: return PurchaseStepResult::Busy;
            case ExclusiveIdleResult::PreconditionRejected: return PurchaseStepResult::PreconditionRejected;
            case ExclusiveIdleResult::VerifiedCommit: return PurchaseStepResult::VerifiedCommit;
            case ExclusiveIdleResult::Uncertain: return PurchaseStepResult::Uncertain;
            case ExclusiveIdleResult::Unavailable: break;
        }
        if (reached && authorization != Fence::StepAuthorization::Authorized)
        {
            if (refusal)
                *refusal = authorization;
            return PurchaseStepResult::NotAuthorized;
        }
        return PurchaseStepResult::Unavailable;
    }
}

template <class T>
bool DatabaseWorkerPool<T>::TryReadIdleCharacterSettings(CharacterWriteToken token, PreparedQueryResult& result)
{
    result.reset();
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    {
        (void)token;
        return false;
    }
    else
    {
        // Do not block the world thread waiting for the async queue or
        // a busy direct connection. All tracked publications take this gate.
        std::unique_lock<std::mutex> gate(_characterSubmissionGate,std::try_to_lock);
        if (!gate.owns_lock() || _characterOutstanding->load()!=0 || !_queue->Empty() ||
            !_characterFence.OwnsLoad(token))
            return false;
        auto const& sync=_connections[IDX_SYNCH];
        if (sync.empty()) return false;
        struct Locks
        {
            std::vector<T*> connections;
            ~Locks() { for (auto* connection:connections) connection->Unlock(); }
        } locks;
        locks.connections.reserve(sync.size());
        for (auto const& connection:sync)
        {
            if (!connection->LockIfReady()) return false;
            locks.connections.push_back(connection.get());
        }
        try
        {
            std::unique_ptr<PreparedStatement<T>> stmt(GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS));
            stmt->SetData(0,token.guid);
            std::unique_ptr<PreparedResultSet> rows(locks.connections.front()->Query(stmt.get()));
            if (!rows || !rows->IsFullyBuffered()) return false;
            if (rows->GetRowCount()) result=PreparedQueryResult(rows.release());
            return true;
        }
        catch (...) { return false; }
    }
}

template <class T>
Fence::Admission DatabaseWorkerPool<T>::AdmitCharacterLoad(uint32 guid)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid;
        return {Fence::AdmitResult::Invalid, {}};
    }
    else
    {
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        auto admission = _characterFence.AdmitLoad(guid);
        if (!admission.Allowed())
            LOG_WARN("sql.sql", "Character write fence refused load admission of character {} (result {})",
                guid, static_cast<uint32>(admission.result));
        return admission;
    }
}

template <class T>
Fence::ReleaseResult DatabaseWorkerPool<T>::ReleaseCharacterLoad(CharacterWriteToken token)
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)token;
        return Fence::ReleaseResult::Stale;
    }
    else
    {
        // Under the gate: every write published before this returns was
        // checked against the token being retired.
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        auto result = _characterFence.ReleaseLoad(token);
        if (result != Fence::ReleaseResult::Released)
            LOG_ERROR("sql.sql", "Character write fence: stale load release for character {} epoch {}", token.guid, token.epoch);
        return result;
    }
}

template <class T>
bool DatabaseWorkerPool<T>::BlocksCharacterAdmission(uint32 guid) const
{
    if constexpr (!std::is_same_v<T, CharacterDatabaseConnection>)
    {
        (void)guid;
        return false;
    }
    else
        return _characterFence.BlocksAdmission(guid);
}

template <class T>
typename DatabaseWorkerPool<T>::CharacterWriteDiagnostics DatabaseWorkerPool<T>::DescribeCharacterWriteDiagnostics() const
{
    CharacterWriteDiagnostics d;
    d.fence = _characterFence.Describe();
    d.outstanding = _characterOutstanding->load();
    d.asyncConnections = _connections[IDX_ASYNC].size();
    d.syncConnections = _connections[IDX_SYNCH].size();
    return d;
}

template <class T>
bool DatabaseWorkerPool<T>::BeginNativeCharacterOwnership(CharacterWriteToken token)
{
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
        return false;
    else
    {
        std::unique_lock<std::mutex> gate(_characterSubmissionGate,std::try_to_lock);
        return gate.owns_lock() && _characterOutstanding->load()==0 && _queue->Empty() &&
            _characterFence.BeginNativeOwnership(token);
    }
}

template <class T>
bool DatabaseWorkerPool<T>::EndNativeCharacterOwnership(CharacterWriteToken token)
{
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
        return false;
    else
    {
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        return _characterFence.EndNativeOwnership(token);
    }
}

template <class T>
bool DatabaseWorkerPool<T>::PublishCharacterWrite(SQLOperation* op, std::vector<Fence::Element> const& elements,
    std::vector<CharacterWriteToken> const& tokens, char const* api,bool reviewedReadOnly,
    std::optional<uint64> expectedIdlePublication,RepairClaim* claim,
    std::optional<CharacterWriteToken> originalOwner)
{
    std::lock_guard<std::mutex> gate(_characterSubmissionGate);
    // Bind only the original local load, never a successor or another
    // character's keyed statement. Validate before the stateful fence or
    // repair claim; an unbound legacy statement cannot borrow this token.
    if (originalOwner)
    {
        auto const& owner=*originalOwner;
        if (tokens.size()!=1 || tokens.front().guid!=owner.guid || tokens.front().epoch!=owner.epoch ||
            !_characterFence.OwnsLoad(owner))
            return false;
        for (auto const& element:elements)
            if (element.kind==Fence::ElementKind::Malformed ||
                (element.kind==Fence::ElementKind::Keyed &&
                    (element.guid!=owner.guid || (element.preparedToken &&
                        (element.preparedToken->guid!=owner.guid || element.preparedToken->epoch!=owner.epoch)))))
                return false;
    }
    // Validate the original idle observation under the SAME gate as queue
    // publication. No intervening routed write or outstanding task can
    // sneak between the check and submission. This is not a lifetime lock.
    if (expectedIdlePublication &&
        (!_repairReleasePublication.Unchanged(*expectedIdlePublication) ||
            _characterOutstanding->load()!=0 || !_queue->Empty()))
        return false;
    // CheckPublication is stateful (raw taint/refused-key quarantine).
    // Claim before it, so a lost interruption race cannot touch it. A
    // successful claim is NOT proof of publication if later checks fail.
    if (claim && !claim->token.TryClaim(claim->operation,claim->generation,claim->phase))
    {
        claim->refused=true;
        return false;
    }
    auto decision = _characterFence.CheckPublication(elements, tokens,originalOwner);
    if (!decision.allowed)
    {
        LOG_ERROR("sql.sql", "Character write fence refused {} ({} keyed, {} malformed): {}. Nothing was published.",
            api, decision.refusedKeyed, decision.malformed, DescribeRefusal(decision));
        return false;
    }
    LogRawEffect(decision, api);
    if (!reviewedReadOnly) _repairReleasePublication.Record();
    op->TrackOutstanding(_characterOutstanding);
    _queue->Push(op);
    return true;
}

template <class T>
bool DatabaseWorkerPool<T>::AdmitDirectCharacterWrite(std::vector<Fence::Element> const& elements,
    std::vector<CharacterWriteToken> const& tokens, char const* api)
{
    std::lock_guard<std::mutex> gate(_characterSubmissionGate);
    auto decision = _characterFence.CheckPublication(elements, tokens);
    if (!decision.allowed)
    {
        LOG_ERROR("sql.sql", "Character write fence refused {} ({} keyed, {} malformed): {}. Nothing was executed.",
            api, decision.refusedKeyed, decision.malformed, DescribeRefusal(decision));
        return false;
    }
    LogRawEffect(decision, api);
    _repairReleasePublication.Record();
    _characterOutstanding->fetch_add(1);
    return true;
}

template <class T>
void DatabaseWorkerPool<T>::LogRawEffect(Fence::Publication const& decision, char const* api)
{
    if (decision.tainted || decision.quarantined)
        LOG_ERROR("sql.sql", "Character write fence: raw character SQL via {} while a purchase is unresolved; {} purchase(s) may now only cancel, {} debited buyer(s) quarantined for reconciliation",
            api, decision.tainted, decision.quarantined);
}

template <class T>
std::optional<uint64> DatabaseWorkerPool<T>::TryObserveRepairReleasePoolIdle()
{
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
        return std::nullopt;
    else
    {
        std::unique_lock<std::mutex> gate(_characterSubmissionGate,std::try_to_lock);
        if (!gate.owns_lock() || _characterOutstanding->load()!=0 || !_queue->Empty() ||
            _connections[IDX_SYNCH].empty() || _connections[IDX_ASYNC].empty())
            return std::nullopt;
        auto const stamp=_repairReleasePublication.Arm();
        if (stamp>=std::numeric_limits<uint64>::max()-1) return std::nullopt;
        return stamp;
    }
}

template <class T>
std::unique_lock<std::mutex> DatabaseWorkerPool<T>::TryAcquireRepairReleasePoolGate(uint64 stamp,bool& changed)
{
    changed=false;
    if constexpr (!std::is_same_v<T,CharacterDatabaseConnection>)
    { changed=true; return {}; }
    else
    {
        std::unique_lock<std::mutex> gate(_characterSubmissionGate,std::try_to_lock);
        if (!gate.owns_lock()) return {};
        // The sole allowed publication is the exact coordinator's fresh
        // async proof submitted between these two observations. Only
        // explicitly reviewed pure reads/pings are exempt from this stamp;
        // all outstanding tasks must still drain. Unknown activity blocks.
        if (!stamp || stamp>=std::numeric_limits<uint64>::max()-1 ||
            !_repairReleasePublication.Unchanged(stamp+1))
        { changed=true; return {}; }
        // The proof future can be ready before its worker task is destroyed.
        // Busy is retryable only as a local observation, never another SQL
        // submission. The same stamp must still match on the next attempt.
        if (_characterOutstanding->load()!=0 || !_queue->Empty()) return {};
        return gate;
    }
}

template <class T>
void DatabaseWorkerPool<T>::ObserveDirectCharacterAccess(bool reviewedReadOnly)
{
    std::lock_guard<std::mutex> gate(_characterSubmissionGate);
    if (!reviewedReadOnly) _repairReleasePublication.Record();
    _characterOutstanding->fetch_add(1);
}

template <class T>
void DatabaseWorkerPool<T>::FinishDirectCharacterWrite()
{
    _characterOutstanding->fetch_sub(1);
}

template <class T>
PreparedStatement<T>* DatabaseWorkerPool<T>::GetPreparedStatement(PreparedStatementIndex index)
{
    return new PreparedStatement<T>(index, _preparedStatementSize[index]);
}

template <class T>
void DatabaseWorkerPool<T>::EscapeString(std::string& str)
{
    if (str.empty())
        return;

    char* buf = new char[str.size() * 2 + 1];
    EscapeString(buf, str.c_str(), uint32(str.size()));
    str = buf;
    delete[] buf;
}

template <class T>
void DatabaseWorkerPool<T>::KeepAlive()
{
    //! Ping synchronous connections
    for (auto& connection : _connections[IDX_SYNCH])
    {
        if (connection->LockIfReady())
        {
            connection->Ping();
            connection->Unlock();
        }
    }

    //! Assuming all worker threads are free, every worker thread will receive 1 ping operation request
    //! If one or more worker threads are busy, the ping operations will not be split evenly, but this doesn't matter
    //! as the sole purpose is to prevent connections from idling.
    auto const count = _connections[IDX_ASYNC].size();

    for (uint8 i = 0; i < count; ++i)
        Enqueue(new PingOperation,true);
}

/**
* @brief Returns true if the version string given is incompatible
*
* Intended to be used with mysql_get_server_info()'s output as the source
*
* DatabaseIncompatibleVersion("8.0.35") => false
* DatabaseIncompatibleVersion("5.6.6") => true
*
* Adapted from stackoverflow response
* https://stackoverflow.com/a/2941508
*
* @param mysqlVersion The output from GetServerInfo()/mysql_get_server_info()
* @return Returns true if the Server version is incompatible
*/
bool DatabaseIncompatibleVersion(std::string const mysqlVersion)
{
    // anon func to turn a version string into an array of uint8
    // "1.2.3" => [1, 2, 3]
    auto parse = [](std::string const& input)
    {
        std::vector<uint8> result;
        std::istringstream parser(input);
        result.push_back(parser.get());
        for (int i = 1; i < 3; i++)
        {
            // Skip period
            parser.get();
            // Append int from parser to output
            result.push_back(parser.get());
        }
        return result;
    };

    // default to values for MySQL
    uint8 offset = 0;
    std::string minVersion = MIN_MYSQL_SERVER_VERSION;

    auto parsedMySQLVersion = parse(mysqlVersion.substr(offset));
    auto parsedMinVersion = parse(minVersion);

    return std::lexicographical_compare(parsedMySQLVersion.begin(), parsedMySQLVersion.end(),
                                        parsedMinVersion.begin(), parsedMinVersion.end());
}

template <class T>
uint32 DatabaseWorkerPool<T>::OpenConnections(InternalIndex type, uint8 numConnections)
{
    for (uint8 i = 0; i < numConnections; ++i)
    {
        // Create the connection
        auto connection = [&]
        {
            switch (type)
            {
            case IDX_ASYNC:
                return std::make_unique<T>(_queue.get(), *_connectionInfo);
            case IDX_SYNCH:
                return std::make_unique<T>(*_connectionInfo);
            default:
                ABORT();
            }
        }();

        if (uint32 error = connection->Open())
        {
            // Failed to open a connection or invalid version, abort and cleanup
            _queue->Cancel();
            _connections[type].clear();
            return error;
        }
        else if (DatabaseIncompatibleVersion(connection->GetServerInfo()))
        {
            LOG_ERROR("sql.driver", "AzerothCore does not support MySQL versions below 8.0\n\nFound server version: {}. Server compiled with: {}.",
                connection->GetServerInfo(), MYSQL_VERSION_ID);
            return 1;
        }
        else
        {
            _connections[type].push_back(std::move(connection));
        }
    }

    // Everything is fine
    return 0;
}

template <class T>
unsigned long DatabaseWorkerPool<T>::EscapeString(char* to, char const* from, unsigned long length)
{
    if (!to || !from || !length)
        return 0;

    return _connections[IDX_SYNCH].front()->EscapeString(to, from, length);
}

template <class T>
void DatabaseWorkerPool<T>::Enqueue(SQLOperation* op,bool keepAliveOnly)
{
    if constexpr (std::is_same_v<T,CharacterDatabaseConnection>)
    {
        std::lock_guard<std::mutex> gate(_characterSubmissionGate);
        if (!keepAliveOnly) _repairReleasePublication.Record();
        op->TrackOutstanding(_characterOutstanding);
        _queue->Push(op);
    }
    else
        _queue->Push(op);
}

template <class T>
std::size_t DatabaseWorkerPool<T>::QueueSize() const
{
    return _queue->Size();
}

template <class T>
T* DatabaseWorkerPool<T>::GetFreeConnection()
{
#ifdef ACORE_DEBUG
    if (_warnSyncQueries)
    {
        std::ostringstream ss;
        ss << boost::stacktrace::stacktrace();
        LOG_WARN("sql.performances", "Sync query at:\n{}", ss.str());
    }
#endif

    uint8 i = 0;
    auto const num_cons = _connections[IDX_SYNCH].size();
    T* connection = nullptr;

    //! Block forever until a connection is free
    for (;;)
    {
        connection = _connections[IDX_SYNCH][++i % num_cons].get();
        //! Must be matched with t->Unlock() or you will get deadlocks
        if (connection->LockIfReady())
            break;
    }

    return connection;
}

template <class T>
std::string_view DatabaseWorkerPool<T>::GetDatabaseName() const
{
    return std::string_view{ _connectionInfo->database };
}

template <class T>
void DatabaseWorkerPool<T>::Execute(std::string_view sql)
{
    if (sql.empty())
        return;

    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        auto task = std::make_unique<BasicStatementTask>(sql);
        if (PublishCharacterWrite(task.get(), {ClassifyCharacterRawSql(sql)}, {}, "Execute(raw)"))
            task.release();
        return;
    }
    BasicStatementTask* task = new BasicStatementTask(sql);
    Enqueue(task);
}

template <class T>
void DatabaseWorkerPool<T>::Execute(PreparedStatement<T>* stmt)
{
    ExecuteCharacterWrite(stmt, {});
}

template <class T>
void DatabaseWorkerPool<T>::ExecuteCharacterWrite(PreparedStatement<T>* stmt, std::vector<CharacterWriteToken> const& tokens)
{
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
    {
        auto element = ClassifyCharacterStatement(stmt);
        auto task = std::make_unique<PreparedStatementTask>(stmt);
        if (PublishCharacterWrite(task.get(), {element}, tokens, "Execute(prepared)"))
            task.release();
        return; // a refused task deletes its statement
    }
    (void)tokens;
    PreparedStatementTask* task = new PreparedStatementTask(stmt);
    Enqueue(task);
}

template <class T>
void DatabaseWorkerPool<T>::DirectExecute(std::string_view sql)
{
    if (sql.empty())
        return;

    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        if (!AdmitDirectCharacterWrite({ClassifyCharacterRawSql(sql)}, {}, "DirectExecute(raw)"))
            return;
    T* connection = GetFreeConnection();
    connection->Execute(sql);
    connection->Unlock();
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        FinishDirectCharacterWrite();
}

template <class T>
void DatabaseWorkerPool<T>::DirectExecute(PreparedStatement<T>* stmt)
{
    DirectExecuteCharacterWrite(stmt, {});
}

template <class T>
void DatabaseWorkerPool<T>::DirectExecuteCharacterWrite(PreparedStatement<T>* stmt, std::vector<CharacterWriteToken> const& tokens)
{
    (void)tokens;
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        if (!AdmitDirectCharacterWrite({ClassifyCharacterStatement(stmt)}, tokens, "DirectExecute(prepared)"))
        {
            delete stmt;
            return;
        }
    T* connection = GetFreeConnection();
    connection->Execute(stmt);
    connection->Unlock();
    if constexpr (std::is_same_v<T, CharacterDatabaseConnection>)
        FinishDirectCharacterWrite();

    //! Delete proxy-class. Not needed anymore
    delete stmt;
}

template <class T>
void DatabaseWorkerPool<T>::ExecuteOrAppend(SQLTransaction<T>& trans, std::string_view sql)
{
    if (!trans)
        Execute(sql);
    else
        trans->Append(sql);
}

template <class T>
void DatabaseWorkerPool<T>::ExecuteOrAppend(SQLTransaction<T>& trans, PreparedStatement<T>* stmt)
{
    if (!trans)
        Execute(stmt);
    else
        trans->Append(stmt);
}

template class AC_DATABASE_API DatabaseWorkerPool<LoginDatabaseConnection>;
template class AC_DATABASE_API DatabaseWorkerPool<WorldDatabaseConnection>;
template class AC_DATABASE_API DatabaseWorkerPool<CharacterDatabaseConnection>;
