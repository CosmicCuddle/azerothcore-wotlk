/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogWorldSources.h"
#include "ConditionMgr.h"
#include "DBCStores.h"
#include "DisableMgr.h"
#include "Player.h"
#include "Trainer.h"
#include "World.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace
{
struct WorldCatalogState
{
    std::mutex mutex;
    std::shared_ptr<CatalogWorldSources const> published;
    CatalogLoadStatus conditions;
    uint64 generation = 0;
};

WorldCatalogState& CatalogState()
{
    static WorldCatalogState state;
    return state;
}
struct OrdinaryFactionAccess
{
    bool interact = false;
    bool attack = false;
};

OrdinaryFactionAccess ReadFactionAccess(CreatureTemplate const& creature)
{
    auto const* faction = sFactionTemplateStore.LookupEntry(creature.faction);
    if (!faction || (faction->factionFlags & FACTION_TEMPLATE_FLAG_ATTACK_PVP_ACTIVE_PLAYERS))
        return {};
    if (auto const* reputation = sFactionStore.LookupEntry(faction->faction);
        reputation && reputation->CanHaveReputation())
        return {};

    OrdinaryFactionAccess access{true, true};
    for (uint8 race = RACE_HUMAN; race <= RACE_TROLL; ++race)
    {
        auto const* raceInfo = sChrRacesStore.LookupEntry(race);
        auto const* playerFaction = raceInfo ? sFactionTemplateStore.LookupEntry(raceInfo->FactionID) : nullptr;
        if (!playerFaction)
            return {};
        auto const reaction = Unit::GetFactionReactionTo(faction, playerFaction);
        access.interact &= reaction >= REP_NEUTRAL;
        access.attack &= reaction <= REP_NEUTRAL && Unit::GetFactionReactionTo(playerFaction, faction) <= REP_NEUTRAL;
    }
    return access;
}

bool ReadPersonalEntranceRequirements(DungeonProgressionRequirements const& access,
                                      std::vector<CatalogEntranceRequirement>& requirements)
{
    auto const append = [&](auto const& rows, CatalogEntranceFact fact)
    {
        for (auto const* row : rows)
        {
            if (!row || !row->id || row->checkLeaderOnly)
                return false;
            CatalogEntranceTeam team;
            switch (row->faction)
            {
            case TEAM_NEUTRAL:
                team = CatalogEntranceTeam::All;
                break;
            case TEAM_ALLIANCE:
                team = CatalogEntranceTeam::Alliance;
                break;
            case TEAM_HORDE:
                team = CatalogEntranceTeam::Horde;
                break;
            default:
                return false;
            }
            requirements.push_back({fact, team, row->id});
        }
        return true;
    };
    return append(access.items, CatalogEntranceFact::Item) &&
           append(access.quests, CatalogEntranceFact::RewardedQuest) &&
           append(access.achievements, CatalogEntranceFact::Achievement);
}

bool CompleteRequirements(CatalogWorldSources& sources)
{
    for (auto& spawn : sources.placements.creatureLoot)
    {
        auto const* creature = sObjectMgr->GetCreatureTemplate(spawn.effectiveEntry);
        if (!creature)
            return false;
        spawn.visibilityConditioned =
            sConditionMgr->HasCatalogVisibilityCondition(false, spawn.spawnEntry, spawn.spawnId);
        // Allow simple NPC interactions. Personal ranks or conditional gossip need caller proof.
        auto const faction = ReadFactionAccess(*creature);
        spawn.factionUnrestricted = faction.interact;
        spawn.attackable = spawn.attackable && faction.attack;
        if (spawn.npcFlags & UNIT_NPC_FLAG_VENDOR)
        {
            auto const menus = sObjectMgr->GetGossipMenuItemsMapBounds(creature->GossipMenuId);
            spawn.vendorGossipUnrestricted = menus.first == menus.second;
        }
    }
    for (auto& spawn : sources.placements.gameObjects)
        spawn.visibilityConditioned =
            sConditionMgr->HasCatalogVisibilityCondition(true, spawn.entry, spawn.placement.spawnId);

    for (auto const& offer : sources.startup->ordinaryVendorOffers)
    {
        CatalogVendorRequirements row{offer.sellerEntry, offer.itemId, offer.extendedCostId};
        row.conditioned = !sConditionMgr->GetConditionsForNpcVendorEvent(offer.sellerEntry, 0).empty() ||
                          !sConditionMgr->GetConditionsForNpcVendorEvent(offer.sellerEntry, offer.itemId).empty();
        if (offer.extendedCostId)
        {
            auto const* cost = sItemExtendedCostStore.LookupEntry(offer.extendedCostId);
            if (!cost)
                return false;
            std::ranges::copy(cost->reqitemcount, row.requiredCounts.begin());
            row.honor = cost->reqhonorpoints;
            row.arena = cost->reqarenapoints;
            row.arenaRating = cost->reqpersonalarenarating;
            row.arenaSlot = cost->reqarenaslot;
        }
        sources.vendorRequirements.push_back(row);
    }

    for (auto const& binding : sources.startup->trainerBindings)
    {
        auto const* trainer = sObjectMgr->GetTrainer(binding.creatureEntry);
        if (!trainer)
            return false;
        for (auto const& spell : trainer->GetSpells())
            sources.trainerRequirements.push_back({binding.creatureEntry, spell.SpellId,
                                                   uint32(trainer->GetTrainerType()), trainer->GetTrainerRequirement(),
                                                   spell.MoneyCost, spell.ReqSkillLine, spell.ReqSkillRank,
                                                   spell.ReqAbility, spell.ReqLevel});
    }

    for (auto const& item : sources.acquisition.items)
        if (sDisableMgr->HasCatalogDisable(DISABLE_TYPE_LOOT, item.itemId))
            sources.disabledLootItems.push_back(item.itemId);
    for (auto const& item : sources.acquisition.items)
        if (!CatalogHasPositiveItemLootRate(item.itemId))
            sources.zeroRateLootItems.push_back(item.itemId);
    for (auto const& spell : sources.acquisition.spells)
        if (sDisableMgr->HasCatalogDisable(DISABLE_TYPE_SPELL, spell.spellId) ||
            (spell.kind == CatalogSpellEffectKind::LearnSpell &&
             sDisableMgr->HasCatalogDisable(DISABLE_TYPE_SPELL, spell.targetId)))
            sources.disabledCraftSpells.push_back(spell.spellId);

    for (auto const& quest : sources.acquisition.quests)
    {
        auto const* definition = sObjectMgr->GetQuestTemplate(quest.questId);
        if (!definition)
            return false;
        if (definition->GetRepObjectiveFaction() || definition->GetRepObjectiveFaction2() ||
            definition->GetPlayersSlain() || definition->GetTimeAllowed() ||
            definition->HasSpecialFlag(QUEST_SPECIAL_FLAGS_CAST) || definition->HasFlag(QUEST_FLAGS_UNAVAILABLE) ||
            definition->GetSrcItemId() ||
            !sConditionMgr->GetConditionsForNotGroupedEntry(CONDITION_SOURCE_TYPE_QUEST_AVAILABLE, quest.questId)
                 .empty())
            sources.questsWithExtraConditions.push_back(quest.questId);
    }

    for (auto const* map : sMapStore)
    {
        for (uint8 difficulty = 0; difficulty < MAX_DIFFICULTY; ++difficulty)
        {
            bool const vanillaContinent = difficulty == 0 && (map->MapID == 0 || map->MapID == 1);
            if (!vanillaContinent && !GetMapDifficultyData(map->MapID, Difficulty(difficulty)))
                continue;
            auto const* access = sObjectMgr->GetAccessRequirement(map->MapID, Difficulty(difficulty));
            CatalogLocationRequirements location{map->MapID,
                                                 difficulty,
                                                 map->Expansion(),
                                                 map->IsRaid(),
                                                 map->IsDungeon(),
                                                 false,
                                                 uint8(access ? access->levelMin : 0),
                                                 uint8(access ? access->levelMax : 0)};
            location.constrained =
                sDisableMgr->IsDisabledFor(DISABLE_TYPE_MAP, map->MapID, nullptr, difficulty) ||
                (location.dungeon && !location.raid && !sObjectMgr->HasCatalogVanillaDungeonEntrance(location.map));
            if (access)
                location.constrained |=
                    access->reqItemLevel || !ReadPersonalEntranceRequirements(*access, location.personal);
            if (location.constrained)
                location.personal.clear();
            sources.locations.push_back(std::move(location));
        }
    }
    return true;
}

} // namespace

void InvalidateCatalogWorldSources()
{
    auto& state = CatalogState();
    std::lock_guard lock(state.mutex);
    ++state.generation;
    state.published.reset();
}

void InvalidateCatalogWorldVendorOffer(uint32 seller, uint32 item)
{
    auto& state = CatalogState();
    std::lock_guard lock(state.mutex);
    if (state.published && std::ranges::any_of(state.published->startup->ordinaryVendorOffers, [&](auto const& offer)
                                               { return offer.sellerEntry == seller && offer.itemId == item; }))
    {
        ++state.generation;
        state.published.reset();
    }
}

void RecordCatalogConditionLoad(CatalogLoadStatus const& receipt)
{
    auto& state = CatalogState();
    std::lock_guard lock(state.mutex);
    ++state.generation;
    state.published.reset();
    state.conditions = receipt;
}

void CaptureCatalogWorldSources()
{
    auto& state = CatalogState();
    uint64 generation;
    {
        std::lock_guard lock(state.mutex);
        if (!state.conditions.IsComplete())
            return;
        generation = state.generation;
    }

    auto startup = GetCatalogStartupSources();
    if (!startup)
        return;
    auto placements = sObjectMgr->CopyCatalogPlacements();
    if (!placements)
        return;
    auto acquisition = sObjectMgr->CopyCatalogAcquisition();
    if (!acquisition || !acquisition->ordinaryTrainerSpells)
        return;
    auto questEnders = sObjectMgr->CopyCatalogQuestEnders();
    if (!questEnders || !sObjectMgr->HasCompleteCatalogMapRequirements() || !sDisableMgr->HasCompleteCatalogDisables())
        return;
    CatalogWorldSources sources{std::move(startup),
                                std::move(*placements),
                                std::move(*acquisition),
                                std::move(*questEnders),
                                {},
                                {},
                                {},
                                {},
                                {},
                                {}};
    if (!CompleteRequirements(sources))
        return;
    sources.referenceLootRate = sWorld->getRate(RATE_DROP_ITEM_REFERENCED_AMOUNT);
    sources.referenceRollEnabled = sWorld->getRate(RATE_DROP_ITEM_REFERENCED) > 0.0f;
    auto candidate = std::make_shared<CatalogWorldSources const>(std::move(sources));

    std::lock_guard lock(state.mutex);
    if (state.generation == generation)
        state.published = std::move(candidate);
}

std::shared_ptr<CatalogWorldSources const> GetCatalogWorldSources()
{
    auto& state = CatalogState();
    std::lock_guard lock(state.mutex);
    return state.published;
}
