/*
 * CosmicCuddle — CSA-CLA-001 per-character write fence for protected
 * offline purchases. Process-local, character database pool only.
 *
 * What this provides:
 *  - A preparation/ownership epoch per character GUID. BeginProtection()
 *    advances the epoch BEFORE any purchase step, so every producer that
 *    prepared protected state earlier (its token or no token) is refused
 *    when it publishes later, including after successor admission.
 *  - Explicit authorised purchase steps (Reserve, SettleDebit, Cancel)
 *    under the same GUID and operation key. There is no generic bypass.
 *  - Refusal of classified protected writes and of unclassified raw
 *    writes while any purchase protection is unresolved.
 *
 * What this does NOT provide (see the CSA-CLA-001 handover):
 *  - Proof about writers outside this process (other worldservers, web or
 *    GM tools, direct SQL, cron jobs). These are deployment preconditions.
 *  - Attribution of raw SQL to a character. Raw character writes are
 *    refused while a protection is unresolved and reported as uncovered
 *    afterwards. Diagnostics are not an attestation.
 *  - Durable state. A restart discards this registry; durable uncertainty
 *    remains in the purchase journal and blocks login there.
 *
 * The class holds no SQL, Player or session pointers and never waits.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace Acore::CharacterWriteOrdering::Fence
{
    using Guid = std::uint32_t;
    using OperationId = std::uint64_t;
    using Epoch = std::uint64_t;

    // Bound to a transaction by the producer that read the character's
    // state. Epoch 0 means "issued while the GUID was never managed".
    struct Token
    {
        Guid guid{0};
        Epoch epoch{0};
    };

    // ---- Statement classification --------------------------------------
    // Version of the reviewed protected-statement set (DatabaseWorkerPool.cpp).
    inline constexpr std::uint32_t ProtectedStatementSetVersion = 1;
    inline constexpr std::int16_t LastParameter = -1;

    struct ProtectedStatement
    {
        std::uint32_t index;
        std::int16_t guidParameter; // zero-based, or LastParameter
    };

    enum class ElementKind : std::uint8_t
    {
        Unprotected, // prepared statement outside the reviewed protected set
        Keyed,       // protected statement with a valid character GUID
        Raw,         // ad hoc SQL text; never attributed to a character
        Malformed    // protected statement without a usable GUID
    };

    struct Element
    {
        ElementKind kind{ElementKind::Malformed};
        Guid guid{0};
    };

    // Parameters are pre-converted by the caller: integral non-negative
    // values only, anything else std::nullopt.
    inline Element ClassifyPrepared(std::vector<ProtectedStatement> const& table, std::uint32_t index,
        std::vector<std::optional<std::uint64_t>> const& parameters)
    {
        auto it = std::find_if(table.begin(), table.end(),
            [index](ProtectedStatement const& s) { return s.index == index; });
        if (it == table.end())
            return {ElementKind::Unprotected, 0};
        if (parameters.empty())
            return {ElementKind::Malformed, 0};
        std::size_t position = it->guidParameter == LastParameter ? parameters.size() - 1 :
            static_cast<std::size_t>(it->guidParameter);
        if (it->guidParameter < LastParameter || position >= parameters.size())
            return {ElementKind::Malformed, 0};
        auto const& value = parameters[position];
        if (!value || !*value || *value > std::numeric_limits<Guid>::max())
            return {ElementKind::Malformed, 0};
        return {ElementKind::Keyed, static_cast<Guid>(*value)};
    }

    // ---- Registry ------------------------------------------------------
    enum class Phase : std::uint8_t { Protected, AwaitingSuccessor, Open, Quarantined };
    enum class QuarantineReason : std::uint8_t { None, UncertainStep, RefusedWrite };
    enum class Step : std::uint8_t { Reserve, SettleDebit, Cancel };
    enum class StepOutcome : std::uint8_t { VerifiedCommit, PreconditionRejected, Uncertain };

    enum class BeginResult : std::uint8_t { Protected, Invalid, AlreadyProtected, Quarantined, Exhausted };
    enum class EndResult : std::uint8_t
    {
        AwaitingSuccessor,     // ended; next writer needs a fresh token
        NotProtected,
        WrongOperation,
        Quarantined,
        ReservationUnresolved  // committed reservation has no verified settle/cancel
    };
    enum class AcquireResult : std::uint8_t
    {
        Unmanaged,          // never protected in this process; legacy token
        SuccessorAdmitted,  // AwaitingSuccessor -> Open at a new epoch
        Open,
        Protected,
        Quarantined,
        Invalid
    };

    struct Acquire
    {
        AcquireResult result{AcquireResult::Invalid};
        Token token{};
        [[nodiscard]] bool Allowed() const
        {
            return result == AcquireResult::Unmanaged || result == AcquireResult::SuccessorAdmitted ||
                result == AcquireResult::Open;
        }
    };

    struct Publication
    {
        bool allowed{true};
        std::size_t refusedKeyed{0};
        std::size_t refusedRaw{0};
        std::size_t malformed{0};
    };

    struct Diagnostics
    {
        std::size_t protectedGuids{0}, awaitingSuccessor{0}, openManaged{0}, quarantined{0};
        std::uint64_t refusedKeyedWrites{0}, refusedRawWrites{0}, refusedMalformedWrites{0};
        std::uint64_t rawWritesWhileManaged{0}; // allowed, unattributed: uncovered
        std::uint64_t uncertainSteps{0};
        std::uint32_t protectedStatementSetVersion{ProtectedStatementSetVersion};
    };

    class Registry
    {
    public:
        BeginResult BeginProtection(Guid guid, OperationId operation)
        {
            if (!guid || !operation)
                return BeginResult::Invalid;
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            Epoch previous = 0;
            if (it != _entries.end())
            {
                if (it->second.phase == Phase::Quarantined)
                    return BeginResult::Quarantined;
                if (it->second.phase != Phase::Open)
                    return BeginResult::AlreadyProtected;
                previous = it->second.epoch;
            }
            if (previous >= std::numeric_limits<Epoch>::max() - 2)
                return BeginResult::Exhausted;
            _entries[guid] = Entry{Phase::Protected, operation, previous + 1};
            return BeginResult::Protected;
        }

        [[nodiscard]] bool AuthorizesStep(Guid guid, OperationId operation, Step step) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (!guid || !operation || it == _entries.end())
                return false;
            auto const& e = it->second;
            if (e.phase != Phase::Protected || e.operation != operation || e.terminalCommitted)
                return false;
            return step == Step::Reserve ? !e.reserveCommitted : e.reserveCommitted;
        }

        // Called only while the caller still excludes all publication, so
        // the recorded outcome is visible before any later writer.
        void RecordStep(Guid guid, OperationId operation, Step step, StepOutcome outcome)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end() || it->second.operation != operation ||
                it->second.phase != Phase::Protected)
                return;
            auto& e = it->second;
            if (outcome == StepOutcome::Uncertain)
            {
                // Do not assume a reservation row exists or not.
                e.phase = Phase::Quarantined;
                e.reason = QuarantineReason::UncertainStep;
                ++_diagnostics.uncertainSteps;
                return;
            }
            if (outcome != StepOutcome::VerifiedCommit)
                return;
            if (step == Step::Reserve)
                e.reserveCommitted = true;
            else
                e.terminalCommitted = true;
        }

        EndResult EndProtection(Guid guid, OperationId operation)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end())
                return EndResult::NotProtected;
            auto& e = it->second;
            if (e.phase == Phase::Quarantined)
                return EndResult::Quarantined;
            if (e.phase != Phase::Protected)
                return EndResult::NotProtected;
            if (e.operation != operation)
                return EndResult::WrongOperation;
            if (e.reserveCommitted && !e.terminalCommitted)
                return EndResult::ReservationUnresolved;
            e.phase = Phase::AwaitingSuccessor;
            ++e.epoch;
            return EndResult::AwaitingSuccessor;
        }

        // The successor's load path calls this before reading state; the
        // returned token must be bound to every protected write it makes.
        Acquire AcquireToken(Guid guid)
        {
            if (!guid)
                return {AcquireResult::Invalid, {}};
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end())
                return {AcquireResult::Unmanaged, {guid, 0}};
            auto& e = it->second;
            switch (e.phase)
            {
                case Phase::Protected:
                    return {AcquireResult::Protected, {}};
                case Phase::Quarantined:
                    return {AcquireResult::Quarantined, {}};
                case Phase::AwaitingSuccessor:
                    e.phase = Phase::Open;
                    ++e.epoch;
                    return {AcquireResult::SuccessorAdmitted, {guid, e.epoch}};
                case Phase::Open:
                    return {AcquireResult::Open, {guid, e.epoch}};
            }
            return {AcquireResult::Invalid, {}};
        }

        [[nodiscard]] bool BlocksAdmission(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            return it != _entries.end() && it->second.phase != Phase::Open;
        }

        [[nodiscard]] bool IsQuarantined(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            return it != _entries.end() && it->second.phase == Phase::Quarantined;
        }

        // Raw SQL cannot be attributed, so it is refused while any purchase
        // is unresolved or any DB outcome is uncertain.
        [[nodiscard]] bool RawBarrierActive() const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            return RawBarrierLocked();
        }

        // Decide one publication atomically. On refusal nothing of the
        // operation may be published; keyed refusals quarantine the GUID
        // because that character's write was lost and needs reconciliation.
        Publication CheckPublication(std::vector<Element> const& elements, std::vector<Token> const& tokens)
        {
            Publication result;
            std::lock_guard<std::mutex> lock(_mutex);
            bool const rawBarrier = RawBarrierLocked();
            std::size_t raw = 0;
            std::vector<Guid> refusedGuids;
            for (auto const& element : elements)
            {
                switch (element.kind)
                {
                    case ElementKind::Unprotected:
                        break;
                    case ElementKind::Malformed:
                        ++result.malformed;
                        break;
                    case ElementKind::Raw:
                        if (rawBarrier)
                            ++result.refusedRaw;
                        else
                            ++raw;
                        break;
                    case ElementKind::Keyed:
                    {
                        auto it = _entries.find(element.guid);
                        if (it == _entries.end())
                            break;
                        auto const& e = it->second;
                        bool fresh = e.phase == Phase::Open &&
                            std::any_of(tokens.begin(), tokens.end(), [&](Token const& t)
                                { return t.guid == element.guid && t.epoch == e.epoch; });
                        if (!fresh)
                        {
                            ++result.refusedKeyed;
                            refusedGuids.push_back(element.guid);
                        }
                        break;
                    }
                }
            }
            result.allowed = !result.refusedKeyed && !result.refusedRaw && !result.malformed;
            if (!result.allowed)
            {
                for (Guid guid : refusedGuids)
                {
                    auto& e = _entries[guid];
                    if (e.phase != Phase::Quarantined)
                    {
                        e.phase = Phase::Quarantined;
                        e.reason = QuarantineReason::RefusedWrite;
                    }
                }
                _diagnostics.refusedKeyedWrites += result.refusedKeyed;
                _diagnostics.refusedRawWrites += result.refusedRaw;
                _diagnostics.refusedMalformedWrites += result.malformed;
            }
            else if (raw && !_entries.empty())
                _diagnostics.rawWritesWhileManaged += raw;
            return result;
        }

        [[nodiscard]] Diagnostics Describe() const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            Diagnostics d = _diagnostics;
            for (auto const& [guid, e] : _entries)
            {
                (void)guid;
                switch (e.phase)
                {
                    case Phase::Protected: ++d.protectedGuids; break;
                    case Phase::AwaitingSuccessor: ++d.awaitingSuccessor; break;
                    case Phase::Open: ++d.openManaged; break;
                    case Phase::Quarantined: ++d.quarantined; break;
                }
            }
            return d;
        }

    private:
        struct Entry
        {
            Phase phase{Phase::Open};
            OperationId operation{0};
            Epoch epoch{0};
            bool reserveCommitted{false};
            bool terminalCommitted{false};
            QuarantineReason reason{QuarantineReason::None};
        };

        [[nodiscard]] bool RawBarrierLocked() const
        {
            return std::any_of(_entries.begin(), _entries.end(), [](auto const& kv)
            {
                auto const& e = kv.second;
                return e.phase == Phase::Protected || e.phase == Phase::AwaitingSuccessor ||
                    (e.phase == Phase::Quarantined && e.reason == QuarantineReason::UncertainStep);
            });
        }

        mutable std::mutex _mutex;
        std::map<Guid, Entry> _entries;
        Diagnostics _diagnostics;
    };
}
