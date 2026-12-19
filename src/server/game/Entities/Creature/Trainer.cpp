/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by the
 * Free Software Foundation; either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "Trainer.h"
#include "Creature.h"
#include "Log.h"
#include <cmath>
#include "NPCPackets.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

namespace Trainer
{
    bool Spell::IsCastable() const
    {
        return sSpellMgr->AssertSpellInfo(SpellId)->HasEffect(SPELL_EFFECT_LEARN_SPELL);
    }

    Trainer::Trainer(uint32 trainerId, Type type, uint32 requirement, std::string greeting, std::vector<Spell> spells) : _trainerId(trainerId), _type(type), _requirement(requirement), _spells(std::move(spells))
    {
        _greeting[DEFAULT_LOCALE] = std::move(greeting);
    }

    void Trainer::SendSpells(Creature* npc, Player* player, LocaleConstant locale) const
    {
        float reputationDiscount = player->GetReputationPriceDiscount(npc);

        WorldPackets::NPC::TrainerList trainerList;
        trainerList.TrainerGUID = npc->GetGUID();
        trainerList.TrainerType = AsUnderlyingType(_type);
        trainerList.Greeting = GetGreeting(locale);
        trainerList.Spells.reserve(_spells.size());
        for (Spell const& trainerSpell : _spells)
        {
            if (!player->IsSpellFitByClassAndRace(trainerSpell.SpellId))
                continue;

            bool allowed = true;
            bool verifyDirectLearning = false;
            int32 moneyCost = 0;
            if (player->RequiresNativeNpcServicePricing())
            {
                double const effective = double(trainerSpell.MoneyCost) * reputationDiscount;
                float const native = trainerSpell.MoneyCost * reputationDiscount;
                if (!std::isfinite(effective) || effective < 0 || effective > MAX_MONEY_AMOUNT ||
                    !std::isfinite(native) || double(native) > MAX_MONEY_AMOUNT)
                    continue;
                moneyCost = static_cast<int32>(native);
            }
            else
                moneyCost = int32(trainerSpell.MoneyCost * reputationDiscount);
            sScriptMgr->OnPlayerModifyTrainerOffer(player, npc, trainerSpell.SpellId, trainerSpell.MoneyCost, false, allowed, moneyCost, verifyDirectLearning);
            if (!allowed)
                continue;

            SpellInfo const* trainerSpellInfo = sSpellMgr->AssertSpellInfo(trainerSpell.SpellId);

            bool primaryProfessionFirstRank = false;
            for (SpellEffectInfo const& spellEffectInfo : trainerSpellInfo->GetEffects())
            {
                if (!spellEffectInfo.IsEffect(SPELL_EFFECT_LEARN_SPELL))
                    continue;

                SpellInfo const* learnedSpellInfo = sSpellMgr->GetSpellInfo(spellEffectInfo.TriggerSpell);
                if (learnedSpellInfo && learnedSpellInfo->IsPrimaryProfessionFirstRank())
                    primaryProfessionFirstRank = true;
            }

            trainerList.Spells.emplace_back();
            WorldPackets::NPC::TrainerListSpell& trainerListSpell = trainerList.Spells.back();
            trainerListSpell.SpellID = trainerSpell.SpellId;
            trainerListSpell.Usable = AsUnderlyingType(GetSpellState(player, &trainerSpell));
            trainerListSpell.MoneyCost = moneyCost;
            trainerListSpell.PointCost[0] = 0; // spells don't cost talent points
            trainerListSpell.PointCost[1] = (primaryProfessionFirstRank ? 1 : 0);
            trainerListSpell.ReqLevel = trainerSpell.ReqLevel;
            trainerListSpell.ReqSkillLine = trainerSpell.ReqSkillLine;
            trainerListSpell.ReqSkillRank = trainerSpell.ReqSkillRank;
            std::copy(trainerSpell.ReqAbility.begin(), trainerSpell.ReqAbility.end(), trainerListSpell.ReqAbility.begin());
        }

        sScriptMgr->OnPlayerBeforeReceiveSpellListFromTrainer(player, npc, trainerList);

        // Apply final player-specific price to the offers that will actually
        // be sent. Never recreate an offer removed by an existing script.
        for (auto it = trainerList.Spells.begin(); it != trainerList.Spells.end();)
        {
            if (!sScriptMgr->OnPlayerFinalTrainerPrice(player, npc, AsUnderlyingType(_type),
                static_cast<uint32>(it->SpellID), it->MoneyCost))
                it = trainerList.Spells.erase(it);
            else
                ++it;
        }
        player->SendDirectMessage(trainerList.Write());
    }

    void Trainer::TeachSpell(Creature* npc, Player* player, uint32 spellId)
    {
        TeachSpellInternal(npc, player, spellId, nullptr);
    }

    bool Trainer::ResolvePayablePrice(Creature* npc, Player* player, Spell const* trainerSpell, int32& moneyCost, bool& verifyDirectLearning) const
    {
        float reputationDiscount = player->GetReputationPriceDiscount(npc);
        if (player->RequiresNativeNpcServicePricing())
        {
            double const effective = double(trainerSpell->MoneyCost) * reputationDiscount;
            if (!std::isfinite(effective) || effective < 0 || effective > MAX_MONEY_AMOUNT)
                return false;
            // Preserve native float rounding for valid offers; check the
            // actual float product as well before conversion.
            float const native = trainerSpell->MoneyCost * reputationDiscount;
            if (!std::isfinite(native) || double(native) > MAX_MONEY_AMOUNT)
                return false;
            moneyCost = static_cast<int32>(native);
        }
        else
            moneyCost = int32(trainerSpell->MoneyCost * reputationDiscount);
        bool allowed = true;
        verifyDirectLearning = false;
        uint32 const spellId = trainerSpell->SpellId;
        sScriptMgr->OnPlayerModifyTrainerOffer(player, npc, spellId, trainerSpell->MoneyCost, true, allowed, moneyCost, verifyDirectLearning);
        if (!allowed || (verifyDirectLearning && (moneyCost < 0 || trainerSpell->IsCastable() || player->HasSpell(spellId))))
            return false;
        return sScriptMgr->OnPlayerFinalTrainerPrice(player, npc, AsUnderlyingType(_type), spellId, moneyCost);
    }

    bool Trainer::QuotePayableSpell(Creature* npc, Player* player, uint32 spellId, uint32& copper) const
    {
        if (!npc || !player || player->GetNPCIfCanInteractWith(npc->GetGUID(), UNIT_NPC_FLAG_TRAINER) != npc ||
            !IsTrainerValidForPlayer(player))
            return false;
        auto const* spell = GetSpell(spellId);
        if (!spell || !CanTeachSpell(player, spell))
            return false;
        int32 cost = 0;
        bool direct = false;
        if (!ResolvePayablePrice(npc, player, spell, cost, direct) || cost < 0)
            return false;
        copper = static_cast<uint32>(cost);
        return true;
    }

    bool Trainer::TryTeachQuotedSpell(Creature* npc, Player* player, uint32 spellId, uint32 expectedCopper)
    {
        if (!npc || !player || player->GetNPCIfCanInteractWith(npc->GetGUID(), UNIT_NPC_FLAG_TRAINER) != npc)
            return false;
        return TeachSpellInternal(npc, player, spellId, &expectedCopper);
    }

    bool Trainer::TeachChallengeSpell(Creature* npc, Player* player, uint32 spellId, uint32 const* expectedCopper)
    {
        if (!npc || !player || player->m_confirmedTrainerPurchaseInProgress)
            return false;
        player->m_confirmedTrainerPurchaseInProgress = true;
        struct ResetGuard
        {
            bool& value;
            ~ResetGuard() { value = false; }
        } guard{player->m_confirmedTrainerPurchaseInProgress};

        ObjectGuid const npcGuid = npc->GetGUID();
        WorldSession const* const session = player->GetSession();
        auto const eligible = [&]()
        {
            return player->RequiresNativeNpcServicePricing() && session && player->GetSession() == session &&
                player->IsInWorld() && player->IsAlive() && !player->IsBeingTeleported() &&
                !session->IsLoggingOut() && player->GetNPCIfCanInteractWith(npcGuid, UNIT_NPC_FLAG_TRAINER) == npc;
        };
        auto fail = [&](FailReason reason)
        {
            if (player->GetNPCIfCanInteractWith(npcGuid, UNIT_NPC_FLAG_TRAINER) == npc)
                SendTeachFailure(npc, player, spellId, reason);
            return false;
        };
        auto const* offer = GetSpell(spellId);
        if (!eligible() || !offer || !IsTrainerValidForPlayer(player) || !CanTeachSpell(player, offer))
            return fail(FailReason::Unavailable);
        int32 moneyCost = 0;
        bool verifyDirect = false;
        if (!ResolvePayablePrice(npc, player, offer, moneyCost, verifyDirect) || moneyCost < 0 ||
            (expectedCopper && static_cast<uint32>(moneyCost) != *expectedCopper) || !eligible())
            return fail(FailReason::Unavailable);

        auto const* info = sSpellMgr->GetSpellInfo(spellId);
        if (!info)
            return fail(FailReason::Unavailable);
        bool const castable = offer->IsCastable();
        std::vector<uint32> taught;
        if (castable)
        {
            for (auto const& effect : info->GetEffects())
                if (effect.IsEffect(SPELL_EFFECT_LEARN_SPELL))
                {
                    if (!effect.TriggerSpell || !sSpellMgr->GetSpellInfo(effect.TriggerSpell))
                        return fail(FailReason::Unavailable);
                    taught.push_back(effect.TriggerSpell);
                }
            if (taught.empty())
                return fail(FailReason::Unavailable);
        }
        if (!player->HasEnoughMoney(moneyCost))
            return fail(FailReason::NotEnoughMoney);

        auto const stillQuoted = [&]()
        {
            int32 current = 0;
            bool direct = false;
            // The wrapper's existing root learning veto must run before
            // the debit. Individual taught spells retain their own hooks.
            if (!eligible() || (castable && !sScriptMgr->OnPlayerCanLearnSpell(player, spellId)) ||
                !eligible() || GetSpell(spellId) != offer || !IsTrainerValidForPlayer(player) ||
                !CanTeachSpell(player, offer) || !ResolvePayablePrice(npc, player, offer, current, direct))
                return false;
            return current == moneyCost && direct == verifyDirect && eligible();
        };
        uint32 const before = player->GetMoney();
        if (!player->TryDebitExactNpcServiceMoney(static_cast<uint32>(moneyCost), stillQuoted))
            return fail(FailReason::Unavailable);
        if (!eligible() || GetSpell(spellId) != offer || !CanTeachSpell(player, offer))
        {
            LOG_ERROR("entities.player", "Challenge trainer state changed after debit for {}; reconciliation required", player->GetGUID().ToString());
            return fail(FailReason::Unavailable);
        }

        bool delivered = false;
        if (!castable)
        {
            player->learnSpell(spellId, false);
            delivered = player->HasSpell(spellId);
            // Preserve the existing direct-learning failure refund contract
            // without a second mutable money hook or overwriting other changes.
            if (!delivered && verifyDirect)
            {
                if (player->GetMoney() == before - static_cast<uint32>(moneyCost))
                {
                    if (moneyCost)
                        player->SetMoney(before);
                    if (player->GetMoney() == before)
                        return fail(FailReason::Unavailable);
                }
            }
        }
        else
        {
            auto const result = player->CastSpell(player, spellId, true);
            delivered = result == SPELL_CAST_OK;
            for (uint32 learned : taught)
                delivered = delivered && player->HasSpell(learned);
        }
        if (!delivered || !eligible())
        {
            // A wrapper may already have granted some skills/spells. Do not
            // invent an automatic refund or claim an atomic learning receipt.
            LOG_ERROR("entities.player", "Challenge trainer delivery not verified for {} spell {}; reconciliation required", player->GetGUID().ToString(), spellId);
            return fail(FailReason::Unavailable);
        }

        npc->SendPlaySpellVisual(179);
        npc->SendPlaySpellImpact(player->GetGUID(), 362);
        SendTeachSucceeded(npc, player, spellId);
        sScriptMgr->OnPlayerAfterTrainSpell(player, npc, spellId);
        return true;
    }

    bool Trainer::TeachSpellInternal(Creature* npc, Player* player, uint32 spellId, uint32 const* expectedCopper)
    {
        if (player->m_confirmedTrainerPurchaseInProgress)
            return false;
        if (player->RequiresNativeNpcServicePricing())
            return TeachChallengeSpell(npc, player, spellId, expectedCopper);

        if (!IsTrainerValidForPlayer(player))
            return false;

        Spell const* trainerSpell = GetSpell(spellId);
        if (!trainerSpell)
        {
            SendTeachFailure(npc, player, spellId, FailReason::Unavailable);
            return false;
        }

        if (!CanTeachSpell(player, trainerSpell))
        {
            SendTeachFailure(npc, player, spellId, FailReason::NotEnoughSkill);
            return false;
        }

        int32 moneyCost = 0;
        bool verifyDirectLearning = false;
        if (!ResolvePayablePrice(npc, player, trainerSpell, moneyCost, verifyDirectLearning) ||
            (expectedCopper && (moneyCost < 0 || static_cast<uint32>(moneyCost) != *expectedCopper)))
        {
            SendTeachFailure(npc, player, spellId, FailReason::Unavailable);
            return false;
        }
        if (!player->HasEnoughMoney(moneyCost))
        {
            SendTeachFailure(npc, player, spellId, FailReason::NotEnoughMoney);
            return false;
        }

        player->ModifyMoney(-moneyCost);

        npc->SendPlaySpellVisual(179); // 53 SpellCastDirected
        npc->SendPlaySpellImpact(player->GetGUID(), 362); // 113 EmoteSalute

        // learn explicitly or cast explicitly. A cast puts each wrapped spell through learnSpell and
        // its hook, but also runs whatever else the entry does (a class mount steps the Riding skill),
        // so the entry itself is put to the hook first and a refusal skips the cast as a whole
        if (!trainerSpell->IsCastable())
            player->learnSpell(trainerSpell->SpellId, false);
        else if (sScriptMgr->OnPlayerCanLearnSpell(player, trainerSpell->SpellId))
            player->CastSpell(player, trainerSpell->SpellId, true);

        if (verifyDirectLearning && !player->HasSpell(spellId))
        {
            player->ModifyMoney(moneyCost);
            SendTeachFailure(npc, player, spellId, FailReason::Unavailable);
            return false;
        }

        SendTeachSucceeded(npc, player, spellId);

        sScriptMgr->OnPlayerAfterTrainSpell(player, npc, spellId);
        return true;
    }

    Spell const* Trainer::GetSpell(uint32 spellId) const
    {
        auto itr = std::find_if(_spells.begin(), _spells.end(), [spellId](Spell const& trainerSpell)
        {
            return trainerSpell.SpellId == spellId;
        });

        if (itr != _spells.end())
            return &(*itr);

        return nullptr;
    }

    bool Trainer::CanTeachSpell(Player const* player, Spell const* trainerSpell) const
    {
        SpellState state = GetSpellState(player, trainerSpell);
        if (state != SpellState::Available)
            return false;

        SpellInfo const* trainerSpellInfo = sSpellMgr->AssertSpellInfo(trainerSpell->SpellId);

        for (SpellEffectInfo const& spellEffectInfo : trainerSpellInfo->GetEffects())
        {
            if (!spellEffectInfo.IsEffect(SPELL_EFFECT_LEARN_SPELL))
                continue;

            SpellInfo const* learnedSpellInfo = sSpellMgr->GetSpellInfo(spellEffectInfo.TriggerSpell);
            if (learnedSpellInfo && learnedSpellInfo->IsPrimaryProfessionFirstRank() && !player->GetFreePrimaryProfessionPoints())
                return false;
        }

        return true;
    }

    SpellState Trainer::GetSpellState(Player const* player, Spell const* trainerSpell) const
    {
        SpellState state = GetDefaultSpellState(player, trainerSpell);
        sScriptMgr->OnPlayerGetTrainerSpellState(player, _trainerId, trainerSpell->SpellId, state);
        return state;
    }

    SpellState Trainer::GetDefaultSpellState(Player const* player, Spell const* trainerSpell) const
    {
        if (player->HasSpell(trainerSpell->SpellId))
            return SpellState::Known;

        // check race/class requirement
        if (!player->IsSpellFitByClassAndRace(trainerSpell->SpellId))
            return SpellState::Unavailable;

        // check skill requirement
        if (trainerSpell->ReqSkillLine && player->GetBaseSkillValue(trainerSpell->ReqSkillLine) < trainerSpell->ReqSkillRank)
            return SpellState::Unavailable;

        for (int32 reqAbility : trainerSpell->ReqAbility)
            if (reqAbility && !player->HasSpell(reqAbility))
                return SpellState::Unavailable;

        // check level requirement
        if (player->GetLevel() < trainerSpell->ReqLevel)
            return SpellState::Unavailable;

        // check ranks
        bool hasLearnSpellEffect = false;
        bool knowsAllLearnedSpells = true;
        for (SpellEffectInfo const& spellEffectInfo : sSpellMgr->AssertSpellInfo(trainerSpell->SpellId)->GetEffects())
        {
            if (!spellEffectInfo.IsEffect(SPELL_EFFECT_LEARN_SPELL))
                continue;

            hasLearnSpellEffect = true;
            if (!player->HasSpell(spellEffectInfo.TriggerSpell))
                knowsAllLearnedSpells = false;

            if (uint32 previousRankSpellId = sSpellMgr->GetPrevSpellInChain(spellEffectInfo.TriggerSpell))
                if (!player->HasSpell(previousRankSpellId))
                    return SpellState::Unavailable;
        }

        if (!hasLearnSpellEffect)
        {
            if (uint32 previousRankSpellId = sSpellMgr->GetPrevSpellInChain(trainerSpell->SpellId))
                if (!player->HasSpell(previousRankSpellId))
                    return SpellState::Unavailable;
        }
        else if (knowsAllLearnedSpells)
            return SpellState::Known;

        // check additional spell requirement
        for (auto const& requirePair : sSpellMgr->GetSpellsRequiredForSpellBounds(trainerSpell->SpellId))
            if (!player->HasSpell(requirePair.second))
                return SpellState::Unavailable;

        return SpellState::Available;
    }

    bool Trainer::IsTrainerValidForPlayer(Player const* player) const
    {
        if (!GetTrainerRequirement())
            return true;

        switch (GetTrainerType())
        {
            case Type::Class:
            case Type::Pet:
                // check class for class trainers
                return player->getClass() == GetTrainerRequirement();
            case Type::Mount:
                // check race for mount trainers
                return player->getRace() == GetTrainerRequirement();
            case Type::Tradeskill:
                // check spell for profession trainers
                return player->HasSpell(GetTrainerRequirement());
            default:
                break;
        }

        return true;
    }

    void Trainer::SendTeachFailure(Creature const* npc, Player const* player, uint32 spellId, FailReason reason) const
    {
        WorldPackets::NPC::TrainerBuyFailed trainerBuyFailed;
        trainerBuyFailed.TrainerGUID = npc->GetGUID();
        trainerBuyFailed.SpellID = spellId;
        trainerBuyFailed.TrainerFailedReason = AsUnderlyingType(reason);
        player->SendDirectMessage(trainerBuyFailed.Write());
    }

    void Trainer::SendTeachSucceeded(Creature const* npc, Player const* player, uint32 spellId) const
    {
        WorldPackets::NPC::TrainerBuySucceeded trainerBuySucceeded;
        trainerBuySucceeded.TrainerGUID = npc->GetGUID();
        trainerBuySucceeded.SpellID = spellId;
        player->SendDirectMessage(trainerBuySucceeded.Write());
    }

    std::string const& Trainer::GetGreeting(LocaleConstant locale) const
    {
        if (_greeting[locale].empty())
            return _greeting[DEFAULT_LOCALE];

        return _greeting[locale];
    }

    void Trainer::AddGreetingLocale(LocaleConstant locale, std::string greeting)
    {
        _greeting[locale] = std::move(greeting);
    }
}
