#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace LoaderFixture
{
    inline std::vector<std::string> Events;
    inline std::vector<std::string> Errors;
    inline bool AutoSetup = true;
    inline bool EnableUpdates = true;
    inline constexpr std::uint32_t MissingDatabase = 1049;
}

struct LoaderFixtureConfig
{
    template<class T>
    T GetOption(std::string_view key, T fallback) const
    {
        if constexpr (std::is_same_v<T, bool>)
            if (key == "Updates.AutoSetup")
                return LoaderFixture::AutoSetup;
        if constexpr (std::is_same_v<T, std::uint32_t>)
            if (key == "Updates.EnableDatabases" && !LoaderFixture::EnableUpdates)
                return 0;
        return fallback;
    }
};

inline LoaderFixtureConfig LoaderConfig;
inline auto const* sConfigMgr = &LoaderConfig;

struct LoginDatabaseConnection {};
struct CharacterDatabaseConnection {};
struct WorldDatabaseConnection {};

template<class T>
class DatabaseWorkerPool
{
public:
    explicit DatabaseWorkerPool(std::string poolName) : name(std::move(poolName)) {}

    void SetConnectionInfo(std::string_view, std::uint8_t, std::uint8_t) {}

    std::uint32_t Open()
    {
        LoaderFixture::Events.push_back("open " + name);
        connected = !openError || partialOpen;
        return openError;
    }

    void Close()
    {
        LoaderFixture::Events.push_back("close " + name);
        connected = false;
    }

    bool PrepareStatements()
    {
        LoaderFixture::Events.push_back("prepare " + name);
        return connected;
    }

    std::string name;
    std::uint32_t openError = 0;
    bool connected = false;
    bool partialOpen = false;
    bool updateSucceeds = true;
};

template<class T>
struct DBUpdater
{
    static bool IsEnabled(std::uint32_t flags) { return flags != 0; }

    static bool Create(DatabaseWorkerPool<T>& pool)
    {
        LoaderFixture::Events.push_back("create " + pool.name);
        pool.openError = 0;
        return true;
    }

    static bool Populate(DatabaseWorkerPool<T>& pool)
    {
        LoaderFixture::Events.push_back("populate " + pool.name);
        return pool.connected;
    }

    static bool Update(DatabaseWorkerPool<T>& pool, std::string_view)
    {
        LoaderFixture::Events.push_back("update " + pool.name);
        return pool.connected && pool.updateSucceeds;
    }
};

inline void FixtureLogError(std::string_view, std::string_view message, auto const&...)
{
    LoaderFixture::Errors.emplace_back(message);
}
