/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#include "CatalogAcquisition.h"
#include "CatalogStartupSources.h"
#include "DBCStores.h"
#include "DisableMgr.h"
#include "GameEventMgr.h"
#include "ObjectMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
bool IsTeachItemSpell(uint32 spell)
{
    // Native special item-use wrappers learn the item template's second-slot spell.
    return spell == 483 || spell == 55884;
}

std::optional<float> DecodeQuestReputation(uint32 faction, int32 index, int32 overrideValue)
{
    if (!sFactionStore.LookupEntry(faction))
        return std::nullopt;
    if (overrideValue)
        return overrideValue / 100.f;

    auto const* row = sQuestFactionRewardStore.LookupEntry(index < 0 ? 2 : 1);
    uint32 const field = index < 0 ? uint32(-int64(index)) : uint32(index);
    if (!row || field >= std::size(row->QuestRewFactionValue))
        return std::nullopt;
    return static_cast<float>(row->QuestRewFactionValue[field]);
}

std::optional<uint32> CatalogQuestRewardSpell(Quest const& quest)
{
    uint32 const spell = quest.GetRewSpellCast() > 0 ? uint32(quest.GetRewSpellCast()) : quest.GetRewSpell();
    if (spell && !sSpellMgr->GetSpellInfo(spell))
        return std::nullopt;
    return spell;
}

CatalogQuestProvenance QuestProvenance(bool ordinary, bool event, bool pool)
{
    if (uint8(ordinary) + uint8(event) + uint8(pool) > 1)
        return CatalogQuestProvenance::Mixed;
    if (event)
        return CatalogQuestProvenance::Event;
    if (pool)
        return CatalogQuestProvenance::Pool;
    if (ordinary)
        return CatalogQuestProvenance::OrdinaryStarter;
    return CatalogQuestProvenance::Unknown;
}

std::optional<std::vector<CatalogOrdinaryTrainerSpell>> CopyOrdinaryTrainerSpells(ObjectMgr const& objects)
{
    auto const source = GetCatalogStartupSources();
    auto const placements = objects.CopyCatalogPlacements();
    if (!source || !placements || GetCatalogStartupSources() != source)
        return std::nullopt;

    std::unordered_set<uint32> ordinarySpawns;
    for (auto const& creature : placements->creatures)
        if (creature.placement.provenance == CatalogPlacementProvenance::Ordinary)
            ordinarySpawns.insert(creature.placement.spawnId);

    std::unordered_map<uint32, CreatureDefaultTrainerCatalogEntry const*> bindings;
    for (auto const& binding : source->trainerBindings)
        bindings.emplace(binding.creatureEntry, &binding);

    std::vector<CatalogOrdinaryTrainerSpell> spells;
    for (auto const& creature : placements->creatureLoot)
    {
        if (!(creature.npcFlags & UNIT_NPC_FLAG_TRAINER) || !ordinarySpawns.contains(creature.spawnId))
            continue;
        auto const binding = bindings.find(creature.spawnEntry);
        if (binding == bindings.end())
            continue;
        if (!binding->second->spellIds)
            return std::nullopt;
        for (uint32 spell : *binding->second->spellIds)
        {
            if (!sSpellMgr->GetSpellInfo(spell))
                return std::nullopt;
            spells.push_back(
                {creature.spawnId, creature.spawnEntry, creature.difficulty, binding->second->trainerId, spell});
        }
    }
    return spells;
}
} // namespace

std::optional<CatalogAcquisition> ObjectMgr::CopyCatalogAcquisition() const
{
    uint64 const spellGeneration = sSpellMgr->GetCatalogSpellGeneration();
    uint64 const dbcGeneration = GetCatalogAcquisitionDbcGeneration();
    if (!spellGeneration || !dbcGeneration || _catalogItemSpellGeneration != spellGeneration ||
        _catalogQuestSpellGeneration != spellGeneration || _catalogReputationDbcGeneration != dbcGeneration)
        return std::nullopt;
    for (auto const* receipt :
         {&_catalogItemTemplates, &_catalogQuestTemplates, &_catalogQuestAddons, &_catalogQuestStarterStatus[0],
          &_catalogQuestStarterStatus[1], &_catalogRepOnKill, &_catalogCreatureTemplates})
        if (!receipt->IsComplete())
            return std::nullopt;

    CatalogAcquisition snapshot;
    std::unordered_set<uint32> eventQuests;
    for (auto const& source : sGameEventMgr->GetCatalogQuestEvents())
    {
        if (!source.status.IsComplete())
            return std::nullopt;
        for (auto const& link : source.links)
        {
            if (!GetQuestTemplates().contains(link.questId))
                return std::nullopt;
            eventQuests.insert(link.questId);
            snapshot.questEvents.push_back(link);
        }
    }

    std::unordered_set<uint32> ordinaryQuests;
    std::unordered_set<uint32> pooledQuests;
    for (auto const& source : _catalogQuestStarters)
        for (auto const& link : source)
        {
            (link.poolId ? pooledQuests : ordinaryQuests).insert(link.questId);
            snapshot.questStarters.push_back(link);
        }

    auto const& items = *GetItemTemplateStore();
    for (uint32 spellId = 0; spellId < sSpellMgr->GetSpellInfoStoreSize(); ++spellId)
    {
        auto const* spell = sSpellMgr->GetSpellInfo(spellId);
        if (!spell)
            continue;
        for (auto const& effect : spell->GetEffects())
        {
            if (effect.Effect == SPELL_EFFECT_LEARN_SPELL && !IsTeachItemSpell(spellId) && effect.TriggerSpell &&
                sSpellMgr->GetSpellInfo(effect.TriggerSpell))
                snapshot.spells.push_back(
                    {spellId, effect.EffectIndex, CatalogSpellEffectKind::LearnSpell, effect.TriggerSpell});
            if (effect.ItemType && items.contains(effect.ItemType))
            {
                if (effect.Effect == SPELL_EFFECT_CREATE_ITEM)
                    snapshot.spells.push_back(
                        {spellId, effect.EffectIndex, CatalogSpellEffectKind::CreateItem, effect.ItemType});
                if (effect.Effect == SPELL_EFFECT_CREATE_ITEM_2 && !spell->IsLootCrafting())
                    snapshot.spells.push_back(
                        {spellId, effect.EffectIndex, CatalogSpellEffectKind::CreateItem2, effect.ItemType});
            }
        }
    }

    for (auto const* ability : sSkillLineAbilityStore)
    {
        if (ability->AcquireMethod != SKILL_LINE_ABILITY_LEARNED_ON_SKILL_VALUE &&
            ability->AcquireMethod != SKILL_LINE_ABILITY_LEARNED_ON_SKILL_LEARN)
            continue;
        snapshot.skillSpells.push_back(
            {ability->ID, ability->SkillLine, ability->Spell, ability->AcquireMethod, ability->MinSkillLineRank,
             ability->RaceMask, ability->ClassMask, ability->SupercededBySpell,
             sSkillLineStore.LookupEntry(ability->SkillLine) && sSpellMgr->GetSpellInfo(ability->Spell)});
    }

    snapshot.ordinaryTrainerSpells = CopyOrdinaryTrainerSpells(*this);
    for (auto const& [entry, item] : items)
    {
        CatalogItemAcquisition row{entry,
                                   item.StartQuest,
                                   item.RequiredSpell,
                                   item.RequiredSkill,
                                   item.RequiredSkillRank,
                                   item.RequiredReputationFaction,
                                   item.RequiredReputationRank,
                                   {}};
        for (uint8 slot = 0; slot < std::size(item.Spells); ++slot)
        {
            auto const& spell = item.Spells[slot];
            if (!spell.SpellId)
                continue;
            bool resolves = spell.SpellId > 0 && sSpellMgr->GetSpellInfo(spell.SpellId);
            if (spell.SpellTrigger == ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
                resolves &= slot == 1 && IsTeachItemSpell(item.Spells[0].SpellId) &&
                            item.Spells[0].SpellTrigger == ITEM_SPELLTRIGGER_ON_USE;
            row.spells.push_back({slot, spell.SpellId, spell.SpellTrigger, resolves});
        }
        snapshot.items.push_back(std::move(row));
    }

    auto const questItem = [&](uint32 entry, uint32 count)
    { return CatalogQuestItem{entry, count, entry && count && items.contains(entry)}; };
    for (auto const& [entry, quest] : GetQuestTemplates())
    {
        if (!quest)
            return std::nullopt;
        CatalogQuestAcquisition row{};
        row.questId = entry;
        row.seasonalEventId = quest->GetEventIdForQuest();
        row.provenance = QuestProvenance(ordinaryQuests.contains(entry),
                                         row.seasonalEventId || quest->IsSeasonal() || eventQuests.contains(entry),
                                         pooledQuests.contains(entry));
        row.raceMask = quest->GetAllowableRaces();
        row.classMask = quest->GetRequiredClasses();
        row.minLevel = quest->GetMinLevel();
        row.maxLevel = quest->GetMaxLevel();
        row.requiredSkill = quest->GetRequiredSkill();
        row.requiredSkillRank = quest->GetRequiredSkillValue();
        row.requiredMinFaction = quest->GetRequiredMinRepFaction();
        row.requiredMinStanding = quest->GetRequiredMinRepValue();
        row.requiredMaxFaction = quest->GetRequiredMaxRepFaction();
        row.requiredMaxStanding = quest->GetRequiredMaxRepValue();
        row.previousQuest = quest->GetPrevQuestId();
        row.nextQuest = quest->GetNextQuestId();
        row.exclusiveGroup = quest->GetExclusiveGroup();
        row.breadcrumbFor = quest->GetBreadcrumbForQuestId();
        row.prerequisiteQuests = quest->prevQuests;
        row.prerequisiteChainQuests = quest->prevChainQuests;
        row.sourceSpell = quest->GetSrcSpell();
        row.flags = quest->GetFlags();
        row.requiresExplorationOrScript = quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT);
        row.disabled = sDisableMgr->IsDisabledFor(DISABLE_TYPE_QUEST, entry, nullptr);
        row.repeatable = quest->IsRepeatable();
        row.rewardSpell = CatalogQuestRewardSpell(*quest);
        row.grantedItem = questItem(quest->GetSrcItemId(), quest->GetSrcItemCount());
        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredItemId[i])
                row.requiredItems.push_back(questItem(quest->RequiredItemId[i], quest->RequiredItemCount[i]));
        for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredNpcOrGo[i])
                row.objectives.push_back({quest->RequiredNpcOrGo[i], quest->RequiredNpcOrGoCount[i]});
        for (uint8 i = 0; i < QUEST_REWARDS_COUNT; ++i)
            if (quest->RewardItemId[i])
                row.fixedRewards.push_back(questItem(quest->RewardItemId[i], quest->RewardItemIdCount[i]));
        for (uint8 i = 0; i < QUEST_REWARD_CHOICES_COUNT; ++i)
            if (quest->RewardChoiceItemId[i])
                row.choiceRewards.push_back(questItem(quest->RewardChoiceItemId[i], quest->RewardChoiceItemCount[i]));
        for (uint8 i = 0; i < QUEST_REPUTATIONS_COUNT; ++i)
            if (uint32 const faction = quest->RewardFactionId[i])
                row.reputation.push_back({faction, DecodeQuestReputation(faction, quest->RewardFactionValueId[i],
                                                                         quest->RewardFactionValueIdOverride[i])});
        snapshot.quests.push_back(std::move(row));
    }

    for (auto const& [entry, creature] : *GetCreatureTemplates())
    {
        auto const* reputation = GetReputationOnKilEntry(entry);
        if (!reputation)
            continue;
        if (creature.Entry != entry || !std::isfinite(reputation->RepValue1) || !std::isfinite(reputation->RepValue2))
            return std::nullopt;
        snapshot.killReputation.push_back({entry,
                                           reputation->TeamDependent,
                                           {{{reputation->RepFaction1, reputation->ReputationMaxCap1,
                                              reputation->RepValue1, reputation->IsTeamAward1},
                                             {reputation->RepFaction2, reputation->ReputationMaxCap2,
                                              reputation->RepValue2, reputation->IsTeamAward2}}}});
    }
    if (snapshot.killReputation.size() != _repOnKillStore.size())
        return std::nullopt;

    std::ranges::sort(snapshot.items, {}, &CatalogItemAcquisition::itemId);
    std::ranges::sort(snapshot.quests, {}, &CatalogQuestAcquisition::questId);
    std::ranges::sort(snapshot.questEvents, {},
                      [](auto const& link) { return std::tuple{link.questId, link.kind, link.entry, link.eventId}; });
    std::ranges::sort(snapshot.questStarters, {},
                      [](auto const& link) { return std::tuple{link.questId, link.kind, link.entry, link.poolId}; });
    std::ranges::sort(snapshot.killReputation, {}, &CatalogKillReputation::effectiveCreatureEntry);
    return snapshot;
}
