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

#ifndef _QUERYHOLDER_H
#define _QUERYHOLDER_H

#include "SQLOperation.h"
#include <vector>

// A complete buffer is not an ordered or transactionally consistent
// snapshot. Legacy query retries and connection recovery remain unchanged.
enum class QueryHolderBufferStatus : uint8 { NotChecked, Complete, Failed };
enum class QueryHolderMode : uint8 { Legacy, Checked, ReadOnlySnapshot };

class AC_DATABASE_API SQLQueryHolderBase
{
friend class SQLQueryHolderTask;
friend class SQLQueryHolderCallback;
friend class MySQLConnection;

public:
    SQLQueryHolderBase() = default;
    virtual ~SQLQueryHolderBase();
    void SetSize(std::size_t size);
    [[nodiscard]] QueryHolderBufferStatus GetBufferStatus() const { return m_bufferStatus; }
    [[nodiscard]] bool HasCompletedReadOnlySnapshot() const { return m_readOnlySnapshot; }
    PreparedQueryResult GetPreparedResult(std::size_t index) const;
    // Read-only view of the queued statements (CSA-CLA-001 holder
    // classification). Null for an unset index; ownership is unchanged.
    [[nodiscard]] std::size_t GetPreparedQueryCount() const { return m_queries.size(); }
    [[nodiscard]] PreparedStatementBase const* GetPreparedQuery(std::size_t index) const
    {
        return index < m_queries.size() ? m_queries[index].first : nullptr;
    }
    void SetPreparedResult(std::size_t index, PreparedResultSet* result);

protected:
    bool SetPreparedQueryImpl(std::size_t index, PreparedStatementBase* stmt);

private:
    std::vector<std::pair<PreparedStatementBase*, PreparedQueryResult>> m_queries;
    QueryHolderBufferStatus m_bufferStatus = QueryHolderBufferStatus::NotChecked;
    bool m_readOnlySnapshot = false;
};

template<typename T>
class SQLQueryHolder : public SQLQueryHolderBase
{
public:
    bool SetPreparedQuery(std::size_t index, PreparedStatement<T>* stmt)
    {
        return SetPreparedQueryImpl(index, stmt);
    }
};

class AC_DATABASE_API SQLQueryHolderTask : public SQLOperation
{
public:
    explicit SQLQueryHolderTask(std::shared_ptr<SQLQueryHolderBase> holder, QueryHolderMode mode = QueryHolderMode::Legacy)
        : m_holder(std::move(holder)), m_mode(mode) { }

    ~SQLQueryHolderTask();

    bool Execute() override;
    QueryResultHolderFuture GetFuture() { return m_result.get_future(); }

private:
    std::shared_ptr<SQLQueryHolderBase> m_holder;
    QueryResultHolderPromise m_result;
    QueryHolderMode const m_mode;
};

class AC_DATABASE_API SQLQueryHolderCallback
{
public:
    SQLQueryHolderCallback(std::shared_ptr<SQLQueryHolderBase>&& holder, QueryResultHolderFuture&& future,
        QueryHolderMode mode = QueryHolderMode::Legacy)
        : m_holder(std::move(holder)), m_future(std::move(future)), m_mode(mode) { }

    SQLQueryHolderCallback(SQLQueryHolderCallback&&) = default;
    SQLQueryHolderCallback& operator=(SQLQueryHolderCallback&&) = default;

    void AfterComplete(std::function<void(SQLQueryHolderBase const&)> callback) &
    {
        m_callback = std::move(callback);
    }

    bool InvokeIfReady();

    std::shared_ptr<SQLQueryHolderBase> m_holder;
    QueryResultHolderFuture m_future;
    std::function<void(SQLQueryHolderBase const&)> m_callback;

private:
    QueryHolderMode m_mode;
};

#endif
