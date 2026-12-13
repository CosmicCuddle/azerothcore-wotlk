/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CoreFixtureState.h"
#include <cstdlib>
#include <iostream>

#define CHECK(expr)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(expr))                                                                                                   \
        {                                                                                                              \
            std::cerr << __LINE__ << ": " << #expr << '\n';                                                            \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)

int main()
{
    auto startup = std::make_shared<CatalogStartupSources>();
    fixtureStartup = startup;
    fixtureObjects.placement.emplace();
    fixtureObjects.acquisition.emplace();
    fixtureObjects.acquisition->ordinaryTrainerSpells.emplace();
    fixtureObjects.questEnders.emplace();
    CaptureCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());

    CatalogLoadStatus const completed{.bufferedRows = 0, .finished = true};
    RecordCatalogConditionLoad(completed);
    CaptureCatalogWorldSources();
    auto const empty = GetCatalogWorldSources();
    CHECK(empty && empty->startup == startup && empty->questEnders.empty());

    InvalidateCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());
    CHECK(empty->locations.size() == 2);
    fixtureObjects.invalidateWhileReading = true;
    CaptureCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());
    fixtureObjects.invalidateWhileReading = false;

    fixtureObjects.questEnders.reset();
    CaptureCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());
    fixtureObjects.questEnders.emplace();
    fixtureObjects.completeAccess = false;
    CaptureCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());
    fixtureObjects.completeAccess = true;
    fixtureDisables.complete = false;
    CaptureCatalogWorldSources();
    CHECK(!GetCatalogWorldSources());
    fixtureDisables.complete = true;

    startup->trainerBindings.push_back({21, 30, std::vector<uint32>{51}});
    startup->ordinaryVendorOffers.push_back({21, 71, 1, std::array<uint32, 5>{42}});
    fixtureObjects.trainer.spells.push_back({51, 5, 11, 75, {54, 0, 0}, 22});
    fixtureObjects.access.levelMin = 15;
    ProgressionRequirement const key{42, TEAM_NEUTRAL};
    fixtureObjects.access.items.push_back(&key);
    fixtureObjects.acquisition->items.push_back({71, 0, 0, 0, 0, 0, 0, {}});
    fixtureObjects.acquisition->spells.push_back({92, 0, CatalogSpellEffectKind::CreateItem, 71});
    CatalogQuestAcquisition quest{};
    quest.questId = 18;
    fixtureObjects.acquisition->quests.push_back(quest);
    fixtureConditions.vendor = fixtureConditions.quest = true;
    fixtureObjects.questEnders->push_back({18, 21, 0, CatalogQuestSourceKind::Creature});
    CaptureCatalogWorldSources();
    auto const current = GetCatalogWorldSources();
    CHECK(current && current != empty);
    CHECK(current->vendorRequirements[0].requiredCounts[0] == 3 && current->vendorRequirements[0].conditioned);
    CHECK(current->vendorRequirements[0].honor == 101 && current->vendorRequirements[0].arenaRating == 1600);
    CHECK(current->trainerRequirements[0].requiredAbilities[0] == 54 && current->trainerRequirements[0].rank == 75);
    CHECK(current->questEnders[0].questId == 18 && current->questsWithExtraConditions[0] == 18);
    CHECK(!current->locations[1].constrained && current->locations[1].minLevel == 15);
    CHECK(current->locations[1].personal.size() == 1);
    CHECK(current->locations[1].personal[0].fact == CatalogEntranceFact::Item &&
          current->locations[1].personal[0].team == CatalogEntranceTeam::All &&
          current->locations[1].personal[0].id == 42);
    InvalidateCatalogWorldSources();
    ProgressionRequirement const leader{77, TEAM_ALLIANCE, true};
    fixtureObjects.access.quests.push_back(&leader);
    CaptureCatalogWorldSources();
    auto const leaderOnly = GetCatalogWorldSources();
    CHECK(leaderOnly && leaderOnly->locations[1].constrained && leaderOnly->locations[1].personal.empty());
    CHECK(current->disabledLootItems == std::vector<uint32>{71});
    CHECK(current->disabledCraftSpells == std::vector<uint32>{92});

    InvalidateCatalogWorldVendorOffer(21, 99);
    CHECK(GetCatalogWorldSources() == leaderOnly);
    InvalidateCatalogWorldVendorOffer(21, 71);
    CHECK(!GetCatalogWorldSources());

    RecordCatalogConditionLoad({});
    CHECK(!GetCatalogWorldSources());
    CHECK(current->vendorRequirements[0].requiredCounts[0] == 3);
    std::cout << "World catalogue generation, condition receipts, and owned proof checks passed\n";
}
