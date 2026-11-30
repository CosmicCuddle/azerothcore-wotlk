#include "DatabaseLoader.h"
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
}

int main()
{
    CheckLegacy();
    CheckSuccessfulPreflight();
    CheckRefusedPreflight();
    CheckInvalidAndInterruptedPreflight();
    CheckDisabledUpdatesAndLaterFailure();
    if (Failures)
        return 1;
    std::cout << Checks << " database loader preflight checks PASS\n";
}
