#include "PB59CustodyWriter.h"
#include <functional>
#include <iostream>
#include <type_traits>
#include <vector>

namespace
{
    using namespace PB59::Custody;

    unsigned Checks = 0;
    unsigned Failures = 0;

    void Check(bool value, char const* expression, int line)
    {
        ++Checks;
        if (!value)
        {
            ++Failures;
            std::cerr << "custody writer line " << line << ": " << expression << '\n';
        }
    }

#define STORE_CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

    struct Call
    {
        std::string_view name;
        std::vector<Parameter> params{};

        bool operator==(Call const&) const = default;
    };

    struct StoreImage
    {
        std::uint64_t generation = 0;
        std::uint64_t activeOwners = 0;
        bool unresolvedRoot = false;
        bool activeOwnerKey = false;
        bool activeItemKey = false;
        bool orphanRecovery = false;
    };

    struct Session
    {
        explicit Session(StoreImage* shared = nullptr) : image(shared ? *shared : owned) {}

        StoreImage owned;
        StoreImage& image;
        std::vector<Call> calls;
        std::uint64_t stagedGeneration = 0;
        std::uint64_t snapshotOwners = 0;
        unsigned stagedRows = 0;
        bool stagedRoot = false;
        unsigned committedRows = 0;
        std::size_t failAt = 0;
        std::optional<std::uint64_t> affectedOnFailure;
        std::optional<std::uint64_t> rootOrdinal = 1;
        std::uint64_t originalOwnership = 1;
        bool originalMembership = true;
        bool commitBeforeFailure = false;
        std::function<void()> beforeBegin;

        bool Save(std::string_view name, std::span<Parameter const> params = {})
        {
            calls.push_back({name, {params.begin(), params.end()}});
            STORE_CHECK(std::ranges::count(name, '?') == static_cast<std::ptrdiff_t>(params.size()));
            return calls.size() != failAt;
        }

        bool BeginAttested() noexcept
        {
            if (beforeBegin)
                beforeBegin();
            stagedGeneration = image.generation;
            stagedRows = 0;
            stagedRoot = false;
            return Save("begin");
        }

        std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const> params) noexcept
        {
            if (!Save(sql, params))
                return std::nullopt;
            if (sql == Statement::LockStore)
                return image.generation;
            if (sql == Statement::LockPriorCustody)
                return image.unresolvedRoot || image.activeOwnerKey || image.activeItemKey || image.orphanRecovery;
            if (sql == Statement::CountActive)
                return sql.find("FOR SHARE") != std::string_view::npos ? image.activeOwners : snapshotOwners;
            if (sql == Statement::LockRoot)
                return rootOrdinal;
            if (sql == Statement::LockRootMember)
            {
                auto const item = std::get<std::uint64_t>(params.back());
                if (item == 95 || (item == 71 && originalMembership && originalOwnership == 1))
                    return 1;
            }
            return std::nullopt;
        }

        std::optional<std::uint64_t> Execute(std::string_view sql, std::span<Parameter const> params) noexcept
        {
            if (!Save(sql, params))
                return affectedOnFailure;
            if (sql == Statement::AdvanceGeneration)
                stagedGeneration = std::get<std::uint64_t>(params.front());
            else
                ++stagedRows;
            if (sql == Statement::InsertForward)
                stagedRoot = true;
            return 1;
        }

        bool CommitDurably() noexcept
        {
            bool const acknowledged = Save("commit");
            if (acknowledged || commitBeforeFailure)
            {
                image.generation = stagedGeneration;
                image.unresolvedRoot |= stagedRoot;
                committedRows += stagedRows;
            }
            return acknowledged;
        }

        void Abandon() noexcept
        {
            Save("abandon");
            stagedRows = 0;
            stagedGeneration = image.generation;
        }
    };

    StoreScope const Scope{9, 3, {7}};
    std::array<std::uint32_t, 2> const Originals{71, 95};
    ItemWriteEvidence const Evidence{45, 17, 31, 14, 56, 26, Originals};

    template<class... Args>
    Call Expected(std::string_view name, Args const&... args)
    {
        return {name, {Parameter(args)...}};
    }

    WriteResult WriteForward(Writer<Session>& writer, ItemWriteEvidence const& evidence)
    {
        auto reserved = writer.ReserveForwardAttempt();
        return reserved ? writer.InsertForward(std::move(*reserved), evidence) : WriteResult{};
    }

    void CheckWrite()
    {
        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(WriteForward(writer, Evidence).status == WriteStatus::Refused && session.calls.empty());
        STORE_CHECK(writer.AllocateGeneration() == 1 && session.image.generation == 1);
        STORE_CHECK(session.calls == std::vector<Call>{
            {"begin"}, Expected(Statement::LockStore, Scope.installation, Scope.realm, Format, Scope.epoch),
            Expected(Statement::LockPriorCustody, 9u, 3u, 9u, 3u, 9u, 3u, 9u, 3u),
            Expected(Statement::AdvanceGeneration, 1u, Scope.installation, Scope.realm, Format, Scope.epoch, 0u),
            {"commit"}});
        STORE_CHECK(!writer.AllocateGeneration() && session.calls.size() == 5);
        session.calls.clear();
        auto const first = WriteForward(writer, Evidence);
        STORE_CHECK(first.status == WriteStatus::InsertedDurably && first.attempt == Attempt{1, 1});
        STORE_CHECK(session.calls == std::vector<Call>{
            {"begin"}, Expected(Statement::LockStore, Scope.installation, Scope.realm, Format, Scope.epoch),
            Expected(Statement::CountActive, Scope.installation, Scope.realm),
            Expected(Statement::InsertForward, 9u, 3u, 1u, 1u, 45u, 17u, 31u, 14u, 56u, 26u, 2u),
            Expected(Statement::InsertOwner, 9u, 3u, 45u, 1u, 1u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 1u, 0u, 71u),
            Expected(Statement::InsertItem, 9u, 3u, 71u, 1u, 1u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 1u, 1u, 95u),
            Expected(Statement::InsertItem, 9u, 3u, 95u, 1u, 1u), {"commit"}});
        STORE_CHECK(session.committedRows == 6);

        session.calls.clear();
        auto empty = Evidence;
        empty.ownerGuid = 46;
        empty.items = {};
        auto const second = WriteForward(writer, empty);
        STORE_CHECK(second.status == WriteStatus::InsertedDurably && second.attempt == Attempt{1, 2});
        STORE_CHECK(session.committedRows == 8 && session.calls.size() == 6);
    }

    void CheckRefusals()
    {
        {
            Session session;
            Writer writer(session, StoreScope{9, 3, {}});
            STORE_CHECK(!writer.AllocateGeneration() && session.calls.empty());
        }
        {
            Session session;
            session.image.generation = std::numeric_limits<std::uint64_t>::max();
            Writer writer(session, Scope);
            STORE_CHECK(!writer.AllocateGeneration() && session.calls.size() == 3);
            STORE_CHECK(session.calls.back().name == "abandon");
        }
        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(writer.AllocateGeneration() == 1);
        session.calls.clear();
        auto invalid = Evidence;
        invalid.ownerGuid = 0;
        STORE_CHECK(WriteForward(writer, invalid).status == WriteStatus::Refused);
        invalid = Evidence;
        std::array<std::uint32_t, 2> const duplicate{71, 71};
        invalid.items = duplicate;
        STORE_CHECK(WriteForward(writer, invalid).status == WriteStatus::Refused);
        std::array<std::uint32_t, MaximumMembers + 1> const overflow{};
        invalid.items = overflow;
        STORE_CHECK(WriteForward(writer, invalid).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());

        for (bool generationChanged : {false, true})
        {
            Session shifted;
            Writer other(shifted, Scope);
            STORE_CHECK(other.AllocateGeneration() == 1);
            shifted.image.activeOwners = MaximumActiveOwners;
            shifted.image.generation += generationChanged ? 1 : 0;
            shifted.calls.clear();
            auto const failed = WriteForward(other, Evidence);
            STORE_CHECK(failed.status == WriteStatus::Unconfirmed && failed.attempt == Attempt{1, 1});
            STORE_CHECK(!shifted.committedRows && shifted.calls.back().name == "abandon");
            STORE_CHECK(shifted.calls.size() == (generationChanged ? 3u : 4u));
        }
    }

    void CheckBrokenTransactions()
    {
        for (std::size_t failure = 1; failure <= 5; ++failure)
        {
            Session session;
            Writer writer(session, Scope);
            session.failAt = failure;
            session.commitBeforeFailure = true;
            STORE_CHECK(!writer.AllocateGeneration());
            STORE_CHECK(session.image.generation == (failure == 5 ? 1u : 0u) &&
                session.calls.back().name == "abandon");
            STORE_CHECK(!writer.AllocateGeneration() && WriteForward(writer, Evidence).status == WriteStatus::Refused);
            STORE_CHECK(session.calls.size() == failure + 1);
        }
        for (std::size_t failure = 1; failure <= 10; ++failure)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            session.calls.clear();
            session.failAt = failure;
            session.commitBeforeFailure = true;
            auto const refused = WriteForward(writer, Evidence);
            STORE_CHECK(refused.status == WriteStatus::Unconfirmed && refused.attempt == Attempt{1, 1} &&
                !refused.admission);
            STORE_CHECK(session.committedRows == (failure == 10 ? 6u : 0u) && session.calls.back().name == "abandon");
            STORE_CHECK(WriteForward(writer, Evidence).status == WriteStatus::Refused);
            STORE_CHECK(session.calls.size() == failure + 1);
        }
        for (std::uint64_t affected : {0u, 2u})
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            session.calls.clear();
            session.failAt = 5;
            session.affectedOnFailure = affected;
            STORE_CHECK(WriteForward(writer, Evidence).status == WriteStatus::Unconfirmed);
            STORE_CHECK(!session.committedRows && session.calls.size() == 6 && session.calls.back().name == "abandon");
        }
    }

    std::array<std::uint32_t, 2> const RecoveryItems{71, 95};

    RecoveryEvidence RecoveryFor(Attempt root)
    {
        return {root, {45, 17, 31, 302, 56, 27, RecoveryItems}, 0, 55, 66};
    }

    WriteResult WriteRecovery(Writer<Session>& writer, RecoveryEvidence const& evidence)
    {
        auto reserved = writer.ReserveRecoveryAttempt(evidence.root);
        return reserved ? writer.InsertRecovery(std::move(*reserved), evidence) : WriteResult{};
    }

    void CheckRecovery()
    {
        STORE_CHECK(Statement::LockRootMember.find("pb59_custody_member AS m") != std::string_view::npos);
        STORE_CHECK(Statement::LockRootMember.find("pb59_custody_active_item AS a") != std::string_view::npos);
        STORE_CHECK(Statement::LockRootMember.find("a.ordinal = m.ordinal") != std::string_view::npos);
        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(writer.AllocateGeneration() == 1);
        auto const root = WriteForward(writer, Evidence);
        STORE_CHECK(root.status == WriteStatus::InsertedDurably);
        session.calls.clear();

        RecoveryEvidence invalid = RecoveryFor({root.attempt.generation + 1, 1});
        STORE_CHECK(WriteRecovery(writer, invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor({root.attempt.generation, 0});
        STORE_CHECK(WriteRecovery(writer, invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor({root.attempt.generation, 2});
        STORE_CHECK(WriteRecovery(writer, invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor(root.attempt);
        invalid.receiptSlot = 256;
        STORE_CHECK(WriteRecovery(writer, invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor(root.attempt);
        invalid.writes.items = {};
        STORE_CHECK(WriteRecovery(writer, invalid).status == WriteStatus::Refused && session.calls.empty());

        auto const accepted = WriteRecovery(writer, RecoveryFor(root.attempt));
        STORE_CHECK(accepted.status == WriteStatus::InsertedDurably && accepted.attempt == Attempt{1, 4});
        STORE_CHECK(session.calls == std::vector<Call>{
            {"begin"}, Expected(Statement::LockStore, Scope.installation, Scope.realm, Format, Scope.epoch),
            Expected(Statement::LockRoot, 9u, 3u, 1u, 1u, 45u, 17u, 31u),
            Expected(Statement::InsertRecovery, 9u, 3u, 1u, 4u, 1u, 1u, 45u, 17u, 31u, 302u, 56u, 27u,
                std::uint16_t{0}, 55u, 66u, 2u),
            Expected(Statement::LockRootMember, 9u, 3u, 1u, 1u, 71u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 4u, 0u, 71u),
            Expected(Statement::LockRootMember, 9u, 3u, 1u, 1u, 95u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 4u, 1u, 95u), {"commit"}});
        STORE_CHECK(session.committedRows == 9);
    }

    void CheckRecoveryFaults()
    {
        for (std::size_t failure = 1; failure <= 9; ++failure)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto const root = WriteForward(writer, Evidence);
            STORE_CHECK(root.status == WriteStatus::InsertedDurably);
            session.calls.clear();
            session.failAt = failure;
            session.commitBeforeFailure = true;
            auto const uncertain = WriteRecovery(writer, RecoveryFor(root.attempt));
            STORE_CHECK(uncertain.status == WriteStatus::Unconfirmed && uncertain.attempt == Attempt{1, 2} &&
                !uncertain.admission);
            STORE_CHECK(session.committedRows == (failure == 9 ? 9u : 6u));
            STORE_CHECK(WriteRecovery(writer, RecoveryFor(root.attempt)).status == WriteStatus::Refused);
            STORE_CHECK(session.calls.size() == failure + 1 && session.calls.back().name == "abandon");
        }
        for (unsigned fault = 0; fault < 5; ++fault)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto const root = WriteForward(writer, Evidence);
            STORE_CHECK(root.status == WriteStatus::InsertedDurably);
            session.calls.clear();
            auto recovery = RecoveryFor(root.attempt);
            std::array<std::uint32_t, 2> const newItem{71, 109};
            switch (fault)
            {
                case 0: session.rootOrdinal = 15; break;
                case 1: session.originalOwnership = 2; break;
                case 2: session.originalOwnership = 0; break;
                case 3: session.originalMembership = false; break;
                case 4: recovery.writes.items = newItem; break;
            }
            auto const uncertain = WriteRecovery(writer, recovery);
            STORE_CHECK(uncertain.status == WriteStatus::Unconfirmed && uncertain.attempt == Attempt{1, 2});
            STORE_CHECK(session.committedRows == 6 && session.calls.back().name == "abandon");
            STORE_CHECK(session.calls.size() == (fault == 0 ? 4u : (fault == 4 ? 8u : 6u)));
        }
    }

    void CheckCurrentLockedCustody()
    {
        STORE_CHECK(Statement::LockPriorCustody.find("pb59_custody_active_owner") != std::string_view::npos);
        STORE_CHECK(Statement::LockPriorCustody.find("pb59_custody_active_item") != std::string_view::npos);
        STORE_CHECK(Statement::LockPriorCustody.find("kind = 1 AND cleared_at IS NULL") != std::string_view::npos);
        STORE_CHECK(Statement::LockPriorCustody.find("c.kind = 2 AND NOT EXISTS") != std::string_view::npos);
        for (auto member : {&StoreImage::unresolvedRoot, &StoreImage::activeOwnerKey, &StoreImage::activeItemKey,
                 &StoreImage::orphanRecovery})
        {
            StoreImage prior;
            prior.generation = 18;
            prior.*member = true;
            Session session(&prior);
            Writer writer(session, Scope);
            STORE_CHECK(!writer.AllocateGeneration() && prior.generation == 18);
            STORE_CHECK(session.calls.size() == 4 && session.calls.back().name == "abandon");
        }

        StoreImage shared;
        Session first(&shared);
        Session second(&shared);
        Writer firstWriter(first, Scope);
        Writer secondWriter(second, Scope);
        STORE_CHECK(firstWriter.AllocateGeneration() == 1);
        STORE_CHECK(WriteForward(firstWriter, Evidence).status == WriteStatus::InsertedDurably &&
            shared.unresolvedRoot);
        STORE_CHECK(!secondWriter.AllocateGeneration() && shared.generation == 1);
        STORE_CHECK(second.calls.size() == 4 && second.calls.back().name == "abandon");
        first.calls.clear();
        first.snapshotOwners = MaximumActiveOwners - 1;
        shared.activeOwners = MaximumActiveOwners;
        auto another = Evidence;
        another.ownerGuid += 1;
        STORE_CHECK(WriteForward(firstWriter, another).status == WriteStatus::Unconfirmed);
        STORE_CHECK(first.calls.size() == 4 && first.calls.back().name == "abandon");

        StoreImage empty;
        Session oldSession(&empty);
        Session newSession(&empty);
        Writer oldWriter(oldSession, Scope);
        Writer newWriter(newSession, Scope);
        STORE_CHECK(oldWriter.AllocateGeneration() == 1);
        STORE_CHECK(newWriter.AllocateGeneration() == 2);
        STORE_CHECK(WriteForward(oldWriter, Evidence).status == WriteStatus::Unconfirmed);
        auto const latest = WriteForward(newWriter, Evidence);
        STORE_CHECK(latest.status == WriteStatus::InsertedDurably && latest.attempt == Attempt{2, 1});
    }

    void CheckForwardAdmission()
    {
        static_assert(!std::is_default_constructible_v<AdmissionReceipt>);
        static_assert(!std::is_copy_constructible_v<AdmissionReceipt>);
        static_assert(!std::is_move_assignable_v<AdmissionReceipt>);

        for (unsigned mismatch = 0; mismatch < 6; ++mismatch)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto result = WriteForward(writer, Evidence);
            STORE_CHECK(result.admission.has_value());
            if (!result.admission)
                continue;
            auto receipt = std::move(*result.admission);
            STORE_CHECK(!std::move(*result.admission).ConsumeForward(Scope, result.attempt, Evidence));
            auto expected = Evidence;
            auto scope = Scope;
            auto attempt = result.attempt;
            std::array<std::uint32_t, 2> const reordered{95, 71};
            switch (mismatch)
            {
                case 1: ++scope.epoch.front(); break;
                case 2: ++attempt.ordinal; break;
                case 3: ++expected.sessionIncarnation; break;
                case 4: ++expected.stampRevision; break;
                case 5: expected.items = reordered; break;
                default: break;
            }
            STORE_CHECK(std::move(receipt).ConsumeForward(scope, attempt, expected) == (mismatch == 0));
            STORE_CHECK(!std::move(receipt).ConsumeForward(Scope, result.attempt, Evidence));
        }

        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(writer.AllocateGeneration() == 1);
        auto changed = Evidence;
        auto items = Originals;
        changed.items = items;
        session.beforeBegin = [&]
        {
            changed.ownerGuid = 99;
            items.front() = 70;
        };
        session.calls.clear();
        auto captured = WriteForward(writer, changed);
        STORE_CHECK(captured.admission && session.calls.size() == 10);
        if (captured.admission && session.calls.size() == 10)
        {
            STORE_CHECK(session.calls[3] == Expected(Statement::InsertForward, 9u, 3u, 1u, 1u, 45u, 17u, 31u,
                14u, 56u, 26u, 2u));
            STORE_CHECK(session.calls[5] == Expected(Statement::InsertMember, 9u, 3u, 1u, 1u, 0u, 71u));
            STORE_CHECK(std::move(*captured.admission).ConsumeForward(Scope, captured.attempt, Evidence));
        }
    }

    void CheckRecoveryAdmission()
    {
        for (unsigned mismatch = 0; mismatch < 6; ++mismatch)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto root = WriteForward(writer, Evidence);
            auto const recovery = RecoveryFor(root.attempt);
            auto child = WriteRecovery(writer, recovery);
            STORE_CHECK(root.admission && child.admission);
            if (!root.admission || !child.admission)
                continue;
            auto const forwardCrossover = mismatch == 5 ? RecoveryEvidence{{}, Evidence} : recovery;
            STORE_CHECK(!std::move(*root.admission).ConsumeRecovery(Scope, root.attempt, forwardCrossover));
            STORE_CHECK(!std::move(*root.admission).ConsumeForward(Scope, root.attempt, Evidence));
            auto expected = recovery;
            bool accepted;
            if (mismatch == 4)
                accepted = std::move(*child.admission).ConsumeForward(Scope, child.attempt, recovery.writes);
            else
            {
                if (mismatch == 1)
                    ++expected.receiptSerial;
                if (mismatch == 2)
                    ++expected.root.ordinal;
                if (mismatch == 3)
                    ++expected.saveSequence;
                if (mismatch == 5)
                    expected = RecoveryEvidence{{}, recovery.writes};
                accepted = std::move(*child.admission).ConsumeRecovery(Scope, child.attempt, expected);
            }
            STORE_CHECK(accepted == (mismatch == 0));
            STORE_CHECK(!std::move(*child.admission).ConsumeRecovery(Scope, child.attempt, recovery));
        }
    }

    void CheckForwardReservation()
    {
        static_assert(!std::is_default_constructible_v<ForwardReservation>);
        static_assert(!std::is_copy_constructible_v<ForwardReservation>);
        static_assert(!std::is_same_v<ForwardReservation, RecoveryReservation>);

        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(!writer.ReserveForwardAttempt() && session.calls.empty());
        STORE_CHECK(writer.AllocateGeneration() == 1);
        session.calls.clear();
        auto reserved = writer.ReserveForwardAttempt();
        STORE_CHECK(reserved && reserved->ReservedAttempt() == Attempt{1, 1} && session.calls.empty());
        if (!reserved)
            return;
        auto const described = reserved->Describe();
        STORE_CHECK(described && described->scope == Scope && described->root == Attempt{} &&
            described->attempt == Attempt{1, 1});
        auto moved = std::move(*reserved);
        STORE_CHECK(!reserved->Describe() && moved.ReservedAttempt() == Attempt{1, 1});
        STORE_CHECK(writer.InsertForward(std::move(*reserved), Evidence).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());

        Session otherSession;
        auto otherScope = Scope;
        ++otherScope.epoch.front();
        Writer other(otherSession, otherScope);
        STORE_CHECK(other.AllocateGeneration() == 1);
        otherSession.calls.clear();
        STORE_CHECK(other.InsertForward(std::move(moved), Evidence).status == WriteStatus::Refused);
        STORE_CHECK(!moved.Describe() && otherSession.calls.empty());
        STORE_CHECK(writer.InsertForward(std::move(moved), Evidence).status == WriteStatus::Refused);

        auto invalid = writer.ReserveForwardAttempt();
        auto incomplete = Evidence;
        incomplete.ownerGuid = 0;
        STORE_CHECK(invalid && invalid->ReservedAttempt() == Attempt{1, 2});
        if (!invalid)
            return;
        STORE_CHECK(writer.InsertForward(std::move(*invalid), incomplete).status == WriteStatus::Refused);
        STORE_CHECK(writer.InsertForward(std::move(*invalid), Evidence).status == WriteStatus::Refused);
        auto exact = writer.ReserveForwardAttempt();
        auto later = writer.ReserveForwardAttempt();
        STORE_CHECK(exact && later && exact->ReservedAttempt() == Attempt{1, 3} &&
            later->ReservedAttempt() == Attempt{1, 4} && session.calls.empty());
        if (!exact)
            return;
        auto const attempt = *exact->ReservedAttempt();
        auto result = writer.InsertForward(std::move(*exact), Evidence);
        STORE_CHECK(result.admission && result.attempt == attempt && !exact->Describe());
        if (result.admission)
            STORE_CHECK(std::move(*result.admission).ConsumeForward(Scope, attempt, Evidence));
        session.calls.clear();
        STORE_CHECK(writer.InsertForward(std::move(*exact), Evidence).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());

        StoreImage shared;
        Session oldSession(&shared);
        Session currentSession(&shared);
        Writer oldWriter(oldSession, Scope);
        Writer currentWriter(currentSession, Scope);
        STORE_CHECK(oldWriter.AllocateGeneration() == 1);
        auto oldReservation = oldWriter.ReserveForwardAttempt();
        STORE_CHECK(oldReservation && currentWriter.AllocateGeneration() == 2);
        if (!oldReservation)
            return;
        currentSession.calls.clear();
        STORE_CHECK(currentWriter.InsertForward(std::move(*oldReservation), Evidence).status == WriteStatus::Refused);
        STORE_CHECK(!oldReservation->Describe() && currentSession.calls.empty());
    }

    void CheckRecoveryReservation()
    {
        static_assert(!std::is_default_constructible_v<RecoveryReservation>);
        static_assert(!std::is_copy_constructible_v<RecoveryReservation>);

        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(!writer.ReserveRecoveryAttempt({1, 1}) && session.calls.empty());
        STORE_CHECK(writer.AllocateGeneration() == 1);
        auto const root = WriteForward(writer, Evidence);
        auto const expected = RecoveryFor(root.attempt);
        session.calls.clear();
        auto reserved = writer.ReserveRecoveryAttempt(root.attempt);
        STORE_CHECK(reserved && reserved->ReservedAttempt() == Attempt{1, 2} && session.calls.empty());
        if (!reserved)
            return;
        auto moved = std::move(*reserved);
        STORE_CHECK(!reserved->ReservedAttempt() && moved.ReservedAttempt() == Attempt{1, 2});
        STORE_CHECK(writer.InsertRecovery(std::move(*reserved), expected).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());
        auto wrong = expected;
        ++wrong.root.ordinal;
        STORE_CHECK(writer.InsertRecovery(std::move(moved), wrong).status == WriteStatus::Refused);
        STORE_CHECK(!moved.ReservedAttempt() && session.calls.empty());
        STORE_CHECK(writer.InsertRecovery(std::move(moved), expected).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());

        Session anotherSession;
        auto anotherScope = Scope;
        ++anotherScope.epoch.front();
        Writer another(anotherSession, anotherScope);
        STORE_CHECK(another.AllocateGeneration() == 1);
        anotherSession.calls.clear();
        auto wrongScope = writer.ReserveRecoveryAttempt(root.attempt);
        STORE_CHECK(wrongScope && wrongScope->ReservedAttempt() == Attempt{1, 3});
        if (!wrongScope)
            return;
        STORE_CHECK(another.InsertRecovery(std::move(*wrongScope), expected).status == WriteStatus::Refused);
        STORE_CHECK(!wrongScope->ReservedAttempt() && anotherSession.calls.empty() && session.calls.empty());

        auto confirmed = writer.ReserveRecoveryAttempt(root.attempt);
        STORE_CHECK(confirmed && confirmed->ReservedAttempt() == Attempt{1, 4});
        if (!confirmed)
            return;
        auto const attempt = *confirmed->ReservedAttempt();
        auto result = writer.InsertRecovery(std::move(*confirmed), expected);
        STORE_CHECK(result.admission && result.attempt == attempt && !confirmed->ReservedAttempt());
        if (result.admission)
            STORE_CHECK(std::move(*result.admission).ConsumeRecovery(Scope, attempt, expected));
        session.calls.clear();
        STORE_CHECK(writer.InsertRecovery(std::move(*confirmed), expected).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());
    }
}

int main()
{
    CheckWrite();
    CheckRefusals();
    CheckBrokenTransactions();
    CheckRecovery();
    CheckRecoveryFaults();
    CheckCurrentLockedCustody();
    CheckForwardAdmission();
    CheckRecoveryAdmission();
    CheckForwardReservation();
    CheckRecoveryReservation();
    if (Failures)
        return 1;
    std::cout << Checks << " custody writer checks PASS\n";
}
