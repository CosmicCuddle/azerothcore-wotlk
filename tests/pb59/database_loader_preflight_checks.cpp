#include "DatabaseLoader.h"
#include "PB59CustodyBoot.h"
#include "database_loader_fixture_stubs.h"
#include <initializer_list>
#include <iostream>
#include <stdexcept>

namespace
{
    using namespace LoaderFixture;
    using LoginPool = DatabaseWorkerPool<LoginDatabaseConnection>;
    using CharacterPool = DatabaseWorkerPool<CharacterDatabaseConnection>;

    unsigned Checks = 0;
    unsigned Failures = 0;

    void Check(bool value, char const* expression, int line)
    {
        ++Checks;
        if (!value)
        {
            ++Failures;
            std::cerr << "database loader line " << line << ": " << expression << '\n';
        }
    }

#define LOADER_CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

    void ExpectEvents(std::initializer_list<std::string> expected, int line)
    {
        Check(Events == std::vector<std::string>(expected), "event sequence", line);
        Events.clear();
    }

    void CheckLegacy()
    {
        LoginPool login("login");
        CharacterPool characters("characters");
        characters.openError = MissingDatabase;
        DatabaseLoader loader("fixture");
        loader.AddDatabase(login, "Login").AddDatabase(characters, "Character");
        LOADER_CHECK(loader.Load());
        LOADER_CHECK(login.connected && characters.connected);
        ExpectEvents({"open login", "open characters", "create characters", "open characters",
            "populate login", "populate characters", "update login", "update characters",
            "prepare login", "prepare characters"}, __LINE__);

        AutoSetup = false;
        CharacterPool missing("characters");
        missing.openError = MissingDatabase;
        DatabaseLoader noAutoSetup("fixture");
        noAutoSetup.AddDatabase(missing, "Character");
        LOADER_CHECK(!noAutoSetup.Load() && !missing.connected);
        ExpectEvents({"open characters"}, __LINE__);
        AutoSetup = true;
    }

    void CheckSuccessfulPreflight()
    {
        LoginPool login("login");
        CharacterPool characters("characters");
        DatabaseLoader loader("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, [&]
        {
            Events.emplace_back("check");
            return login.connected && characters.connected;
        });
        loader.AddDatabase(login, "Login").AddDatabase(characters, "Character");
        LOADER_CHECK(loader.Load());
        LOADER_CHECK(login.connected && characters.connected);
        ExpectEvents({"open login", "open characters", "check", "populate login", "populate characters",
            "update login", "update characters", "prepare login", "prepare characters"}, __LINE__);
        LOADER_CHECK(!loader.Load());
        ExpectEvents({}, __LINE__);
        LOADER_CHECK(login.connected && characters.connected);
    }

    void CheckRefusedPreflight()
    {
        for (bool throws : {false, true})
        {
            LoginPool login("login");
            CharacterPool characters("characters");
            DatabaseLoader loader("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, [throws]
            {
                Events.emplace_back("check");
                if (throws)
                    throw std::runtime_error("private fixture detail");
                return false;
            });
            loader.AddDatabase(login, "Login").AddDatabase(characters, "Character");
            Errors.clear();
            LOADER_CHECK(!loader.Load());
            LOADER_CHECK(!login.connected && !characters.connected);
            LOADER_CHECK(Errors == std::vector<std::string>{"Database pre-update check failed."});
            ExpectEvents({"open login", "open characters", "check", "close characters", "close login"}, __LINE__);
            LOADER_CHECK(!loader.Load());
            ExpectEvents({}, __LINE__);
        }
    }

    void CheckInvalidAndInterruptedPreflight()
    {
        LoginPool login("login");
        CharacterPool characters("characters");
        characters.openError = MissingDatabase;
        characters.partialOpen = true;
        DatabaseLoader empty("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, {});
        empty.AddDatabase(login, "Login");
        LOADER_CHECK(!empty.Load());
        ExpectEvents({}, __LINE__);

        DatabaseLoader loader("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, []
        {
            Events.emplace_back("check");
            return true;
        });
        loader.AddDatabase(login, "Login").AddDatabase(characters, "Character");
        LOADER_CHECK(!loader.Load());
        LOADER_CHECK(!login.connected && !characters.connected && characters.openError == MissingDatabase);
        ExpectEvents({"open login", "open characters", "close characters", "close login"}, __LINE__);
        LOADER_CHECK(!loader.Load());
        ExpectEvents({}, __LINE__);
    }

    void CheckDisabledUpdatesAndLaterFailure()
    {
        EnableUpdates = false;
        CharacterPool characters("characters");
        DatabaseLoader noUpdates("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, [&]
        {
            Events.emplace_back("check");
            return characters.connected;
        });
        noUpdates.AddDatabase(characters, "Character");
        LOADER_CHECK(noUpdates.Load());
        ExpectEvents({"open characters", "check", "prepare characters"}, __LINE__);
        EnableUpdates = true;

        LoginPool login("login");
        CharacterPool failing("characters");
        failing.updateSucceeds = false;
        DatabaseLoader updateFails("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, []
        {
            Events.emplace_back("check");
            return true;
        });
        updateFails.AddDatabase(login, "Login").AddDatabase(failing, "Character");
        LOADER_CHECK(!updateFails.Load());
        LOADER_CHECK(!login.connected && !failing.connected);
        ExpectEvents({"open login", "open characters", "check", "populate login", "populate characters",
            "update login", "update characters", "close characters", "close login"}, __LINE__);
        LOADER_CHECK(!updateFails.Load());
        ExpectEvents({}, __LINE__);
    }

    namespace Custody = PB59::Custody;

    Custody::StoreScope const StartupScope{27, 1, {54}};

    struct BootSession
    {
        Custody::GrantIsolation isolation = Custody::GrantIsolation::Accepted;
        bool begin = true;
        std::optional<std::uint64_t> stores = 1;
        std::optional<std::uint64_t> generation = 0;
        std::optional<std::uint64_t> unresolved = 0;
        bool finish = true;

        Custody::GrantIsolation CheckGrantIsolation(Custody::StoreScope const& scope) noexcept
        {
            Events.emplace_back("check grant isolation");
            LOADER_CHECK(scope == StartupScope);
            return isolation;
        }

        bool BeginReadOnlyAttested() noexcept
        {
            Events.emplace_back("snapshot");
            return begin;
        }

        std::optional<std::uint64_t> ReadInteger(std::string_view sql,
            std::span<Custody::Parameter const> params) noexcept
        {
            namespace Statement = Custody::Statement;
            if (sql == Statement::CountStores)
            {
                Events.emplace_back("count stores");
                LOADER_CHECK(params.empty());
                return stores;
            }
            if (sql == Statement::ReadStore)
            {
                Events.emplace_back("read store");
                std::array const expected{Custody::Parameter(StartupScope.installation),
                    Custody::Parameter(StartupScope.realm), Custody::Parameter(Custody::Format),
                    Custody::Parameter(StartupScope.epoch)};
                LOADER_CHECK(std::ranges::equal(params, expected));
                return generation;
            }
            LOADER_CHECK(sql == Statement::HasUnresolvedCustody && params.empty());
            Events.emplace_back("read custody");
            return unresolved;
        }

        bool FinishReadOnly() noexcept
        {
            Events.emplace_back("finish snapshot");
            return finish;
        }

        void Abandon() noexcept { Events.emplace_back("abandon snapshot"); }
    };

    void CheckCustodyBoot()
    {
        using Custody::BootStatus;
        using Custody::GrantIsolation;
        using namespace Custody::Statement;
        LOADER_CHECK(HasUnresolvedCustody.find("pb59_custody_active_owner") != std::string_view::npos);
        LOADER_CHECK(HasUnresolvedCustody.find("pb59_custody_active_item") != std::string_view::npos);
        LOADER_CHECK(HasUnresolvedCustody.find("kind = 1 AND cleared_at IS NULL") != std::string_view::npos);
        LOADER_CHECK(HasUnresolvedCustody.find("c.kind = 2 AND NOT EXISTS") != std::string_view::npos);

        struct TestCase
        {
            BootSession session;
            BootStatus expected;
            std::size_t readSteps;
            bool validScope = true;
        };
        std::array const cases{
            TestCase{{}, BootStatus::Unconfirmed, 0, false},
            TestCase{{.isolation = GrantIsolation::Unverified}, BootStatus::Unconfirmed, 1},
            TestCase{{.isolation = GrantIsolation::Refused}, BootStatus::Unconfirmed, 1},
            TestCase{{.begin = false}, BootStatus::Unconfirmed, 2},
            TestCase{{.stores = std::nullopt}, BootStatus::Unconfirmed, 3},
            TestCase{{.stores = 0}, BootStatus::Unconfirmed, 3},
            TestCase{{.stores = 2}, BootStatus::Unconfirmed, 3},
            TestCase{{.generation = std::nullopt}, BootStatus::Unconfirmed, 4},
            TestCase{{.unresolved = std::nullopt}, BootStatus::Unconfirmed, 5},
            TestCase{{.unresolved = 2}, BootStatus::Unconfirmed, 5},
            TestCase{{.finish = false}, BootStatus::Unconfirmed, 6},
            TestCase{{.unresolved = 1}, BootStatus::Unresolved, 6},
            TestCase{{}, BootStatus::Ready, 6},
            TestCase{{.generation = 29}, BootStatus::Ready, 6},
        };
        std::array<std::string, 6> const steps{
            "check grant isolation", "snapshot", "count stores", "read store", "read custody", "finish snapshot"};
        for (auto [session, expected, readSteps, validScope] : cases)
        {
            CharacterPool characters("characters");
            BootStatus actual = BootStatus::Unconfirmed;
            DatabaseLoader loader("fixture", DatabaseLoader::DATABASE_MASK_ALL, {}, [&]
            {
                actual = Custody::InspectBeforeUpdates(session, validScope ? StartupScope : Custody::StoreScope{});
                return actual == BootStatus::Ready;
            });
            loader.AddDatabase(characters, "Character");
            LOADER_CHECK(loader.Load() == (expected == BootStatus::Ready));
            LOADER_CHECK(actual == expected);
            LOADER_CHECK(characters.connected == (expected == BootStatus::Ready));

            std::vector<std::string> expectedEvents{"open characters"};
            expectedEvents.insert(expectedEvents.end(), steps.begin(), steps.begin() + readSteps);
            if (expected == BootStatus::Unconfirmed && validScope)
                expectedEvents.emplace_back("abandon snapshot");
            if (expected == BootStatus::Ready)
            {
                expectedEvents.emplace_back("populate characters");
                expectedEvents.emplace_back("update characters");
                expectedEvents.emplace_back("prepare characters");
            }
            else
                expectedEvents.emplace_back("close characters");
            LOADER_CHECK(Events == expectedEvents);
            Events.clear();
        }
    }
}

int main()
{
    CheckLegacy();
    CheckSuccessfulPreflight();
    CheckRefusedPreflight();
    CheckInvalidAndInterruptedPreflight();
    CheckDisabledUpdatesAndLaterFailure();
    CheckCustodyBoot();
    if (Failures)
        return 1;
    std::cout << Checks << " database loader preflight checks PASS\n";
}
