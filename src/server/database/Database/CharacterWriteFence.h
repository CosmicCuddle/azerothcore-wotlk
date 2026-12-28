/*
 * CosmicCuddle — CSA-CLA-001 per-character write fence for protected
 * offline purchases. Process-local, character database pool only.
 *
 * What this provides:
 *  - A verified load lifecycle per character: AdmitLoad() issues a fresh
 *    epoch token only to a detached character (never a reacquisition);
 *    ReleaseLoad() retires it, so a token from an earlier login is stale
 *    after logout/relog.
 *  - A preparation/ownership epoch. BeginProtection() requires a detached
 *    character and advances the epoch BEFORE any purchase step, so every
 *    producer that prepared protected state earlier is refused when it
 *    publishes later, including after successor admission.
 *  - Explicit authorised purchase steps under the same GUID and operation
 *    key: Hold (durable, verified, no money) -> optional Reserve ->
 *    SettleDebit | Cancel. Settle and Cancel record their resolution and
 *    keep the hold row; only the successor's verified ReleaseHold deletes
 *    it, atomically with admission, and never while quarantined or
 *    uncertain. So every window in which a purchase could be unreconciled
 *    is covered by a durable row across a crash or restart, with no
 *    separate marker. There is no generic bypass.
 *  - Quarantine as a sticky overlay: it never weakens purchase protection.
 *    An unresolved hold stays unresolved whatever the quarantine reason.
 *  - Raw SQL is never refused (unrelated gameplay writes are not lost) and
 *    never attributed. A raw write published while a purchase is
 *    unresolved taints it: no further Hold/Reserve/SettleDebit (only
 *    Cancel). A raw write after a verified debit, before successor
 *    admission, quarantines the buyer for reconciliation.
 *
 * What this does NOT provide (see the CSA-CLA-001 handover):
 *  - Proof about writers outside this process (other worldservers, web or
 *    GM tools, direct SQL, cron jobs). These are deployment preconditions.
 *  - Protection against raw SQL published after successor admission. Raw
 *    writers are inventoried as uncovered and must be migrated or shown
 *    absent before sales are enabled. Diagnostics are not an attestation.
 *  - Durable state of its own. A restart discards this registry; the
 *    durable hold row blocks login until reconciled.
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
#include <string_view>
#include <vector>

namespace Acore::CharacterWriteOrdering::Fence
{
    using Guid = std::uint32_t;
    using OperationId = std::uint64_t;
    using Epoch = std::uint64_t;

    // Bound to a write by the producer that read the character's state.
    // Issued only by AdmitLoad(); epoch 0 is never a valid managed token.
    struct Token
    {
        Guid guid{0};
        Epoch epoch{0};
    };

    // ---- Statement classification --------------------------------------
    // Version of the reviewed protected-statement set (DatabaseWorkerPool.cpp).
    inline constexpr std::uint32_t ProtectedStatementSetVersion = 4;
    inline constexpr std::int16_t LastParameter = -1;

    struct ProtectedStatement
    {
        std::uint32_t index;
        std::int16_t guidParameter; // zero-based, or LastParameter
        // Optional quest parameter: protect only hidden IP marker writes.
        std::optional<std::size_t> markerQuestParameter{};
    };

    enum class ElementKind : std::uint8_t
    {
        Unprotected, // prepared statement outside the protected set, or plainly read-only raw text
        Keyed,       // protected statement with a valid character GUID
        Raw,         // raw SQL text that may write; never attributed to a character
        Malformed    // protected statement without a usable GUID
    };

    struct Element
    {
        ElementKind kind{ElementKind::Malformed};
        Guid guid{0};
        // Producer-captured at preparation, not inferred at publication.
        std::optional<Token> preparedToken{};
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
        if (it->markerQuestParameter)
        {
            auto const pos = *it->markerQuestParameter;
            if (pos >= parameters.size() || !parameters[pos] || !*parameters[pos] ||
                *parameters[pos] > std::numeric_limits<std::uint32_t>::max())
                return {ElementKind::Malformed, 0};
            if (*parameters[pos] < 66001 || *parameters[pos] > 66018)
                return {ElementKind::Unprotected, 0};
        }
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

    // Conservative read-only test for raw query text. Multi-statements are
    // disabled on this connector (client flags 0), so one statement is
    // executed. True only for a leading SELECT or SHOW after whitespace,
    // ordinary comments and opening parentheses. Executable comments
    // ("/*!...*/") and every other verb count as possible writes. Stored
    // functions called from a SELECT are not analysed (handover residual).
    inline bool IsPlainlyReadOnlySql(std::string_view sql)
    {
        std::size_t i = 0;
        auto const n = sql.size();
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
        while (i < n)
        {
            char c = sql[i];
            if (space(c) || c == '(')
                ++i;
            else if (c == '/' && i + 1 < n && sql[i + 1] == '*')
            {
                if (i + 2 < n && (sql[i + 2] == '!' || sql[i + 2] == '+'))
                    return false; // executed / hint comment: not analysed
                auto end = sql.find("*/", i + 2);
                if (end == std::string_view::npos)
                    return false;
                i = end + 2;
            }
            else if (c == '#' || (c == '-' && i + 2 < n && sql[i + 1] == '-' && space(sql[i + 2])))
            {
                auto end = sql.find('\n', i);
                if (end == std::string_view::npos)
                    return false;
                i = end + 1;
            }
            else
                break;
        }
        auto word = [&](std::string_view w)
        {
            if (n - i < w.size())
                return false;
            for (std::size_t k = 0; k < w.size(); ++k)
            {
                char c = sql[i + k];
                if (c >= 'a' && c <= 'z')
                    c = static_cast<char>(c - 'a' + 'A');
                if (c != w[k])
                    return false;
            }
            if (n - i == w.size())
                return true;
            char next = sql[i + w.size()];
            return !((next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z') ||
                (next >= '0' && next <= '9') || next == '_' || next == '$');
        };
        return word("SELECT") || word("SHOW");
    }

    // ---- Registry ------------------------------------------------------
    enum class Lifecycle : std::uint8_t
    {
        Detached,          // no admitted load in this process
        Attached,          // one admitted load holds the current token
        Protected,         // purchase protection begun, not ended
        AwaitingSuccessor  // purchase ended; next admitted load gets a new epoch
    };
    enum class QuarantineReason : std::uint8_t { None, UncertainStep, RefusedWrite, RawAfterDebit };
    // ReleaseHold is not a TryAuthorizedPurchaseStep: it runs only through
    // the successor admission (ReleaseAndAdmit) after a verified settle.
    enum class Step : std::uint8_t { Hold, Reserve, SettleDebit, Cancel, ReleaseHold };
    enum class StepOutcome : std::uint8_t { VerifiedCommit, PreconditionRejected, Uncertain };

    enum class BeginResult : std::uint8_t
    {
        Protected, Invalid, NotAdmitted, Attached, AlreadyProtected, AwaitingSuccessor, Quarantined, Exhausted
    };
    enum class StepAuthorization : std::uint8_t
    {
        Authorized,
        NotProtected,
        WrongOperation,
        OutOfSequence,  // Hold must verify first; Reserve at most once; one terminal step
        Tainted,        // raw write while unresolved: only Cancel
        Quarantined,    // refused keyed write or raw after debit: only Cancel; release refused
        Uncertain,      // an earlier step is uncertain: no further step in this process
        Terminal        // settled or cancelled already
    };
    enum class EndResult : std::uint8_t
    {
        Ended,             // next admitted load needs a fresh token
        EndedQuarantined,  // ended, but admission stays blocked for reconciliation
        NotProtected,
        WrongOperation,
        HoldUnresolved,    // verified hold without a verified settle/cancel
        UncertainOutcome   // an uncertain step: never inferred, never cleared here
    };
    enum class AdmitResult : std::uint8_t
    {
        Admitted, SuccessorAdmitted, Invalid, AlreadyAttached, Protected, Quarantined, Exhausted,
        HoldRetained   // settled hold still durable: admit only through ReleaseAndAdmit
    };
    enum class ReleaseResult : std::uint8_t { Released, Stale };

    struct Admission
    {
        AdmitResult result{AdmitResult::Invalid};
        Token token{};
        [[nodiscard]] bool Allowed() const
        {
            return result == AdmitResult::Admitted || result == AdmitResult::SuccessorAdmitted;
        }
    };

    struct Publication
    {
        bool allowed{true};
        std::size_t refusedKeyed{0};
        std::size_t malformed{0};
        std::size_t raw{0};
        std::size_t tainted{0};      // unresolved purchases this publication tainted
        std::size_t quarantined{0};  // buyers quarantined by a raw write after debit
    };

    struct Diagnostics
    {
        std::size_t attached{0}, detachedManaged{0}, protectedGuids{0}, awaitingSuccessor{0};
        std::size_t quarantined{0}, tainted{0}, unresolvedHolds{0}, retainedHolds{0};
        std::uint64_t refusedKeyedWrites{0}, refusedMalformedWrites{0};
        std::uint64_t rawWritesWhileUnresolved{0}; // tainted or quarantined a purchase
        std::uint64_t rawWritesUncovered{0};       // allowed, unattributed, not proven safe
        std::uint64_t uncertainSteps{0}, refusedAdmissions{0}, staleReleases{0};
        std::uint32_t protectedStatementSetVersion{ProtectedStatementSetVersion};
    };

    class Registry
    {
    public:
        // Verified load lifecycle. The caller must call this before reading
        // the character's state for a load (online login or an offline
        // producer) and bind the token to every protected write it makes.
        Admission AdmitLoad(Guid guid)
        {
            if (!guid)
                return {AdmitResult::Invalid, {}};
            std::lock_guard<std::mutex> lock(_mutex);
            auto& e = _entries[guid];
            AdmitResult refused = AdmitResult::Invalid;
            if (e.quarantine != QuarantineReason::None || e.uncertain)
                refused = AdmitResult::Quarantined;
            else if (e.lifecycle == Lifecycle::Protected)
                refused = AdmitResult::Protected;
            else if (e.lifecycle == Lifecycle::Attached)
                refused = AdmitResult::AlreadyAttached; // no reacquisition
            else if (e.lifecycle == Lifecycle::AwaitingSuccessor && e.holdRetained)
                refused = AdmitResult::HoldRetained;
            else if (!Advance(e))
                refused = AdmitResult::Exhausted;
            if (refused != AdmitResult::Invalid)
            {
                ++_diagnostics.refusedAdmissions;
                return {refused, {}};
            }
            bool successor = e.lifecycle == Lifecycle::AwaitingSuccessor;
            e.lifecycle = Lifecycle::Attached;
            return {successor ? AdmitResult::SuccessorAdmitted : AdmitResult::Admitted, {guid, e.epoch}};
        }

        // Called after the load's final write has been published. Retires
        // the token: any write still bound to it is stale.
        ReleaseResult ReleaseLoad(Token token)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(token.guid);
            if (!token.guid || it == _entries.end() || it->second.lifecycle != Lifecycle::Attached ||
                it->second.epoch != token.epoch || it->second.nativeExclusive || !Advance(it->second))
            {
                ++_diagnostics.staleReleases;
                return ReleaseResult::Stale;
            }
            it->second.lifecycle = Lifecycle::Detached;
            return ReleaseResult::Released;
        }

        BeginResult BeginProtection(Guid guid, OperationId operation)
        {
            if (!guid || !operation)
                return BeginResult::Invalid;
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            // Detachment must be proven by a released admission in this
            // process, not assumed from the absence of a record.
            if (it == _entries.end() || !it->second.epoch)
                return BeginResult::NotAdmitted;
            auto& e = it->second;
            if (e.quarantine != QuarantineReason::None || e.uncertain)
                return BeginResult::Quarantined;
            switch (e.lifecycle)
            {
                case Lifecycle::Attached: return BeginResult::Attached;
                case Lifecycle::Protected: return BeginResult::AlreadyProtected;
                case Lifecycle::AwaitingSuccessor: return BeginResult::AwaitingSuccessor;
                case Lifecycle::Detached: break;
            }
            if (!Advance(e))
                return BeginResult::Exhausted;
            e.lifecycle = Lifecycle::Protected;
            e.managed = true;
            e.operation = operation;
            e.holdCommitted = e.reserveCommitted = e.terminalCommitted = e.debited = e.tainted = e.holdRetained = false;
            return BeginResult::Protected;
        }

        [[nodiscard]] StepAuthorization AuthorizeStep(Guid guid, OperationId operation, Step step) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (!guid || !operation || it == _entries.end() || it->second.lifecycle != Lifecycle::Protected)
                return StepAuthorization::NotProtected;
            auto const& e = it->second;
            if (e.operation != operation)
                return StepAuthorization::WrongOperation;
            if (e.uncertain)
                return StepAuthorization::Uncertain;
            if (e.terminalCommitted)
                return StepAuthorization::Terminal;
            if (step == Step::ReleaseHold)
                return StepAuthorization::OutOfSequence;
            bool const sequenced =
                step == Step::Hold ? !e.holdCommitted :
                step == Step::Reserve ? e.holdCommitted && !e.reserveCommitted :
                e.holdCommitted;
            if (!sequenced)
                return StepAuthorization::OutOfSequence;
            // Cancel may always resolve a verified hold with no effect; it
            // keeps the hold row like Settle does, so a quarantined purchase
            // stays durably blocked until reconciliation. Nothing else may
            // proceed once quarantined or tainted.
            if (step != Step::Cancel && e.quarantine != QuarantineReason::None)
                return StepAuthorization::Quarantined;
            if (step != Step::Cancel && e.tainted)
                return StepAuthorization::Tainted;
            return StepAuthorization::Authorized;
        }

        // Successor admission after a verified settle: the retained hold must
        // be deleted by an authorised, verified step before a token is
        // issued. Refused while quarantined or uncertain.
        [[nodiscard]] StepAuthorization AuthorizeRelease(Guid guid, OperationId operation) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (!guid || !operation || it == _entries.end() || it->second.lifecycle != Lifecycle::AwaitingSuccessor ||
                !it->second.holdRetained)
                return StepAuthorization::NotProtected;
            auto const& e = it->second;
            if (e.operation != operation)
                return StepAuthorization::WrongOperation;
            if (e.uncertain)
                return StepAuthorization::Uncertain;
            if (e.quarantine != QuarantineReason::None)
                return StepAuthorization::Quarantined;
            return StepAuthorization::Authorized;
        }

        // Called while the caller still excludes all publication. A verified
        // release admits the successor in the same critical section.
        Admission RecordReleaseAndAdmit(Guid guid, OperationId operation, StepOutcome outcome)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end() || it->second.operation != operation ||
                it->second.lifecycle != Lifecycle::AwaitingSuccessor || !it->second.holdRetained)
                return {AdmitResult::Invalid, {}};
            auto& e = it->second;
            if (outcome == StepOutcome::Uncertain)
            {
                e.uncertain = true;
                if (e.quarantine == QuarantineReason::None)
                    e.quarantine = QuarantineReason::UncertainStep;
                ++_diagnostics.uncertainSteps;
                return {AdmitResult::Quarantined, {}};
            }
            if (e.uncertain || e.quarantine != QuarantineReason::None)
                return {AdmitResult::Quarantined, {}}; // a late report cannot lift it
            if (outcome != StepOutcome::VerifiedCommit)
                return {AdmitResult::HoldRetained, {}};
            e.holdRetained = false;
            if (!Advance(e))
                return {AdmitResult::Exhausted, {}};
            e.lifecycle = Lifecycle::Attached;
            return {AdmitResult::SuccessorAdmitted, {guid, e.epoch}};
        }

        // The operation whose settled hold a successor must release first.
        [[nodiscard]] std::optional<OperationId> PendingRelease(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end() || it->second.lifecycle != Lifecycle::AwaitingSuccessor || !it->second.holdRetained)
                return std::nullopt;
            return it->second.operation;
        }

        // Called only while the caller still excludes all publication, so
        // the recorded outcome is visible before any later writer.
        void RecordStep(Guid guid, OperationId operation, Step step, StepOutcome outcome)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end() || it->second.operation != operation ||
                it->second.lifecycle != Lifecycle::Protected)
                return;
            auto& e = it->second;
            if (outcome == StepOutcome::Uncertain)
            {
                // Do not assume any row exists or not. Sticky in-process;
                // durable state is the verified hold (or nothing moved).
                e.uncertain = true;
                if (e.quarantine == QuarantineReason::None)
                    e.quarantine = QuarantineReason::UncertainStep;
                ++_diagnostics.uncertainSteps;
                return;
            }
            if (outcome != StepOutcome::VerifiedCommit)
                return;
            switch (step)
            {
                case Step::Hold: e.holdCommitted = true; break;
                case Step::Reserve: e.reserveCommitted = true; break;
                // Settle and Cancel both keep the hold row (with its exact
                // resolution) until the successor's verified release.
                case Step::SettleDebit: e.terminalCommitted = e.debited = e.holdRetained = true; break;
                case Step::Cancel: e.terminalCommitted = e.holdRetained = true; break;
                case Step::ReleaseHold: break; // only through RecordReleaseAndAdmit
            }
        }

        EndResult EndProtection(Guid guid, OperationId operation)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            if (it == _entries.end() || it->second.lifecycle != Lifecycle::Protected)
                return EndResult::NotProtected;
            auto& e = it->second;
            if (e.operation != operation)
                return EndResult::WrongOperation;
            if (e.uncertain)
                return EndResult::UncertainOutcome;
            if (e.holdCommitted && !e.terminalCommitted)
                return EndResult::HoldUnresolved;
            if (!Advance(e))
                return EndResult::HoldUnresolved; // unreachable in practice; stay protected
            e.lifecycle = Lifecycle::AwaitingSuccessor;
            return e.quarantine == QuarantineReason::None ? EndResult::Ended : EndResult::EndedQuarantined;
        }

        // Read-only attestation; no acquisition, epoch advance or quarantine.
        [[nodiscard]] bool OwnsLoad(Token token) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it=_entries.find(token.guid);
            return token.guid && token.epoch && it!=_entries.end() &&
                it->second.lifecycle==Lifecycle::Attached && it->second.epoch==token.epoch &&
                it->second.quarantine==QuarantineReason::None && !it->second.uncertain;
        }

        // Called under the existing pool publication gate after prior
        // writers have drained. This is an overlay on the original load,
        // not a new load, epoch, or durable owner.
        bool BeginNativeOwnership(Token token)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it=_entries.find(token.guid);
            if (!token.guid || !token.epoch || it==_entries.end()) return false;
            auto& e=it->second;
            if (e.lifecycle!=Lifecycle::Attached || e.epoch!=token.epoch ||
                e.nativeExclusive || e.quarantine!=QuarantineReason::None || e.uncertain)
                return false;
            // Keep the pre-existing managed classification sticky.
            // Untagged stale producers cannot become legacy writers
            // merely because the original native owner retired.
            e.managed=true;
            e.nativeExclusive=true;
            return true;
        }

        // Only exact verified native retirement may remove the overlay.
        // Retire the old epoch in the same locked operation: there must
        // never be a window in which legacy publication can use it.
        bool EndNativeOwnership(Token token)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it=_entries.find(token.guid);
            if (!token.guid || !token.epoch || it==_entries.end()) return false;
            auto& e=it->second;
            if (e.lifecycle!=Lifecycle::Attached || e.epoch!=token.epoch ||
                !e.nativeExclusive || e.quarantine!=QuarantineReason::None || e.uncertain || !Advance(e))
                return false;
            e.nativeExclusive=false;
            e.lifecycle=Lifecycle::Detached;
            return true;
        }

        [[nodiscard]] bool BlocksAdmission(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            return it != _entries.end() && (it->second.quarantine != QuarantineReason::None ||
                it->second.uncertain || it->second.nativeExclusive || it->second.lifecycle == Lifecycle::Protected);
        }

        [[nodiscard]] bool IsQuarantined(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            return it != _entries.end() && (it->second.quarantine != QuarantineReason::None || it->second.uncertain);
        }

        [[nodiscard]] QuarantineReason Reason(Guid guid) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(guid);
            return it == _entries.end() ? QuarantineReason::None : it->second.quarantine;
        }

        // Legacy synchronous raw-mutation helpers consult this veto
        // under the pool publication gate. Their DML is not attributable
        // to a native ordered lane, even with a valid legacy load token.
        // Conservatively defer while ANY native owner is retained.
        // Keep RawSensitiveEntry/ApplyRawLocked unchanged: native ordered
        // publications still use the separate original-owner validation.
        // This veto is not coverage of arbitrary raw or mixed producers.
        [[nodiscard]] bool RawSensitive() const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            return std::any_of(_entries.begin(), _entries.end(),
                [](auto const& kv) { return kv.second.nativeExclusive || RawSensitiveEntry(kv.second); });
        }

        // Decide one publication atomically. Keyed refusals refuse the whole
        // operation (nothing is published) and quarantine the managed GUID
        // because that character's write was lost. Raw elements are never
        // refused; if the operation is published they taint or quarantine
        // the purchases they could have raced.
        Publication CheckPublication(std::vector<Element> const& elements, std::vector<Token> const& tokens,
            std::optional<Token> orderedNativeOwner=std::nullopt)
        {
            Publication result;
            std::lock_guard<std::mutex> lock(_mutex);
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
                        ++result.raw;
                        break;
                    case ElementKind::Keyed:
                    {
                        auto it = _entries.find(element.guid);
                        // An explicit preparation token is a claim of
                        // ownership even before the first purchase. Never
                        // treat an expired or forged claim as legacy.
                        if (!element.preparedToken &&
                            (it == _entries.end() || (!it->second.managed && !it->second.nativeExclusive)))
                            break; // untagged legacy producer; coverage pending
                        if (it == _entries.end())
                        {
                            ++result.refusedKeyed;
                            refusedGuids.push_back(element.guid);
                            break;
                        }
                        auto const& e = it->second;
                        auto matches=[&](Token const& t)
                        {
                            return t.guid == element.guid && t.epoch == e.epoch;
                        };
                        // An explicitly captured stale token cannot borrow
                        // another statement's current token in a mixed batch.
                        bool const bound = element.preparedToken
                            ? matches(*element.preparedToken)
                            : std::any_of(tokens.begin(), tokens.end(), matches);
                        // A current token alone is insufficient once the
                        // original load is owned by the native dispatcher.
                        // Ordinary, mixed and direct writes fail atomically.
                        bool const ordered=!e.nativeExclusive ||
                            (orderedNativeOwner && matches(*orderedNativeOwner));
                        bool fresh = e.quarantine == QuarantineReason::None && !e.uncertain &&
                            e.lifecycle == Lifecycle::Attached && bound && ordered;
                        if (!fresh)
                        {
                            ++result.refusedKeyed;
                            refusedGuids.push_back(element.guid);
                        }
                        break;
                    }
                }
            }
            result.allowed = !result.refusedKeyed && !result.malformed;
            if (!result.allowed)
            {
                for (Guid guid : refusedGuids)
                {
                    auto& e = _entries[guid];
                    if (e.quarantine == QuarantineReason::None)
                        e.quarantine = QuarantineReason::RefusedWrite;
                }
                _diagnostics.refusedKeyedWrites += result.refusedKeyed;
                _diagnostics.refusedMalformedWrites += result.malformed;
                return result;
            }
            if (result.raw)
                ApplyRawLocked(result);
            return result;
        }

        [[nodiscard]] Diagnostics Describe() const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            Diagnostics d = _diagnostics;
            for (auto const& kv : _entries)
            {
                auto const& e = kv.second;
                switch (e.lifecycle)
                {
                    case Lifecycle::Attached: ++d.attached; break;
                    case Lifecycle::Detached: if (e.managed) ++d.detachedManaged; break;
                    case Lifecycle::Protected: ++d.protectedGuids; break;
                    case Lifecycle::AwaitingSuccessor: ++d.awaitingSuccessor; break;
                }
                if (e.quarantine != QuarantineReason::None || e.uncertain)
                    ++d.quarantined;
                if (e.lifecycle == Lifecycle::Protected && e.tainted)
                    ++d.tainted;
                if (e.lifecycle == Lifecycle::Protected && e.holdCommitted && !e.terminalCommitted)
                    ++d.unresolvedHolds;
                if (e.holdRetained)
                    ++d.retainedHolds;
            }
            return d;
        }

    private:
        struct Entry
        {
            Lifecycle lifecycle{Lifecycle::Detached};
            bool managed{false};   // has been in a protected purchase or native owner in this process
            bool nativeExclusive{false}; // original load owned by native ordered dispatcher
            Epoch epoch{0};
            OperationId operation{0};
            bool holdCommitted{false}, reserveCommitted{false}, terminalCommitted{false};
            bool debited{false}, tainted{false}, uncertain{false};
            bool holdRetained{false}; // settled hold row still durable
            QuarantineReason quarantine{QuarantineReason::None};
        };

        static bool Advance(Entry& e)
        {
            if (e.epoch >= std::numeric_limits<Epoch>::max() - 1)
                return false;
            ++e.epoch;
            return true;
        }

        static bool RawSensitiveEntry(Entry const& e)
        {
            return e.lifecycle == Lifecycle::Protected ||
                (e.lifecycle == Lifecycle::AwaitingSuccessor && e.debited);
        }

        void ApplyRawLocked(Publication& result)
        {
            for (auto& kv : _entries)
            {
                auto& e = kv.second;
                if (!RawSensitiveEntry(e))
                    continue;
                if (e.debited)
                {
                    // Raw SQL ordered after a verified debit may overwrite it.
                    if (e.quarantine == QuarantineReason::None)
                        e.quarantine = QuarantineReason::RawAfterDebit;
                    ++result.quarantined;
                }
                else if (!e.terminalCommitted)
                {
                    e.tainted = true; // no debit may follow; Cancel only
                    ++result.tainted;
                }
            }
            if (result.tainted || result.quarantined)
                _diagnostics.rawWritesWhileUnresolved += result.raw;
            else if (std::any_of(_entries.begin(), _entries.end(), [](auto const& kv) { return kv.second.managed; }))
                _diagnostics.rawWritesUncovered += result.raw;
        }

        mutable std::mutex _mutex;
        std::map<Guid, Entry> _entries;
        Diagnostics _diagnostics;
    };
}
