#include "PB59CustodyWriter.h"
#include <iostream>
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

    struct Session
    {
        std::vector<Call> calls;
        std::uint64_t generation = 0;
        std::uint64_t stagedGeneration = 0;
        std::uint64_t activeOwners = 0;
        unsigned stagedRows = 0;
        unsigned committedRows = 0;
        std::size_t failAt = 0;
        std::optional<std::uint64_t> affectedOnFailure;
        std::optional<std::uint64_t> rootOrdinal = 1;
        std::uint64_t originalOwnership = 1;
        bool commitBeforeFailure = false;

        bool Save(std::string_view name, std::span<Parameter const> params = {})
        {
            calls.push_back({name, {params.begin(), params.end()}});
            STORE_CHECK(std::ranges::count(name, '?') == static_cast<std::ptrdiff_t>(params.size()));
            return calls.size() != failAt;
        }

        bool BeginAttested() noexcept
        {
            stagedGeneration = generation;
            stagedRows = 0;
            return Save("begin");
        }

        std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const> params) noexcept
        {
            if (!Save(sql, params))
                return std::nullopt;
            if (sql == Statement::LockStore)
                return generation;
            if (sql == Statement::CountActive)
                return activeOwners;
            if (sql == Statement::LockRoot)
                return rootOrdinal;
            if (sql == Statement::LockItemOwner)
                return std::get<std::uint64_t>(params.back()) == 71 ? originalOwnership : 0;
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
            return 1;
        }

        bool CommitDurably() noexcept
        {
            bool const acknowledged = Save("commit");
            if (acknowledged || commitBeforeFailure)
            {
                generation = stagedGeneration;
                committedRows += stagedRows;
            }
            return acknowledged;
        }

        void Abandon() noexcept
        {
            Save("abandon");
            stagedRows = 0;
            stagedGeneration = generation;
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

    void CheckWrite()
    {
        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(writer.InsertForward(Evidence).status == WriteStatus::Refused && session.calls.empty());
        STORE_CHECK(writer.AllocateGeneration() == 1 && session.generation == 1);
        STORE_CHECK(session.calls == std::vector<Call>{
            {"begin"}, Expected(Statement::LockStore, Scope.installation, Scope.realm, Format, Scope.epoch),
            Expected(Statement::AdvanceGeneration, 1u, Scope.installation, Scope.realm, Format, Scope.epoch, 0u),
            {"commit"}});
        STORE_CHECK(!writer.AllocateGeneration() && session.calls.size() == 4);
        session.calls.clear();
        auto const first = writer.InsertForward(Evidence);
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
        auto const second = writer.InsertForward(empty);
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
            session.generation = std::numeric_limits<std::uint64_t>::max();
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
        STORE_CHECK(writer.InsertForward(invalid).status == WriteStatus::Refused);
        invalid = Evidence;
        std::array<std::uint32_t, 2> const duplicate{71, 71};
        invalid.items = duplicate;
        STORE_CHECK(writer.InsertForward(invalid).status == WriteStatus::Refused);
        std::array<std::uint32_t, MaximumMembers + 1> const overflow{};
        invalid.items = overflow;
        STORE_CHECK(writer.InsertForward(invalid).status == WriteStatus::Refused);
        STORE_CHECK(session.calls.empty());

        for (bool generationChanged : {false, true})
        {
            Session shifted;
            Writer other(shifted, Scope);
            STORE_CHECK(other.AllocateGeneration() == 1);
            shifted.activeOwners = MaximumActiveOwners;
            shifted.generation += generationChanged ? 1 : 0;
            shifted.calls.clear();
            auto const failed = other.InsertForward(Evidence);
            STORE_CHECK(failed.status == WriteStatus::Unconfirmed && failed.attempt == Attempt{1, 1});
            STORE_CHECK(!shifted.committedRows && shifted.calls.back().name == "abandon");
            STORE_CHECK(shifted.calls.size() == (generationChanged ? 3u : 4u));
        }
    }

    void CheckBrokenTransactions()
    {
        for (std::size_t failure = 1; failure <= 4; ++failure)
        {
            Session session;
            Writer writer(session, Scope);
            session.failAt = failure;
            session.commitBeforeFailure = true;
            STORE_CHECK(!writer.AllocateGeneration());
            STORE_CHECK(session.generation == (failure == 4 ? 1u : 0u) && session.calls.back().name == "abandon");
            STORE_CHECK(!writer.AllocateGeneration() && writer.InsertForward(Evidence).status == WriteStatus::Refused);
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
            auto const refused = writer.InsertForward(Evidence);
            STORE_CHECK(refused.status == WriteStatus::Unconfirmed && refused.attempt == Attempt{1, 1});
            STORE_CHECK(session.committedRows == (failure == 10 ? 6u : 0u) && session.calls.back().name == "abandon");
            STORE_CHECK(writer.InsertForward(Evidence).status == WriteStatus::Refused);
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
            STORE_CHECK(writer.InsertForward(Evidence).status == WriteStatus::Unconfirmed);
            STORE_CHECK(!session.committedRows && session.calls.size() == 6 && session.calls.back().name == "abandon");
        }
    }

    std::array<std::uint32_t, 2> const RecoveryItems{71, 109};

    RecoveryEvidence RecoveryFor(Attempt root)
    {
        return {root, {45, 17, 31, 302, 56, 27, RecoveryItems}, 0, 55, 66};
    }

    void CheckRecovery()
    {
        Session session;
        Writer writer(session, Scope);
        STORE_CHECK(writer.AllocateGeneration() == 1);
        auto const root = writer.InsertForward(Evidence);
        STORE_CHECK(root.status == WriteStatus::InsertedDurably);
        session.calls.clear();

        RecoveryEvidence invalid = RecoveryFor({root.attempt.generation + 1, 1});
        STORE_CHECK(writer.InsertRecovery(invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor({root.attempt.generation, 0});
        STORE_CHECK(writer.InsertRecovery(invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor({root.attempt.generation, 2});
        STORE_CHECK(writer.InsertRecovery(invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor(root.attempt);
        invalid.receiptSlot = 256;
        STORE_CHECK(writer.InsertRecovery(invalid).status == WriteStatus::Refused);
        invalid = RecoveryFor(root.attempt);
        invalid.writes.items = {};
        STORE_CHECK(writer.InsertRecovery(invalid).status == WriteStatus::Refused && session.calls.empty());

        auto const accepted = writer.InsertRecovery(RecoveryFor(root.attempt));
        STORE_CHECK(accepted.status == WriteStatus::InsertedDurably && accepted.attempt == Attempt{1, 2});
        STORE_CHECK(session.calls == std::vector<Call>{
            {"begin"}, Expected(Statement::LockStore, Scope.installation, Scope.realm, Format, Scope.epoch),
            Expected(Statement::LockRoot, 9u, 3u, 1u, 1u, 45u, 17u, 31u),
            Expected(Statement::InsertRecovery, 9u, 3u, 1u, 2u, 1u, 1u, 45u, 17u, 31u, 302u, 56u, 27u,
                std::uint16_t{0}, 55u, 66u, 2u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 2u, 0u, 71u),
            Expected(Statement::LockItemOwner, 1u, 1u, 9u, 3u, 71u),
            Expected(Statement::InsertMember, 9u, 3u, 1u, 2u, 1u, 109u),
            Expected(Statement::LockItemOwner, 1u, 1u, 9u, 3u, 109u),
            Expected(Statement::InsertItem, 9u, 3u, 109u, 1u, 1u), {"commit"}});
        STORE_CHECK(session.committedRows == 10);
    }

    void CheckRecoveryFaults()
    {
        for (std::size_t failure = 1; failure <= 10; ++failure)
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto const root = writer.InsertForward(Evidence);
            STORE_CHECK(root.status == WriteStatus::InsertedDurably);
            session.calls.clear();
            session.failAt = failure;
            session.commitBeforeFailure = true;
            auto const uncertain = writer.InsertRecovery(RecoveryFor(root.attempt));
            STORE_CHECK(uncertain.status == WriteStatus::Unconfirmed && uncertain.attempt == Attempt{1, 2});
            STORE_CHECK(session.committedRows == (failure == 10 ? 10u : 6u));
            STORE_CHECK(writer.InsertRecovery(RecoveryFor(root.attempt)).status == WriteStatus::Refused);
            STORE_CHECK(session.calls.size() == failure + 1 && session.calls.back().name == "abandon");
        }
        for (bool foreignItem : {false, true})
        {
            Session session;
            Writer writer(session, Scope);
            STORE_CHECK(writer.AllocateGeneration() == 1);
            auto const root = writer.InsertForward(Evidence);
            STORE_CHECK(root.status == WriteStatus::InsertedDurably);
            session.calls.clear();
            if (foreignItem)
                session.originalOwnership = 2;
            else
                session.rootOrdinal = 15;
            auto const uncertain = writer.InsertRecovery(RecoveryFor(root.attempt));
            STORE_CHECK(uncertain.status == WriteStatus::Unconfirmed && uncertain.attempt == Attempt{1, 2});
            STORE_CHECK(session.committedRows == 6 && session.calls.back().name == "abandon");
            STORE_CHECK(session.calls.size() == (foreignItem ? 7u : 4u));
        }
    }
}

int main()
{
    CheckWrite();
    CheckRefusals();
    CheckBrokenTransactions();
    CheckRecovery();
    CheckRecoveryFaults();
    if (Failures)
        return 1;
    std::cout << Checks << " custody writer checks PASS\n";
}
