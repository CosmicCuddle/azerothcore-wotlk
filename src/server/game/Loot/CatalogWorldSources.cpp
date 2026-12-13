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
bool CompleteRequirements(CatalogWorldSources& sources)
{
    for (auto const& offer : sources.startup->ordinaryVendorOffers)
    {
        CatalogVendorRequirements row{offer.sellerEntry, offer.itemId, offer.extendedCostId};
        row.conditioned = !sConditionMgr->GetConditionsForNpcVendorEvent(offer.sellerEntry, offer.itemId).empty();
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
            bool const constrained = sDisableMgr->IsDisabledFor(DISABLE_TYPE_MAP, map->MapID, nullptr, difficulty) ||
                                     (access && (access->reqItemLevel || !access->quests.empty() ||
                                                 !access->items.empty() || !access->achievements.empty()));
            sources.locations.push_back({map->MapID, difficulty, map->Expansion(), map->IsRaid(), map->IsDungeon(),
                                         constrained, uint8(access ? access->levelMin : 0),
                                         uint8(access ? access->levelMax : 0)});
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
