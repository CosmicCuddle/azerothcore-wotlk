#pragma once

#include "PB59CompleteReadbackResult.h"
#include <mysql.h>
#include <limits>
#include <memory>
#include <new>
#include <string_view>

namespace PB59::Recovery::ReadbackWire
{
// Only for a freshly executed, single-result, binary-projected text-protocol
// SELECT, buffered using mysql_store_result on the exclusively owned connection.
// The caller owns both handles, must establish that relationship and must free
// the result even on refusal. No retry, seek, query, reconnect or transaction.
// C API row lengths define the accessible byte extent under its contract;
// there is no separate application-owned bound as with prepared fetch buffers.
// The SQL producer must bound the server result BEFORE mysql_store_result.
// This is not receipt, snapshot or custody authentication.
inline bool BinaryProjection(MYSQL_FIELD const& field) noexcept
{
    if (field.charsetnr != 63) // binary character set, not a text collation
        return false;
    switch (field.type)
    {
        case MYSQL_TYPE_STRING:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_TINY_BLOB:
        case MYSQL_TYPE_BLOB:
        case MYSQL_TYPE_MEDIUM_BLOB:
        case MYSQL_TYPE_LONG_BLOB:
            return true;
        default:
            return false;
    }
}

template<std::size_t N>
[[nodiscard]] std::unique_ptr<CompleteReadbackResult<N>> CaptureBufferedResult(
    MYSQL* connection, MYSQL_RES* result, std::array<std::string_view, N> const& columns,
    std::array<std::size_t, N> const& limits, std::size_t rowLimit) noexcept
{
    if (!connection || !result || !rowLimit || mysql_errno(connection) ||
        mysql_warning_count(connection) || mysql_more_results(connection) ||
        mysql_field_count(connection) != N || mysql_num_fields(result) != N)
        return {};
    auto count = mysql_num_rows(result);
    if (count > rowLimit || count > std::numeric_limits<std::size_t>::max())
        return {};
    auto fields = mysql_fetch_fields(result);
    if (!fields)
        return {};
    for (std::size_t i = 0; i < N; ++i)
        if (!fields[i].name || columns[i].empty() || fields[i].name_length != columns[i].size() ||
            std::string_view(fields[i].name, fields[i].name_length) != columns[i] || !BinaryProjection(fields[i]))
            return {};

    // Retain the actual completed capture instead of replaying copied rows.
    auto capture = std::unique_ptr<CompleteReadbackResult<N>>(
        new (std::nothrow) CompleteReadbackResult<N>(static_cast<std::size_t>(count), rowLimit, limits));
    if (!capture)
        return {};
    while (auto row = mysql_fetch_row(result))
    {
        if (mysql_errno(connection))
            return {};
        auto lengths = mysql_fetch_lengths(result);
        if (!lengths)
            return {};
        std::array<FetchedCell, N> cells{};
        for (std::size_t i = 0; i < N; ++i)
        {
            if (lengths[i] > limits[i] || (!row[i] && lengths[i] != 0))
                return {};
            auto length = static_cast<std::size_t>(lengths[i]);
            cells[i] = {row[i] ? std::span<char const>(row[i], length) : std::span<char const>{},
                length, !row[i], false};
        }
        if (!capture->Observe(FetchStatus::Row, cells))
            return {};
    }
    if (mysql_errno(connection) || mysql_warning_count(connection) || mysql_more_results(connection) ||
        !capture->Observe(FetchStatus::End))
        return {};
    return capture;
}

// Preserve the existing owned-row API. Both consumers use the same fetch,
// validation and end-of-stream path; allocation failure refuses safely.
template<std::size_t N>
[[nodiscard]] std::optional<typename CompleteReadbackResult<N>::Rows> ReadBufferedResult(
    MYSQL* connection, MYSQL_RES* result, std::array<std::string_view, N> const& columns,
    std::array<std::size_t, N> const& limits, std::size_t rowLimit) noexcept
{
    auto capture = CaptureBufferedResult(connection, result, columns, limits, rowLimit);
    return capture ? capture->Take() : std::nullopt;
}
}
