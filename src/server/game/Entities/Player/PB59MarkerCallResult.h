#pragma once

#include <cstdint>

namespace PB59::Custody
{
// Normalized observations from a single prepared CALL. Unknown observations
// default to refusal. This is not a permit, a commit receipt or a session check.
struct MarkerCallResult
{
    bool expectedScalarMetadata = false;
    bool fetchedNonNullWithoutTruncation = false;
    std::uint64_t changedRows = 0;
    bool secondFetchNoData = false;
    bool nextResultIsStatus = false;
    bool terminalStatusClean = false;
    bool noMoreResults = false;

    [[nodiscard]] constexpr bool ValidShape() const noexcept
    {
        return expectedScalarMetadata && fetchedNonNullWithoutTruncation && changedRows == 1 &&
            secondFetchNoData && nextResultIsStatus && terminalStatusClean && noMoreResults;
    }
};
}
