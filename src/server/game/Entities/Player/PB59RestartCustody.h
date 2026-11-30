#pragma once

#include "EquipmentCaptureState.h"
#include "PB59CharacterSaveEvidence.h"
#include "PB59RecoveryEvidence.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>

namespace PB59::Recovery
{
// Value contract for a future reviewed storage adapter. These IDs do not authenticate a store.
struct RestartStoreScope
{
    std::uint64_t installation = 0;
    std::uint32_t realm = 0;

    bool operator==(RestartStoreScope const&) const = default;
    [[nodiscard]] constexpr bool Valid() const noexcept { return installation && realm; }
};

struct RestartAttempt
{
    std::uint64_t generation = 0;
    std::uint64_t ordinal = 0;

    bool operator==(RestartAttempt const&) const = default;
    [[nodiscard]] constexpr bool Valid() const noexcept { return generation && ordinal; }
};

struct RestartCustodyMarker
{
    static constexpr std::uint32_t Version = 1;
    static constexpr std::size_t Capacity = 256;
    using Ticket = CharacterSaveEvidence<Capacity>::Ticket;

    std::uint32_t format = 0;
    RestartStoreScope scope;
    RestartAttempt attempt;
    Operation operation;
    Stamp stamp;
    Ticket receipt;
    std::uint32_t itemCount = 0;
    std::array<std::uint64_t, SaveEvidence::Limit> items{};

    bool operator==(RestartCustodyMarker const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        auto const& id = receipt.identity;
        if (format != Version || !scope.Valid() || !attempt.Valid() || !operation.Valid() ||
            !stamp.session || !stamp.revision || receipt.slot >= Capacity || !receipt.serial || !id.sequence ||
            id.guid != operation.owner || id.player != operation.ownerIncarnation ||
            id.session != operation.sessionIncarnation || !itemCount || itemCount > items.size())
            return false;

        for (std::size_t i = 0; i < itemCount; ++i)
            if (!items[i] || std::find(items.begin(), items.begin() + i, items[i]) != items.begin() + i)
                return false;
        return std::ranges::all_of(std::span(items).subspan(itemCount), [](std::uint64_t item) { return item == 0; });
    }
};

enum class RestartMarkerStatus { Unavailable, Refused, Ambiguous, InsertedDurably, AlreadyPresent };
enum class PrewriteCustodyAssessment { HoldUnconfirmed, HoldExisting, HoldInvalid, HoldConsumed, NewMarkerForReview };

// One observation per live attempt. The caller must still prove that the
// acknowledgement came from durable storage and bind it to the native task.
class RestartPrewriteAttempt final
{
public:
    explicit RestartPrewriteAttempt(RestartCustodyMarker const& expected) noexcept : _expected(expected) {}
    RestartPrewriteAttempt(RestartPrewriteAttempt const&) = delete;
    RestartPrewriteAttempt& operator=(RestartPrewriteAttempt const&) = delete;

    [[nodiscard]] PrewriteCustodyAssessment Observe(RestartMarkerStatus status,
        RestartCustodyMarker const* observed = nullptr) noexcept
    {
        using Assessment = PrewriteCustodyAssessment;
        if (_consumed.exchange(true))
            return Assessment::HoldConsumed;
        if (!_expected.Valid())
            return Assessment::HoldInvalid;
        switch (status)
        {
            case RestartMarkerStatus::Unavailable:
            case RestartMarkerStatus::Refused:
            case RestartMarkerStatus::Ambiguous:
                return Assessment::HoldUnconfirmed;
            case RestartMarkerStatus::AlreadyPresent:
            case RestartMarkerStatus::InsertedDurably:
                if (!observed || *observed != _expected)
                    return Assessment::HoldInvalid;
                return status == RestartMarkerStatus::AlreadyPresent
                    ? Assessment::HoldExisting : Assessment::NewMarkerForReview;
        }
        return Assessment::HoldInvalid;
    }

private:
    RestartCustodyMarker const _expected;
    std::atomic<bool> _consumed{false};
};

enum class RestartScanStatus { Unavailable, Incomplete, Complete };
enum class RestartCustodyAssessment { HoldUnconfirmed, HoldInvalid, HoldUnresolved, EmptyForReview };

// An exact, complete empty scan is evidence for review. No result authorizes
// startup, a write, clearance, or a change to the existing logout/login paths.
[[nodiscard]] inline RestartCustodyAssessment AssessRestartCustody(RestartStoreScope expectedScope,
    RestartScanStatus status, std::uint32_t format, RestartStoreScope observedScope,
    std::span<RestartCustodyMarker const> markers) noexcept
{
    using Assessment = RestartCustodyAssessment;
    if (status != RestartScanStatus::Complete)
        return Assessment::HoldUnconfirmed;
    if (format != RestartCustodyMarker::Version || !expectedScope.Valid() || observedScope != expectedScope ||
        markers.size() > RestartCustodyMarker::Capacity)
        return Assessment::HoldInvalid;
    for (std::size_t i = 0; i < markers.size(); ++i)
    {
        auto const& marker = markers[i];
        if (!marker.Valid() || marker.scope != expectedScope)
            return Assessment::HoldInvalid;
        for (auto const& other : markers.first(i))
            if (other.attempt == marker.attempt || other.operation.owner == marker.operation.owner)
                return Assessment::HoldInvalid;
    }
    return markers.empty() ? Assessment::EmptyForReview : Assessment::HoldUnresolved;
}
}
