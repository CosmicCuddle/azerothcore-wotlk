#include "catalog_fixture.h"
#include <cstdlib>
#include <iostream>
#include <limits>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " << #expr << '\n'; std::exit(1); } } while (false)

int main()
{
    ObjectMgr store;
    CHECK(!store.CopyCatalogAcquisition());
    CatalogLoadStatus const completed{.bufferedRows = 0, .finished = true};
    for (auto* status : {&store._catalogItemTemplates, &store._catalogQuestTemplates, &store._catalogQuestAddons,
            &store._catalogRepOnKill, &store._catalogCreatureTemplates, &store._catalogQuestStarterStatus[0],
            &store._catalogQuestStarterStatus[1]})
        *status = completed;
    store._catalogItemSpellGeneration = store._catalogQuestSpellGeneration = spellMgr.generation;
    store._catalogReputationDbcGeneration = dbcGeneration;
    for (auto& source : gameEventMgr.events)
        source.status = completed;
    auto empty = store.CopyCatalogAcquisition();
    CHECK(empty && empty->spells.empty() && !empty->ordinaryTrainerSpells);

    spellMgr.spells[1] = {{{0, SPELL_EFFECT_CREATE_ITEM, 10, 0},
                            {1, SPELL_EFFECT_LEARN_SPELL, 0, 2},
                            {2, SPELL_EFFECT_CREATE_ITEM, 99, 0}}};
    spellMgr.spells[2] = {{{0, SPELL_EFFECT_CREATE_ITEM_2, 10, 0},
                            {1, SPELL_EFFECT_LEARN_SPELL, 0, 99}}};
    spellMgr.spells[3] = {{{0, SPELL_EFFECT_CREATE_ITEM_2, 10, 0}}, true};
    spellMgr.spells[483] = {{{0, SPELL_EFFECT_LEARN_SPELL, 0, 2}}};
    store.items[10].RequiredReputationFaction = 7;
    store.items[10].RequiredReputationRank = 4;
    store.items[10].Spells[0] = {483, ITEM_SPELLTRIGGER_ON_USE};
    store.items[10].Spells[1] = {2, ITEM_SPELLTRIGGER_LEARN_SPELL_ID};
    store.items[11].Spells[1] = {2, ITEM_SPELLTRIGGER_LEARN_SPELL_ID};
    SkillLineAbilityEntry const skillValue{1, 6, 1, SKILL_LINE_ABILITY_LEARNED_ON_SKILL_VALUE, 90, 4, 8, 2};
    SkillLineAbilityEntry const skillLearn{2, 6, 99, SKILL_LINE_ABILITY_LEARNED_ON_SKILL_LEARN, 0, 0, 0, 0};
    SkillLineAbilityEntry const unsupported{3, 6, 1, 0, 0, 0, 0, 0};
    sSkillLineStore[6] = 1;
    sSkillLineAbilityStore = {&skillValue, &skillLearn, &unsupported};

    sFactionStore[7] = sFactionStore[8] = 1;
    sQuestFactionRewardStore[1].QuestRewFactionValue[2] = -10;
    sQuestFactionRewardStore[2].QuestRewFactionValue[2] = 25;
    Quest regular;
    regular.castSpell = 2;
    regular.displaySpell = 1;
    regular.RequiredNpcOrGo[0] = -55;
    regular.RequiredNpcOrGoCount[0] = 2;
    regular.RequiredItemId[0] = 10;
    regular.RequiredItemCount[0] = 3;
    regular.RewardItemId[0] = 10;
    regular.RewardItemIdCount[0] = 1;
    regular.RewardChoiceItemId[0] = 99;
    regular.RewardChoiceItemCount[0] = 2;
    regular.RewardFactionId[0] = regular.RewardFactionId[1] = regular.RewardFactionId[2] =
        regular.RewardFactionId[3] = 7;
    regular.RewardFactionId[4] = 9;
    regular.RewardFactionValueIdOverride[0] = 12345;
    regular.RewardFactionValueId[1] = -2;
    regular.RewardFactionValueId[2] = 2;
    regular.RewardFactionValueId[3] = std::numeric_limits<int32>::min();
    Quest holiday;
    holiday.event = 3;
    holiday.scripted = true;
    holiday.seasonal = true;
    holiday.displaySpell = 1;
    holiday.castSpell = -1;
    Quest mixed;
    mixed.castSpell = 99;
    mixed.displaySpell = 1;
    Quest pooled;
    Quest unknown;
    unknown.RewardFactionId[0] = 7;
    store.quests = {{1, &regular}, {2, &holiday}, {3, &mixed}, {4, &pooled}, {5, &unknown}};
    store._catalogQuestStarters[0] = {{1, 20, 0, CatalogQuestSourceKind::Creature},
        {3, 20, 0, CatalogQuestSourceKind::Creature}, {4, 20, 2, CatalogQuestSourceKind::Creature}};
    gameEventMgr.events[0].links = {{3, 20, 5, CatalogQuestSourceKind::Creature}};
    gameEventMgr.events[2].links = {{2, 0, 3, CatalogQuestSourceKind::Seasonal}};
    disableMgr.quests.insert(3);

    store.creatures[20] = {20};
    store.creatures[21] = {21};
    store._repOnKillStore[21] = {7, 8, 5, 3.5f, 4, -5.f, true, false, true};
    startup = std::make_shared<CatalogStartupSources>();
    startup->trainerBindings.push_back({20, 10, std::vector<uint32>{2}});
    store.placement.emplace();
    store.placement->creatures.push_back(
        {{30, 1, 1, 1, CatalogPlacementProvenance::Ordinary, {}}, {20, 0, 0}});
    store.placement->creatures.push_back(
        {{31, 1, 1, 1, CatalogPlacementProvenance::Event, {}}, {20, 0, 0}});
    store.placement->creatureLoot = {{30, 0, 20, 21, UNIT_NPC_FLAG_TRAINER, 0},
        {30, 1, 20, 21, 0, 0}, {31, 0, 20, 21, UNIT_NPC_FLAG_TRAINER, 0}};

    auto snapshot = store.CopyCatalogAcquisition();
    CHECK(snapshot && snapshot->spells.size() == 3);
    CHECK(snapshot->spells[0].kind == CatalogSpellEffectKind::CreateItem && snapshot->spells[0].targetId == 10);
    CHECK(snapshot->spells[1].kind == CatalogSpellEffectKind::LearnSpell && snapshot->spells[1].targetId == 2);
    CHECK(snapshot->spells[2].kind == CatalogSpellEffectKind::CreateItem2 && snapshot->spells[2].targetId == 10);
    CHECK(snapshot->skillSpells.size() == 2 && snapshot->skillSpells[0].resolves && !snapshot->skillSpells[1].resolves);
    CHECK(snapshot->ordinaryTrainerSpells && snapshot->ordinaryTrainerSpells->size() == 1 &&
        snapshot->ordinaryTrainerSpells->front().spellId == 2);
    CHECK(snapshot->items[0].requiredReputationFaction == 7 && snapshot->items[0].requiredReputationRank == 4);
    CHECK(snapshot->items[0].spells[1].resolves && !snapshot->items[1].spells[0].resolves);
    auto const& quest = snapshot->quests[0];
    CHECK(quest.provenance == CatalogQuestProvenance::OrdinaryStarter && quest.rewardSpell == 2);
    CHECK(quest.objectives[0].entry == -55 && quest.objectives[0].count == 2);
    CHECK(quest.requiredItems[0].count == 3 && quest.fixedRewards[0].resolves && !quest.choiceRewards[0].resolves);
    CHECK(quest.prerequisiteQuests == std::vector<int32>{-90} && quest.requiredMinStanding == -100);
    CHECK(quest.reputation.size() == 5);
    CHECK(quest.reputation[0].baseGain == 123.45f && quest.reputation[1].baseGain == 25.f &&
        quest.reputation[2].baseGain == -10.f && !quest.reputation[3].baseGain && !quest.reputation[4].baseGain);
    CHECK(snapshot->quests[1].provenance == CatalogQuestProvenance::Event && snapshot->quests[1].rewardSpell == 1 &&
        snapshot->quests[1].requiresExplorationOrScript);
    CHECK(snapshot->quests[2].provenance == CatalogQuestProvenance::Mixed && !snapshot->quests[2].rewardSpell &&
        snapshot->quests[2].disabled);
    CHECK(snapshot->quests[3].provenance == CatalogQuestProvenance::Pool &&
        snapshot->quests[4].provenance == CatalogQuestProvenance::Unknown &&
        snapshot->quests[4].reputation[0].baseGain == 0.f);
    CHECK(snapshot->killReputation.size() == 1 && snapshot->killReputation[0].effectiveCreatureEntry == 21 &&
        snapshot->killReputation[0].teamDependent && snapshot->killReputation[0].awards[0].teamAward &&
        snapshot->killReputation[0].awards[0].cap == 5 && snapshot->killReputation[0].awards[1].baseGain == -5.f);

    sQuestFactionRewardStore.erase(2);
    auto missingDbcRow = store.CopyCatalogAcquisition();
    CHECK(missingDbcRow && !missingDbcRow->quests[0].reputation[1].baseGain);
    gameEventMgr.events[2].status = {};
    CHECK(!store.CopyCatalogAcquisition());
    gameEventMgr.events[2].status = completed;
    ++spellMgr.generation;
    CHECK(!store.CopyCatalogAcquisition());
    --spellMgr.generation;
    ++dbcGeneration;
    CHECK(!store.CopyCatalogAcquisition());
    --dbcGeneration;
    store._catalogQuestAddons.rejectedRows = 1;
    CHECK(!store.CopyCatalogAcquisition());
    CHECK(snapshot->quests[0].reputation[1].baseGain == 25.f);
    std::cout << "Native catalog acquisition, reputation and generation checks passed\n";
}
