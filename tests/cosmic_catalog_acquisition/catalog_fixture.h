#pragma once

#include "CatalogAcquisition.h"
#include "CatalogPlacements.h"
#include <memory>
#include <unordered_map>
#include <unordered_set>

constexpr uint8 QUEST_ITEM_OBJECTIVES_COUNT = 6, QUEST_OBJECTIVES_COUNT = 4, QUEST_REWARDS_COUNT = 4,
    QUEST_REWARD_CHOICES_COUNT = 6, QUEST_REPUTATIONS_COUNT = 5;
enum : uint32
{
    SPELL_EFFECT_CREATE_ITEM = 24, SPELL_EFFECT_LEARN_SPELL = 36, SPELL_EFFECT_CREATE_ITEM_2 = 157,
    SKILL_LINE_ABILITY_LEARNED_ON_SKILL_VALUE = 1, SKILL_LINE_ABILITY_LEARNED_ON_SKILL_LEARN = 2,
    UNIT_NPC_FLAG_TRAINER = 16, ITEM_SPELLTRIGGER_LEARN_SPELL_ID = 6, ITEM_SPELLTRIGGER_ON_USE = 0,
    QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT = 2, DISABLE_TYPE_QUEST = 1
};

template <typename Map>
auto Lookup(Map const& values, uint32 key) -> typename Map::mapped_type const*
{
    auto const found = values.find(key);
    return found == values.end() ? nullptr : &found->second;
}

template <typename Entry>
struct DbcStore : std::unordered_map<uint32, Entry>
{
    auto const* LookupEntry(uint32 id) const { return Lookup(*this, id); }
};

struct QuestFactionRewEntry { int32 QuestRewFactionValue[10]{}; };
struct SkillLineAbilityEntry { uint32 ID, SkillLine, Spell, AcquireMethod, MinSkillLineRank, RaceMask, ClassMask, SupercededBySpell; };
inline DbcStore<int> sFactionStore, sSkillLineStore;
inline DbcStore<QuestFactionRewEntry> sQuestFactionRewardStore;
inline std::vector<SkillLineAbilityEntry const*> sSkillLineAbilityStore;
inline uint64 dbcGeneration = 1;
inline uint64 GetCatalogAcquisitionDbcGeneration() { return dbcGeneration; }

struct SpellEffectInfo
{
    uint8 EffectIndex;
    uint32 Effect;
    uint32 ItemType;
    uint32 TriggerSpell;
};

struct SpellInfo
{
    std::vector<SpellEffectInfo> effects;
    bool lootCrafting = false;
    auto const& GetEffects() const { return effects; }
    bool IsLootCrafting() const { return lootCrafting; }
};

struct SpellMgr
{
    std::unordered_map<uint32, SpellInfo> spells;
    uint64 generation = 5;
    uint64 GetCatalogSpellGeneration() const { return generation; }
    uint32 GetSpellInfoStoreSize() const { return 600; }
    auto const* GetSpellInfo(uint32 id) const { return Lookup(spells, id); }
};
inline SpellMgr spellMgr;
inline auto* sSpellMgr = &spellMgr;

struct DisableMgr
{
    std::unordered_set<uint32> quests;
    bool IsDisabledFor(uint32, uint32 id, void const*) const { return quests.contains(id); }
};
inline DisableMgr disableMgr;
inline auto* sDisableMgr = &disableMgr;

struct ItemTemplate
{
    uint32 StartQuest = 0, RequiredSpell = 0, RequiredSkill = 0, RequiredSkillRank = 0;
    uint32 RequiredReputationFaction = 0, RequiredReputationRank = 0;
    struct { int32 SpellId; uint32 SpellTrigger; } Spells[5]{};
};

struct Quest
{
    uint32 RequiredItemId[QUEST_ITEM_OBJECTIVES_COUNT]{}, RequiredItemCount[QUEST_ITEM_OBJECTIVES_COUNT]{};
    int32 RequiredNpcOrGo[QUEST_OBJECTIVES_COUNT]{};
    uint32 RequiredNpcOrGoCount[QUEST_OBJECTIVES_COUNT]{};
    uint32 RewardItemId[QUEST_REWARDS_COUNT]{}, RewardItemIdCount[QUEST_REWARDS_COUNT]{};
    uint32 RewardChoiceItemId[QUEST_REWARD_CHOICES_COUNT]{}, RewardChoiceItemCount[QUEST_REWARD_CHOICES_COUNT]{};
    uint32 RewardFactionId[QUEST_REPUTATIONS_COUNT]{};
    int32 RewardFactionValueId[QUEST_REPUTATIONS_COUNT]{}, RewardFactionValueIdOverride[QUEST_REPUTATIONS_COUNT]{};
    std::vector<int32> prevQuests{-90};
    std::vector<uint32> prevChainQuests{91};
    bool seasonal = false, scripted = false, repeatable = false;
    uint32 event = 0, displaySpell = 0;
    int32 castSpell = 0;

    bool IsSeasonal() const { return seasonal; }
    bool HasSpecialFlag(uint32) const { return scripted; }
    bool IsRepeatable() const { return repeatable; }
    uint32 GetEventIdForQuest() const { return event; }
    uint32 GetRewSpell() const { return displaySpell; }
    int32 GetRewSpellCast() const { return castSpell; }

#define QUEST_GETTER(type, name, value) type name() const { return value; }
    QUEST_GETTER(uint32, GetAllowableRaces, 4)
    QUEST_GETTER(uint32, GetRequiredClasses, 8)
    QUEST_GETTER(uint32, GetMinLevel, 12)
    QUEST_GETTER(uint32, GetMaxLevel, 15)
    QUEST_GETTER(uint32, GetRequiredSkill, 2)
    QUEST_GETTER(uint32, GetRequiredSkillValue, 75)
    QUEST_GETTER(uint32, GetRequiredMinRepFaction, 7)
    QUEST_GETTER(int32, GetRequiredMinRepValue, -100)
    QUEST_GETTER(uint32, GetRequiredMaxRepFaction, 8)
    QUEST_GETTER(int32, GetRequiredMaxRepValue, 500)
    QUEST_GETTER(int32, GetPrevQuestId, -90)
    QUEST_GETTER(uint32, GetNextQuestId, 100)
    QUEST_GETTER(int32, GetExclusiveGroup, -6)
    QUEST_GETTER(uint32, GetBreadcrumbForQuestId, 101)
    QUEST_GETTER(uint32, GetSrcSpell, 1)
    QUEST_GETTER(uint32, GetFlags, 512)
    QUEST_GETTER(uint32, GetSrcItemId, 10)
    QUEST_GETTER(uint32, GetSrcItemCount, 1)
#undef QUEST_GETTER
};

struct CreatureTemplate { uint32 Entry; };
struct ReputationOnKillEntry
{
    uint32 RepFaction1, RepFaction2, ReputationMaxCap1;
    float RepValue1;
    uint32 ReputationMaxCap2;
    float RepValue2;
    bool IsTeamAward1, IsTeamAward2, TeamDependent;
};

struct CreatureDefaultTrainerCatalogEntry
{
    uint32 creatureEntry, trainerId;
    std::optional<std::vector<uint32>> spellIds;
};

struct CatalogStartupSources { std::vector<CreatureDefaultTrainerCatalogEntry> trainerBindings; };
inline std::shared_ptr<CatalogStartupSources> startup;
inline auto GetCatalogStartupSources() { return startup; }

struct GameEventMgr
{
    std::array<CatalogQuestEventLoad, 3> events{};
    auto const& GetCatalogQuestEvents() const { return events; }
};
inline GameEventMgr gameEventMgr;
inline auto* sGameEventMgr = &gameEventMgr;

struct ObjectMgr
{
    std::optional<CatalogAcquisition> CopyCatalogAcquisition() const;
    CatalogLoadStatus _catalogItemTemplates, _catalogQuestTemplates, _catalogQuestAddons, _catalogRepOnKill,
        _catalogCreatureTemplates;
    std::array<CatalogLoadStatus, 2> _catalogQuestStarterStatus;
    std::array<std::vector<CatalogQuestStarter>, 2> _catalogQuestStarters;
    uint64 _catalogItemSpellGeneration = 0, _catalogQuestSpellGeneration = 0, _catalogReputationDbcGeneration = 0;
    std::unordered_map<uint32, ItemTemplate> items;
    std::unordered_map<uint32, Quest const*> quests;
    std::unordered_map<uint32, CreatureTemplate> creatures;
    std::unordered_map<uint32, ReputationOnKillEntry> _repOnKillStore;
    std::optional<CatalogPlacements> placement;

    auto const* GetItemTemplateStore() const { return &items; }
    auto const& GetQuestTemplates() const { return quests; }
    auto const* GetCreatureTemplates() const { return &creatures; }
    auto const* GetReputationOnKilEntry(uint32 id) const { return Lookup(_repOnKillStore, id); }
    auto CopyCatalogPlacements() const { return placement; }
};
