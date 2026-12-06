#pragma once

#include "PB59DurableRecoveryStatus.h"
#include "PB59SignedTerminalRecovery.h"

namespace PB59::Custody::RecoveryProof
{
struct MySqlCustodyObserverSettings;

struct RecoveryStatusCaller
{
    ClearanceDigest principal, session;

    bool operator==(RecoveryStatusCaller const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return RestartGrantDetail::Nonzero(principal) && RestartGrantDetail::Nonzero(session);
    }
};

struct RecoveryStatusReadGrant
{
    RecoveryStatusCaller caller;
    GatewayRequest request;
    ClearanceDigest revision;
    std::uint64_t validFrom, validUntil;

    bool operator==(RecoveryStatusReadGrant const&) const = default;
};

// The trusted source authenticates the transport session and reads the
// current grant from independent authority storage. A revoked grant is
// absent. Replacement grants have distinct revisions. Retained bundles
// are read using the exact grant; the status reader verifies their
// signatures and the durable spend independently.
template<class Records>
concept RecoveryStatusRecordSource = requires(Records& records, RecoveryStatusCaller const& caller,
    GatewayRequest const& request, StartupFence const& fence, RecoveryStatusReadGrant const& grant,
    MySqlCustodyObserverSettings const& settings)
{
    { records.CurrentStatusCaller() } noexcept -> std::same_as<std::optional<RecoveryStatusCaller>>;
    { records.CurrentStatusFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { records.StatusTime() } noexcept -> std::same_as<std::uint64_t>;
    { records.ReadCurrentStatusGrant(caller, request, fence) }
        noexcept -> std::same_as<std::optional<RecoveryStatusReadGrant>>;
    { records.ReadSignedStatusEvidence(grant, fence) } -> std::same_as<std::optional<SignedStatusEvidence>>;
    { records.CheckReadOnlyGrantAndSchema(settings) } noexcept -> std::same_as<GrantIsolation>;
};

template<class Records>
concept TerminalStatusRecordSource = requires(Records& records, RecoveryStatusReadGrant const& grant,
    StartupFence const& fence)
{
    { records.ReadSignedTerminalEvidence(grant, fence) } -> std::same_as<std::optional<SignedTerminalRecoveryEvidence>>;
};

template<RecoveryStatusRecordSource Records>
class CallerBoundRecoveryStatusProvider final
{
public:
    explicit CallerBoundRecoveryStatusProvider(Records& records) noexcept
        : _records(records), _caller(records.CurrentStatusCaller()), _fence(records.CurrentStatusFence()) {}

    [[nodiscard]] std::optional<StartupFence> CurrentStatusFence() noexcept { return _records.CurrentStatusFence(); }
    [[nodiscard]] std::uint64_t StatusTime() noexcept { return _records.StatusTime(); }

    [[nodiscard]] GrantIsolation CheckReadOnlyGrantAndSchema(MySqlCustodyObserverSettings const& settings) noexcept
    {
        if (!_grant || !_fence || !AuthorizeRecoveryStatus(_grant->request, *_fence))
            return GrantIsolation::Unverified;
        auto const isolation = _records.CheckReadOnlyGrantAndSchema(settings);
        return AuthorizeRecoveryStatus(_grant->request, *_fence) ? isolation : GrantIsolation::Unverified;
    }

    [[nodiscard]] bool AuthorizeRecoveryStatus(GatewayRequest const& request, StartupFence const& fence) noexcept
    {
        if (_refused)
            return false;
        auto grant = ReadCurrentGrant(request, fence);
        if (!grant || (_grant && _grant != grant))
        {
            _refused = true;
            return false;
        }
        _grant = grant;
        return true;
    }

    [[nodiscard]] std::optional<SignedStatusEvidence> ReadRetainedRecoveryStatus(GatewayRequest const& request,
        StartupFence const& fence)
    {
        if (!AuthorizeRecoveryStatus(request, fence))
            return std::nullopt;
        auto evidence = _records.ReadSignedStatusEvidence(*_grant, fence);
        if (!AuthorizeRecoveryStatus(request, fence) || !evidence)
        {
            _refused = true;
            return std::nullopt;
        }
        bool const matches = std::visit([&](auto const& bundle)
        {
            return StatusEvidenceDetail::MatchesRequest(request, bundle.proof.spent.binding) &&
                bundle.proof.spent.lease.timeline == fence.timeline;
        }, *evidence);
        if (!matches)
        {
            _refused = true;
            return std::nullopt;
        }
        return evidence;
    }

    [[nodiscard]] std::optional<SignedTerminalRecoveryEvidence> ReadRetainedTerminalEvidence(
        GatewayRequest const& request, StartupFence const& fence) requires TerminalStatusRecordSource<Records>
    {
        if (!AuthorizeRecoveryStatus(request, fence))
            return std::nullopt;
        auto evidence = _records.ReadSignedTerminalEvidence(*_grant, fence);
        if (!AuthorizeRecoveryStatus(request, fence) || !evidence)
        {
            _refused = true;
            return std::nullopt;
        }
        return evidence;
    }

private:
    [[nodiscard]] bool CallerAndFenceCurrent(StartupFence const& fence) noexcept
    {
        return _caller && _caller->Valid() && _fence == fence && fence.token &&
            RestartGrantDetail::Nonzero(fence.timeline) && CurrentStatusFence() == fence &&
            _records.CurrentStatusCaller() == _caller;
    }

    [[nodiscard]] std::optional<RecoveryStatusReadGrant> ReadCurrentGrant(GatewayRequest const& request,
        StartupFence const& fence) noexcept
    {
        if (!request.target.Valid() || request.target.scope != fence.scope ||
            request.purpose < Purpose::RecordRestartMarker || request.purpose > Purpose::ClearRecovered ||
            !RestartGrantDetail::Nonzero(request.approval) || !CallerAndFenceCurrent(fence))
            return std::nullopt;
        auto grant = _records.ReadCurrentStatusGrant(*_caller, request, fence);
        auto const now = _records.StatusTime();
        if (!grant || grant->caller != *_caller || grant->request != request ||
            !RestartGrantDetail::Nonzero(grant->revision) || !grant->validFrom ||
            now < grant->validFrom || now >= grant->validUntil || !CallerAndFenceCurrent(fence))
            return std::nullopt;
        return grant;
    }

    Records& _records;
    std::optional<RecoveryStatusCaller> const _caller;
    std::optional<StartupFence> const _fence;
    std::optional<RecoveryStatusReadGrant> _grant;
    bool _refused = false;
};
}
