/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 * Released under the GNU General Public License version 2 or any later version.
 */

#ifndef ACORE_CATALOG_ACQUISITION_H
#define ACORE_CATALOG_ACQUISITION_H

#include "CatalogLoadStatus.h"
#include "Define.h"
#include <array>
#include <optional>
#include <vector>

enum class CatalogSpellEffectKind : uint8
{
    CreateItem,
    CreateItem2,
    LearnSpell
};

struct CatalogSpellAcquisition
{
    uint32 spellId;
    uint8 effect;
    CatalogSpellEffectKind kind;
    uint32 targetId;
};

struct CatalogSkillAcquisition
{
    uint32 abilityId;
    uint32 skillId;
    uint32 spellId;
    uint32 method;
    uint32 minRank;
    uint32 raceMask;
    uint32 classMask;
    uint32 supersededBy;
    bool resolves;
};

struct CatalogItemSpell
{
    uint8 slot;
    int32 spellId;
    uint32 trigger;
    bool resolves;
};

struct CatalogItemAcquisition
{
    uint32 itemId;
    uint32 startsQuest;
    uint32 requiredSpell;
    uint32 requiredSkill;
    uint32 requiredSkillRank;
    uint32 requiredReputationFaction;
    uint32 requiredReputationRank;
    std::vector<CatalogItemSpell> spells;
};

enum class CatalogQuestSourceKind : uint8
{
    Creature,
    GameObject,
    Seasonal
};

struct CatalogQuestStarter
{
    uint32 questId;
    uint32 entry;
    uint32 poolId;
    CatalogQuestSourceKind kind;
};

struct CatalogQuestEvent
{
    uint32 questId;
    uint32 entry;
    uint32 eventId;
    CatalogQuestSourceKind kind;
};

struct CatalogQuestEventLoad
{
    CatalogLoadStatus status;
    std::vector<CatalogQuestEvent> links;
};

enum class CatalogQuestProvenance : uint8
{
    OrdinaryStarter,
    Event,
    Pool,
    Mixed,
    Unknown
};

struct CatalogQuestItem
{
    uint32 itemId;
    uint32 count;
    bool resolves;
};

struct CatalogQuestObjective
{
    int32 entry; // Native sign is retained: positive creature, negative gameobject.
    uint32 count;
};

struct CatalogQuestReputation
{
    uint32 factionId;
    std::optional<float> baseGain;
};

struct CatalogQuestAcquisition
{
    uint32 questId;
    CatalogQuestProvenance provenance;
    uint32 raceMask;
    uint32 classMask;
    uint32 minLevel;
    uint32 maxLevel;
    uint32 requiredSkill;
    uint32 requiredSkillRank;
    uint32 requiredMinFaction;
    int32 requiredMinStanding;
    uint32 requiredMaxFaction;
    int32 requiredMaxStanding;
    int32 previousQuest;
    uint32 nextQuest;
    int32 exclusiveGroup;
    uint32 breadcrumbFor;
    uint32 sourceSpell;
    uint32 flags;
    std::vector<int32> prerequisiteQuests;
    std::vector<uint32> prerequisiteChainQuests;
    bool requiresExplorationOrScript;
    bool disabled;
    bool repeatable;
    uint32 seasonalEventId;
    std::optional<uint32> rewardSpell; // Zero is no reward spell. An unresolved declared reward is unavailable.
    CatalogQuestItem grantedItem;
    std::vector<CatalogQuestItem> requiredItems;
    std::vector<CatalogQuestItem> fixedRewards;
    std::vector<CatalogQuestItem> choiceRewards;
    std::vector<CatalogQuestObjective> objectives;
    std::vector<CatalogQuestReputation> reputation;
};

struct CatalogKillReputationAward
{
    uint32 factionId;
    uint32 cap;
    float baseGain;
    bool teamAward;
};

struct CatalogKillReputation
{
    uint32 effectiveCreatureEntry;
    bool teamDependent;
    std::array<CatalogKillReputationAward, 2> awards;
};

struct CatalogOrdinaryTrainerSpell
{
    uint32 spawnId;
    uint32 creatureEntry;
    uint8 difficulty;
    uint32 trainerId;
    uint32 spellId;
};

struct CatalogAcquisition
{
    std::vector<CatalogSpellAcquisition> spells;
    std::vector<CatalogSkillAcquisition> skillSpells;
    std::optional<std::vector<CatalogOrdinaryTrainerSpell>> ordinaryTrainerSpells;
    std::vector<CatalogItemAcquisition> items;
    std::vector<CatalogQuestAcquisition> quests;
    std::vector<CatalogQuestStarter> questStarters;
    std::vector<CatalogQuestEvent> questEvents;
    std::vector<CatalogKillReputation> killReputation;
};

#endif
