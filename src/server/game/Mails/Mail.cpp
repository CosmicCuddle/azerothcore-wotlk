/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "Mail.h"
#include "AuctionHouseMgr.h"
#include "BattlegroundMgr.h"
#include "CalendarMgr.h"
#include "CharacterCache.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Item.h"
#include "Log.h"
#include "MailMgr.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "World.h"
#include <limits>

MailSender::MailSender(Object* sender, MailStationery stationery) : m_stationery(stationery)
{
    switch (sender->GetTypeId())
    {
        case TYPEID_UNIT:
            m_messageType = MAIL_CREATURE;
            m_senderId = sender->GetEntry();
            break;
        case TYPEID_GAMEOBJECT:
            m_messageType = MAIL_GAMEOBJECT;
            m_senderId = sender->GetEntry();
            break;
        /*case TYPEID_ITEM:
            m_messageType = MAIL_ITEM;
            m_senderId = sender->GetEntry();
            break;*/
        case TYPEID_PLAYER:
            m_messageType = MAIL_NORMAL;
            m_senderId = sender->GetGUID().GetCounter();
            break;
        default:
            m_messageType = MAIL_NORMAL;
            m_senderId = 0;                                 // will show mail from not existed player
            LOG_ERROR("mail", "MailSender::MailSender - Mail have unexpected sender typeid ({})", sender->GetTypeId());
            break;
    }
}

MailSender::MailSender(CalendarEvent* sender)
    : m_messageType(MAIL_CALENDAR), m_senderId(sender->GetEventId()), m_stationery(MAIL_STATIONERY_DEFAULT) // what stationery we should use here?
{
}

MailSender::MailSender(AuctionEntry* sender)
    : m_messageType(MAIL_AUCTION), m_senderId(uint32(sender->GetHouseId())), m_stationery(MAIL_STATIONERY_AUCTION)
{
}

MailSender::MailSender(Player* sender)
{
    m_messageType = MAIL_NORMAL;
    m_stationery = sender->IsGameMaster() ? MAIL_STATIONERY_GM : MAIL_STATIONERY_DEFAULT;
    m_senderId = sender->GetGUID().GetCounter();
}

MailSender::MailSender(uint32 senderEntry)
{
    m_messageType = MAIL_CREATURE;
    m_senderId = senderEntry;
    m_stationery = MAIL_STATIONERY_DEFAULT;
}

MailReceiver::MailReceiver(Player* receiver) : m_receiver(receiver), m_receiver_lowguid(receiver->GetGUID().GetCounter())
{
}

MailReceiver::MailReceiver(Player* receiver, ObjectGuid::LowType receiver_lowguid) : m_receiver(receiver), m_receiver_lowguid(receiver_lowguid)
{
    ASSERT(!receiver || receiver->GetGUID().GetCounter() == receiver_lowguid);
}

MailDraft& MailDraft::AddItem(Item* item)
{
    m_items[item->GetGUID()] = item;
    return *this;
}

void MailDraft::prepareItems(Player* receiver, CharacterDatabaseTransaction trans)
{
    if (!m_mailTemplateId || !m_mailTemplateItemsNeed)
        return;

    m_mailTemplateItemsNeed = false;

    // The mail sent after turning in the quest The Wrath of Neptulon contains 100g
    // Only quest in the game up to BFA which sends raw gold through mail. So would just be overkill to introduce a new column in the database.
    if (m_mailTemplateId == 123)
    {
        m_money = 1000000;
    }

    Loot mailLoot;

    // can be empty
    mailLoot.FillLoot(m_mailTemplateId, LootTemplates_Mail, receiver, true, true);

    uint32 max_slot = mailLoot.GetMaxSlotInLootFor(receiver);
    for (uint32 i = 0; m_items.size() < MAX_MAIL_ITEMS && i < max_slot; ++i)
    {
        if (LootItem* lootitem = mailLoot.LootItemInSlot(i, receiver))
        {
            if (Item* item = Item::CreateItem(lootitem->itemid, lootitem->count, receiver))
            {
                item->SaveToDB(trans);                           // save for prevent lost at next mail load, if send fail then item will deleted
                AddItem(item);
            }
        }
    }
}

void MailDraft::deleteIncludedItems(CharacterDatabaseTransaction trans, bool inDB /*= false*/ )
{
    for (MailItemMap::iterator mailItemIter = m_items.begin(); mailItemIter != m_items.end(); ++mailItemIter)
    {
        Item* item = mailItemIter->second;

        if (inDB)
        {
            CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_ITEM_INSTANCE);
            stmt->SetData(0, item->GetGUID().GetCounter());
            trans->Append(stmt);
        }

        delete item;
    }

    m_items.clear();
}

void MailDraft::SendReturnToSender(uint32 /*sender_acc*/, ObjectGuid::LowType sender_guid, ObjectGuid::LowType receiver_guid, CharacterDatabaseTransaction trans)
{
    Player* receiver = ObjectAccessor::FindPlayerByLowGUID(receiver_guid);

    if (!receiver && !sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid(HighGuid::Player, receiver_guid)))
    {
        deleteIncludedItems(trans, true);
        return;
    }

    if (!m_items.empty())
    {
        // if item send to character at another account, then apply item delivery delay
        //needItemDelay = sender_acc != rc_account;

        // set owner to new receiver (to prevent delete item with sender char deleting)
        for (MailItemMap::iterator mailItemIter = m_items.begin(); mailItemIter != m_items.end(); ++mailItemIter)
        {
            Item* item = mailItemIter->second;
            item->SaveToDB(trans);                      // item not in inventory and can be save standalone
            // owner in data will set at mail receive and item extracting
            CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_UPD_ITEM_OWNER);
            stmt->SetData(0, receiver_guid);
            stmt->SetData(1, item->GetGUID().GetCounter());
            trans->Append(stmt);
        }
    }

    // xinef: WowWiki: "Return mail arrives immediately."

    // will delete item or place to receiver mail list
    SendMailTo(trans, MailReceiver(receiver, receiver_guid), MailSender(MAIL_NORMAL, sender_guid), MAIL_CHECK_MASK_RETURNED, 0);
}

// SQL construction is separate from mailbox publication. The ordinary
// SendMailTo path still calls this at its original position.
void MailDraft::AppendMailRows(CharacterDatabaseTransaction const& trans, MailReceiver const& receiver,
    MailSender const& sender, MailCheckMask checked, uint32 mailId, time_t deliverTime, time_t expireTime) const
{
    uint8 index = 0;
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_INS_MAIL);
    stmt->SetData(  index, mailId);
    stmt->SetData(++index, uint8(sender.GetMailMessageType()));
    stmt->SetData(++index, int8(sender.GetStationery()));
    stmt->SetData(++index, GetMailTemplateId());
    stmt->SetData(++index, sender.GetSenderId());
    stmt->SetData(++index, receiver.GetPlayerGUIDLow());
    stmt->SetData(++index, GetSubject());
    stmt->SetData(++index, GetBody());
    stmt->SetData(++index, !m_items.empty());
    stmt->SetData(++index, uint32(expireTime));
    stmt->SetData(++index, uint32(deliverTime));
    stmt->SetData(++index, m_money);
    stmt->SetData(++index, m_COD);
    stmt->SetData(++index, uint8(checked));
    trans->Append(stmt);

    for (MailItemMap::const_iterator mailItemIter = m_items.begin(); mailItemIter != m_items.end(); ++mailItemIter)
    {
        stmt = CharacterDatabase.GetPreparedStatement(CHAR_INS_MAIL_ITEM);
        stmt->SetData(0, mailId);
        stmt->SetData(1, mailItemIter->second->GetGUID().GetCounter());
        stmt->SetData(2, receiver.GetPlayerGUIDLow());
        trans->Append(stmt);
    }
}

bool MailDraft::AppendManagedChallengeRewardRows(CharacterDatabaseTransaction const& trans, ObjectGuid receiver,
    ObjectGuid::LowType itemGuid, uint32 entry, uint32 count, uint32 mailId,
    time_t deliverTime, time_t expireTime) const
{
    // Fixed existing Challenge reward mail. No templates, COD, money,
    // arbitrary attachments or hooks run in this append-only boundary.
    // A hook-mutated/suppressed reward must not be committed by the caller.
    if (!trans || !receiver.IsPlayer() || !receiver.GetCounter() || !itemGuid || !entry || !count ||
        !mailId || deliverTime<=0 || expireTime<=deliverTime ||
        static_cast<uint64>(expireTime)>std::numeric_limits<uint32>::max() ||
        m_mailTemplateId || m_mailTemplateItemsNeed || m_money || m_COD ||
        m_subject!="Challenge milestone reward" || m_body!="Your earned challenge reward." ||
        m_items.size()!=1)
        return false;
    auto const* item=m_items.begin()->second;
    if (!item || item->GetGUID()!=m_items.begin()->first || item->GetGUID().GetCounter()!=itemGuid ||
        item->GetEntry()!=entry || item->GetCount()!=count || item->GetOwnerGUID()!=receiver ||
        !item->AppendNewManagedRewardRow(trans))
        return false;
    AppendMailRows(trans,MailReceiver(receiver.GetCounter()),MailSender(uint32(34337)),
        MAIL_CHECK_MASK_COPIED,mailId,deliverTime,expireTime);
    return true; // rows staged only; no commit or client notification
}

uint32 MailDraft::ResolveExpirationDelay(MailSender const& sender, uint32 custom_expiration) const
{
    //expire time if COD 3 days, if no COD 30 days, if auction sale pending 1 hour
    uint32 expire_delay;

    // auction mail without any items and money
    if (sender.GetMailMessageType() == MAIL_AUCTION && m_items.empty() && !m_money)
        expire_delay = sWorld->getIntConfig(CONFIG_MAIL_DELIVERY_DELAY);
    // mail from battlemaster (rewardmarks) should last only one day
    else if (sender.GetMailMessageType() == MAIL_CREATURE && sBattlegroundMgr->GetBattleMasterBG(sender.GetSenderId()) != BATTLEGROUND_TYPE_NONE)
        expire_delay = DAY;
    // default case: expire time if COD 3 days, if no COD 30 days (or 90 days if sender is a game master)
    else if (m_COD)
        expire_delay = 3 * DAY;
    else if (custom_expiration > 0)
        expire_delay = custom_expiration * DAY;
    else
    {
        Player* pSender = ObjectAccessor::FindPlayerByLowGUID(sender.GetSenderId());
        expire_delay = pSender && pSender->GetSession()->GetSecurity() ? 90 * DAY : 30 * DAY;
    }

    return expire_delay;
}

bool MailDraft::CheckManagedChallengeRewardHook(Player* receiver, Item const& original, time_t deliverTime, time_t expireTime)
{
    auto sameAttachment=[&]()
    {
        return m_items.size()==1 && m_items.begin()->second==&original;
    };
    if (!receiver || deliverTime<=0 || expireTime<=deliverTime || !sameAttachment())
        return false;
    MailReceiver const target(receiver);
    MailSender const sender(uint32(34337));
    MailCheckMask checked=MAIL_CHECK_MASK_COPIED;
    uint32 delay=0, customExpiration=0;
    bool deleteItems=false, sendMail=true;
    sScriptMgr->OnBeforeMailDraftSendMailTo(this,target,sender,checked,delay,customExpiration,deleteItems,sendMail);
    // Do not execute the legacy deletion path or commit the claim
    // without its original mail. Modified delivery policies require
    // a reviewed typed plan; never silently discard a hook's change.
    if (!sendMail || deleteItems || checked!=MAIL_CHECK_MASK_COPIED || delay || customExpiration || !sameAttachment())
        return false;
    auto const now=GameTime::GetGameTime().count();
    auto const lifetime=ResolveExpirationDelay(sender,0);
    return deliverTime==now &&
        static_cast<uint64>(expireTime)-static_cast<uint64>(deliverTime)==lifetime;
}

void MailDraft::SendMailTo(CharacterDatabaseTransaction trans, MailReceiver const& receiver, MailSender const& sender, MailCheckMask checked, uint32 deliver_delay, uint32 custom_expiration, bool deleteMailItemsFromDB, bool sendMail)
{
    sScriptMgr->OnBeforeMailDraftSendMailTo(this, receiver, sender, checked, deliver_delay, custom_expiration, deleteMailItemsFromDB, sendMail);

    if (deleteMailItemsFromDB) // can be changed in the hook
        deleteIncludedItems(trans, true);

    if (!sendMail) // can be changed in the hook
        return;

    Player* pReceiver = receiver.GetPlayer();               // can be nullptr

    if (pReceiver)
        prepareItems(pReceiver, trans);                            // generate mail template items

    // Callers that only know the receiver's guid must still reach an online receiver's in-memory
    // mailbox, otherwise the mail is written to the database only and stays invisible (and
    // unannounced) until that character relogs
    if (!pReceiver)
        pReceiver = ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(receiver.GetPlayerGUIDLow()));

    uint32 mailId = sObjectMgr->GenerateMailID();

    time_t deliver_time = GameTime::GetGameTime().count() + deliver_delay;

    uint32 expire_delay = ResolveExpirationDelay(sender, custom_expiration);

    time_t expire_time = deliver_time + expire_delay;

    AppendMailRows(trans, receiver, sender, checked, mailId, deliver_time, expire_time);

    sMailMgr->OnMailSent(receiver.GetPlayerGUIDLow());

    // For online receiver update in game mail status and data
    if (pReceiver)
    {
        Mail* m = new Mail;
        m->messageID = mailId;
        m->mailTemplateId = GetMailTemplateId();
        m->subject = GetSubject();
        m->body = GetBody();
        m->money = GetMoney();
        m->COD = GetCOD();

        for (MailItemMap::const_iterator mailItemIter = m_items.begin(); mailItemIter != m_items.end(); ++mailItemIter)
        {
            Item* item = mailItemIter->second;
            m->AddItem(item->GetGUID().GetCounter(), item->GetEntry());
        }

        m->messageType = sender.GetMailMessageType();
        m->stationery = sender.GetStationery();
        m->sender = sender.GetSenderId();
        m->receiver = receiver.GetPlayerGUIDLow();
        m->expire_time = expire_time;
        m->deliver_time = deliver_time;
        m->checked = checked;
        m->state = MAIL_STATE_UNCHANGED;

        pReceiver->AddMail(m);                           // to insert new mail to beginning of maillist

        if (!m_items.empty())
        {
            for (MailItemMap::iterator mailItemIter = m_items.begin(); mailItemIter != m_items.end(); ++mailItemIter)
            {
                pReceiver->AddMItem(mailItemIter->second);
            }

            // The receiver owns the items now, so drop them from the draft without deleting them.
            // The offline path below does the same through deleteIncludedItems, and a draft reused
            // for another receiver must not attach them a second time
            m_items.clear();
        }

        // Announce last: the notification may push the inbox, which has to contain this mail already
        pReceiver->AddNewMailDeliverTime(deliver_time);
    }
    else if (!m_items.empty())
    {
        deleteIncludedItems(CharacterDatabaseTransaction(nullptr));
    }
}
