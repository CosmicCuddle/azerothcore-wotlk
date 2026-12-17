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

#ifndef _SQLOPERATION_H
#define _SQLOPERATION_H

#include "DatabaseEnvFwd.h"
#include "Define.h"
#include <atomic>
#include <memory>
#include <variant>

//- Type specifier of our element data
enum SQLElementDataType
{
    SQL_ELEMENT_RAW,
    SQL_ELEMENT_PREPARED
};

//- The element
struct SQLElementData
{
    std::variant<PreparedStatementBase*, std::string> element;
    SQLElementDataType type;
};

class MySQLConnection;

class AC_DATABASE_API SQLOperation
{
public:
    SQLOperation() = default;
    virtual ~SQLOperation()
    {
        // Runs after the derived task is destroyed, including queue
        // cancellation. Counts queued AND executing operations.
        if (_outstanding)
            _outstanding->fetch_sub(1);
    }

    // Set exactly once, before publication to the character worker queue.
    // Other pools leave it empty; no change to their scheduling.
    void TrackOutstanding(std::shared_ptr<std::atomic<std::size_t>> const& counter)
    {
        if (_outstanding || !counter)
            return;
        _outstanding=counter;
        _outstanding->fetch_add(1);
    }

    virtual int call()
    {
        Execute();
        return 0;
    }

    virtual bool Execute() = 0;
    virtual void SetConnection(MySQLConnection* con) { m_conn = con; }

    MySQLConnection* m_conn{nullptr};

private:
    std::shared_ptr<std::atomic<std::size_t>> _outstanding;
    SQLOperation(SQLOperation const& right) = delete;
    SQLOperation& operator=(SQLOperation const& right) = delete;
};

//- Keeps an idle asynchronous connection alive
class PingOperation : public SQLOperation
{
    bool Execute() override;
};

#endif
