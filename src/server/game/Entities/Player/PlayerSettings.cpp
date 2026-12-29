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

#include "Player.h"
#include "PlrDialogueGate.h"
#include "StringConvert.h"
#include "Tokenize.h"
#include "CharacterDatabase.h"
#include "Config.h"
#include "AltProgressionObservationSql.h"
#include "PaidExpansionNewCharacterSql.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "ObjectAccessor.h"
#include "WorldSessionMgr.h"
#include "TC9Sidecar.h"
#include <ctime>

/*********************************************************/
/***              PLAYER SETTINGS SYSTEM               ***/
/*********************************************************/

namespace PlayerSettingsStore
{
    // Common helper: parse space-separated data string into PlayerSettingVector
    PlayerSettingVector ParseSettingsData(std::string const& data)
    {
        PlayerSettingVector result;
        std::vector<std::string_view> tokens = Acore::Tokenize(data, ' ', false);
        result.reserve(tokens.size());
        for (auto const& token : tokens)
        {
            if (token.empty())
                continue;
            if (auto parsed = Acore::StringTo<uint32>(token))
                result.emplace_back(*parsed);
        }
        return result;
    }

    // Common helper: serialize PlayerSettingVector to space-separated string
    std::string SerializeSettingsData(PlayerSettingVector const& settings)
    {
        if (settings.empty())
            return "";

        std::ostringstream data;
        data << settings[0].value << ' ';
        for (size_t i = 1; i < settings.size(); ++i)
            data << settings[i].value << ' ';
        return data.str();
    }

    static bool IsAltObservationSource(std::string const& source)
    {
        return source == "ip_alt_observed_boss" || source == "ip_alt_observed_quest";
    }

    // Fixed width and canonical original bytes. An invalid observation
    // remains untouched in SQL; it must never be re-created by a read.
    static bool IsCanonicalAltObservation(std::string const& data)
    {
        auto const parsed=ParseSettingsData(data);
        return parsed.size()==20 && parsed[0].value==1 && parsed[1].value!=0 &&
            SerializeSettingsData(parsed)==data;
    }

    // Avoid Core parser dropping malformed values and shifting slots into
    // apparently valid paid entitlements after the next normal character save.
    // Every unrelated settings source keeps the old permissive behaviour.
    static bool IsCanonicalPaidReceiptRow(std::string const& source, std::string const& data)
    {
        if (source != "ip_paid_expansion")
            return true;
        PlayerSettingVector const parsed = ParseSettingsData(data);
        return !parsed.empty() && SerializeSettingsData(parsed) == data;
    }

    // helper: load a single source row for a player and parse to vector
    static PlayerSettingVector LoadPlayerSettings(ObjectGuid::LowType playerLowGuid, std::string const& source, bool& unsafePaidRow,
        Acore::CharacterWriteOrdering::CharacterLoadLease const* writeLease=nullptr)
    {
        PlayerSettingVector result;
        unsafePaidRow = false;

        PreparedQueryResult dbRes;
        if (writeLease)
        {
            if (!CharacterDatabase.TryReadIdleCharacterSettings(writeLease->Token(),dbRes))
            {
                unsafePaidRow=true; // unavailable is not an empty settings row
                LOG_WARN("entities.player","Offline settings read unavailable for character {}",playerLowGuid);
                return result;
            }
        }
        else
        {
            CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
            stmt->SetData(0, playerLowGuid);
            dbRes=CharacterDatabase.Query(stmt);
        }
        if (!dbRes)
            return result;

        do
        {
            Field* fields = dbRes->Fetch();
            std::string rowSource = fields[0].Get<std::string>();
            if (rowSource != source)
                continue;

            std::string data = fields[1].Get<std::string>();
            if (!IsCanonicalPaidReceiptRow(rowSource, data))
            {
                unsafePaidRow = true;
                LOG_ERROR("entities.player", "Refusing offline settings update to malformed paid receipt row for character {}",
                    playerLowGuid);
                return result;
            }
            return ParseSettingsData(data);
        } while (dbRes->NextRow());

        return result;
    }

    void UpdateSetting(ObjectGuid::LowType playerLowGuid, std::string const& source, uint32 index, uint32 value)
    {
        if (!sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED) || IsAltObservationSource(source))
            return;

        // Experimental managed receipt is not an ordinary offline setting.
        // Until a durable writer adapter is installed, refuse this legacy
        // path when the experimental snapshot mode is configured.
        if (source == "ip_paid_expansion" &&
            sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot", false))
            return;

        // The standalone read-modify-write API has no Player-owned
        // snapshot. In experimental mode admit an offline producer BEFORE
        // its read; an online caller must instead use its owning Player.
        std::unique_ptr<Acore::CharacterWriteOrdering::CharacterLoadLease> writeLease;
        if (WorldSession::ProtectedWriteOwnershipEnabled())
        {
            auto guid=ObjectGuid::Create<HighGuid::Player>(playerLowGuid);
            if (!playerLowGuid || sToCloud9Sidecar->ClusterModeEnabled() ||
                !CharacterDatabase.HasSingleAsyncConnection() ||
                ObjectAccessor::FindConnectedPlayer(guid) ||
                sWorldSessionMgr->FindOfflineSessionForCharacterGUID(playerLowGuid) ||
                !Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(playerLowGuid,true))
            {
                LOG_WARN("entities.player","Offline settings writer unavailable for character {}",playerLowGuid);
                return;
            }
            writeLease=Acore::CharacterWriteOrdering::CharacterLoadLease::Acquire(playerLowGuid);
            if (!writeLease)
            {
                LOG_WARN("entities.player","Offline settings writer ownership refused for character {}",playerLowGuid);
                return;
            }
        }

        bool unsafePaidRow = false;
        PlayerSettingVector settings = LoadPlayerSettings(playerLowGuid, source, unsafePaidRow, writeLease.get());
        if (unsafePaidRow)
            return; // The original untrusted row must be preserved.
        size_t const requiredSize = static_cast<size_t>(index) + 1;
        if (settings.size() < requiredSize)
            settings.resize(requiredSize); // zero-initialized PlayerSetting::value

        settings[index].value = value;

        CharacterDatabasePreparedStatement* stmt = PlayerSettingsStore::PrepareReplaceStatement(playerLowGuid, source, settings);
        if (writeLease)
            stmt->BindCharacterWriteToken(writeLease->Token());
        CharacterDatabase.Execute(stmt);
    }
}

// Implementation of PrepareReplaceStatement
CharacterDatabasePreparedStatement* PlayerSettingsStore::PrepareReplaceStatement(ObjectGuid::LowType playerLowGuid, std::string const& source, PlayerSettingVector const& settings)
{
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_REP_CHAR_SETTINGS);
    stmt->SetData(0, playerLowGuid);
    stmt->SetData(1, source);
    stmt->SetData(2, SerializeSettingsData(settings));
    return stmt;
}

void Player::_LoadCharacterSettings(PreparedQueryResult result)
{
    m_charSettingsMap.clear();
    m_preserveMalformedPaidSettingsRow = false;
    m_preserveMalformedAltObservation = false;
    m_freshAltObservations.clear();
    m_altObservationSchemaChecked=false;
    m_altObservationSchemaPresent=false;
    m_loginPaidExpansionReceiptCaptured = false;
    m_loginPaidExpansionReceipt.clear();
    bool sawPaidExpansionReceipt = false;

    if (!sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED))
        return;

    if (!result)
        return;

    do
    {
        Field* fields = result->Fetch();
        std::string source = fields[0].Get<std::string>();
        std::string data = fields[1].Get<std::string>();

        // Capture only a single non-NULL bounded original row. Valid v1
        // needs at most 88 bytes (eight uint32 decimal fields and spaces).
        // A missing or oversized row is unknown, never a free entitlement.
        if (source == "ip_paid_expansion")
        {
            if (!sawPaidExpansionReceipt && !fields[1].IsNull() && data.size() <= 128)
            {
                m_loginPaidExpansionReceipt = data;
                m_loginPaidExpansionReceiptCaptured = true;
            }
            else
            {
                m_loginPaidExpansionReceipt.clear();
                m_loginPaidExpansionReceiptCaptured = false;
            }
            sawPaidExpansionReceipt = true;
        }

        if (PlayerSettingsStore::IsAltObservationSource(source) &&
            (fields[1].IsNull() || data.size()>220 || !PlayerSettingsStore::IsCanonicalAltObservation(data)))
        {
            m_preserveMalformedAltObservation = true;
            continue;
        }

        if (!PlayerSettingsStore::IsCanonicalPaidReceiptRow(source, data))
        {
            // Protect the missing cache entry from implicit GetPlayerSetting
            // creation, explicit UpdatePlayerSetting and ordinary autosaves.
            // No raw character/account settings are written to logs.
            m_preserveMalformedPaidSettingsRow = true;
            LOG_ERROR("entities.player", "Preserving malformed paid receipt row for character {}; repair required",
                GetGUID().GetCounter());
            continue;
        }

        PlayerSettingVector settings = PlayerSettingsStore::ParseSettingsData(data);
        m_charSettingsMap.emplace(std::move(source), std::move(settings));

    } while (result->NextRow());
}

bool Player::TryGetLoginPaidExpansionReceipt(std::string& raw) const
{
    raw.clear();
    if (!m_loginPaidExpansionReceiptCaptured ||
        !sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED))
        return false;
    raw = m_loginPaidExpansionReceipt;
    return true;
}

bool Player::TakePaidExpansionSnapshotReceipt(std::string& raw, bool& captured)
{
    raw.clear();
    captured = false;
    if (!m_paidExpansionSnapshotLoad || m_paidExpansionSnapshotReceiptTaken)
        return false;
    m_paidExpansionSnapshotReceiptTaken = true;
    captured = TryGetLoginPaidExpansionReceipt(raw);
    // True identifies the initial delivery even if the receipt is absent
    // or malformed. Never fall back to a later independent SELECT.
    return true;
}

bool Player::TryGetCachedPaidExpansionReceipt(std::string& raw) const
{
    raw.clear();
    if (m_preserveMalformedPaidSettingsRow ||
        !sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED))
        return false;
    auto const it = m_charSettingsMap.find("ip_paid_expansion");
    // This narrow read requires exactly eight existing slots. The IP
    // strict decoder separately checks version and flag/cost/time pairs.
    if (it == m_charSettingsMap.end() || it->second.size() != 8)
        return false;
    raw = PlayerSettingsStore::SerializeSettingsData(it->second);
    return !raw.empty();
}

bool Player::ReplaceCachedPaidExpansionReceipt(std::string const& expected,
    std::string const& replacement)
{
    std::string current;
    if (!HasPaidExpansionSnapshotLoad() || !TryGetCachedPaidExpansionReceipt(current) || current != expected ||
        replacement.size() > 88 || replacement == expected)
        return false;
    auto next = PlayerSettingsStore::ParseSettingsData(replacement);
    if (next.size() != 8 || PlayerSettingsStore::SerializeSettingsData(next) != replacement)
        return false;
    auto it = m_charSettingsMap.find("ip_paid_expansion");
    if (it == m_charSettingsMap.end())
        return false;
    it->second.swap(next);
    return true;
}

bool Player::RecordAltProgressionObservation(bool questEvent, uint8 stage, uint32 eventId)
{
    if (!HasPaidExpansionSnapshotLoad() || m_preserveMalformedAltObservation ||
        !sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable", false) ||
        !GetSession() || GetSession()->IsHeadless() || GetSession()->GetSecurity()!=SEC_PLAYER || IsGameMaster() ||
        !stage || stage>18 || !eventId || !GetQuestRewardStatus(66000u+stage))
        return false;
    uint32 const account=GetSession()->GetAccountId();
    if (!account) return false;
    // Keep this actual callback separately from loaded v1 settings. A
    // successful ordinary full save can then record evidence atomically
    // with the progression marker. This is still diagnostic, not authority.
    auto remember=[&]()
    {
        uint8 const kind=questEvent?1:0;
        for (auto const& event:m_freshAltObservations)
            if (event.stage==stage && event.kind==kind) return;
        auto const now=std::time(nullptr);
        if (now>0 && m_freshAltObservations.size()<36)
            m_freshAltObservations.push_back({account,stage,kind,eventId,static_cast<uint64>(now)});
    };
    std::string const source=questEvent ? "ip_alt_observed_quest" : "ip_alt_observed_boss";
    auto it=m_charSettingsMap.find(source);
    if (it==m_charSettingsMap.end())
    {
        PlayerSettingVector settings(20);
        settings[0].value=1;
        settings[1].value=account;
        settings[1u+stage].value=eventId;
        m_charSettingsMap.emplace(source,std::move(settings));
        remember();
        return true;
    }
    auto& settings=it->second;
    if (settings.size()!=20 || settings[0].value!=1 || settings[1].value!=account)
        return false;
    auto& stored=settings[1u+stage].value;
    if (stored && stored!=eventId) return false;
    stored=eventId;
    remember();
    return true;
}

bool Player::CaptureAltProgressionObservations(std::string& boss,std::string& quest) const
{
    boss.clear(); quest.clear();
    if (!HasPaidExpansionSnapshotLoad() || m_preserveMalformedAltObservation ||
        !sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED) || !GetSession()) return false;
    auto read=[&](char const* source,std::string& bytes)
    {
        auto it=m_charSettingsMap.find(source);
        if (it==m_charSettingsMap.end()) return true;
        auto const& v=it->second;
        if (v.size()!=20 || v[0].value!=1 || v[1].value!=GetSession()->GetAccountId()) return false;
        bytes=PlayerSettingsStore::SerializeSettingsData(v);
        return PlayerSettingsStore::IsCanonicalAltObservation(bytes);
    };
    if (!read("ip_alt_observed_boss",boss) || !read("ip_alt_observed_quest",quest))
    { boss.clear(); quest.clear(); return false; }
    return true;
}

PlayerSetting Player::PeekPlayerSetting(std::string const& source, uint32 index) const
{
    // Preserve the reserved-source and malformed paid-row protections.
    // Zero here means no readable cached setting, not durable entitlement proof.
    if (PlayerSettingsStore::IsAltObservationSource(source) ||
        (m_preserveMalformedPaidSettingsRow && source == "ip_paid_expansion"))
        return PlayerSetting(0);
    auto const it = m_charSettingsMap.find(source);
    if (it == m_charSettingsMap.end() || static_cast<size_t>(index) >= it->second.size())
        return PlayerSetting(0);
    return it->second[index];
}

PlayerSetting Player::GetPlayerSetting(std::string const& source, uint32 index)
{
    if (PlayerSettingsStore::IsAltObservationSource(source))
        return PlayerSetting(0); // Reserved, never implicitly create or expand.
    // Normally this read auto-creates a missing source via UpdatePlayerSetting.
    // Do not replace an intentionally skipped malformed paid DB row.
    if (m_preserveMalformedPaidSettingsRow && source == "ip_paid_expansion")
        return PlayerSetting(0);
    auto it = m_charSettingsMap.find(source);
    if (it == m_charSettingsMap.end() || static_cast<size_t>(index) >= it->second.size())
    {
        // Managed receipts are never implicitly commissioned or expanded.
        if (source == "ip_paid_expansion" && HasPaidExpansionSnapshotLoad())
            return PlayerSetting(0);
        UpdatePlayerSetting(source, index, 0);
        return m_charSettingsMap[source][index];
    }

    return it->second[index];
}

Player::ManagedSettingsSaveImage Player::CaptureManagedSettingsSave() const
{
    ManagedSettingsSaveImage image;
    image.enabled=sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED);
    image.preservePaid=m_preserveMalformedPaidSettingsRow;
    image.preserveObservation=m_preserveMalformedAltObservation;
    image.snapshot=HasPaidExpansionSnapshotLoad();
    for (auto const& [source,settings]:m_charSettingsMap)
        image.rows.emplace(source,PlayerSettingsStore::SerializeSettingsData(settings));
    for (auto const& event:m_freshAltObservations)
        image.fresh.push_back({event.account,event.stage,event.kind,event.id,event.observedAt});
    return image;
}

bool Player::PrepareManagedSettingsSave(CharacterDatabaseTransaction const& trans)
{
    if (!trans || _managedSettingsSave) return false;
    _managedSettingsSave=CaptureManagedSettingsSave();
    // Keep reserved-source and malformed receipt handling in the
    // original serializer; do not manufacture entitlement rows.
    _SavePlayerSettings(trans,false);
    return MatchesManagedSettingsSave();
}

bool Player::MatchesManagedSettingsSave() const
{
    return _managedSettingsSave && CaptureManagedSettingsSave()==*_managedSettingsSave;
}

void Player::AcknowledgeManagedSettingsSave()
{
    // Fresh diagnostic observations remain bounded and retained, just
    // as in the legacy serializer. This is not earned credit authority.
    _managedSettingsSave.reset();
}

void Player::_SavePlayerSettings(CharacterDatabaseTransaction trans,bool create)
{
    if (!sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED))
        return;

    // Creation only: same transaction as the new character. Never
    // initialize missing/malformed historical rows on ordinary saves.
    bool const seedUnpaidReceipt=create && GetSession() &&
        !GetSession()->IsHeadless() && GetSession()->GetSecurity()==SEC_PLAYER &&
        !m_preserveMalformedPaidSettingsRow &&
        sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) &&
        sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false) &&
        sConfigMgr->GetOption<bool>("IndividualProgression.Enable",true) &&
        sConfigMgr->GetOption<bool>("IndividualProgression.PaidExpansion.Enable",false);
    if (seedUnpaidReceipt && m_charSettingsMap.find("ip_paid_expansion")==m_charSettingsMap.end())
        (void)Acore::PaidExpansionNewCharacter::Append(trans,GetGUID().GetCounter());

    if (!m_freshAltObservations.empty() && HasPaidExpansionSnapshotLoad() &&
        !m_preserveMalformedAltObservation && GetSession() &&
        !GetSession()->IsHeadless() && GetSession()->GetSecurity()==SEC_PLAYER &&
        !IsGameMaster() &&
        sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false))
    {
        namespace O=Acore::AltProgressionObservation;
        // Only once per loaded Player with a fresh observation. If the
        // candidate schema is missing, preserve ordinary save behavior.
        if (!m_altObservationSchemaChecked)
        {
            m_altObservationSchemaPresent=O::SchemaPresent();
            m_altObservationSchemaChecked=true;
            if (!m_altObservationSchemaPresent)
                LOG_WARN("entities.player","Alt progression observation schema unavailable; evidence not recorded for character {}",GetGUID().GetCounter());
        }
        if (m_altObservationSchemaPresent)
            for (auto const& e:m_freshAltObservations)
                if (e.account==GetSession()->GetAccountId())
                    (void)O::Append(trans,{GetGUID().GetCounter(),e.account,e.stage,e.kind,e.id,e.observedAt});
        // Retain the bounded list: legacy SaveToDB has no exact commit
        // acknowledgement. Reappending is idempotent, not proof of success.
    }

    for (auto const& [source, settings] : m_charSettingsMap)
    {
        // The experimental snapshot's paid receipt is database-owned.
        // A normal full save must never REPLACE it from cached bytes.
        // All other sources, including Naxxramas custom settings, retain
        // their exact previous save behavior. Gold/quest fencing is separate.
        if (source == "ip_paid_expansion" &&
            (m_preserveMalformedPaidSettingsRow || HasPaidExpansionSnapshotLoad()))
            continue;
        // Pending milestone evidence may only be written by the ordered
        // full-save transaction with exact payload journal/readback.
        if (PlayerSettingsStore::IsAltObservationSource(source))
            continue;
        if (settings.empty())
            continue;

        CharacterDatabasePreparedStatement* stmt = PlayerSettingsStore::PrepareReplaceStatement(GetGUID().GetCounter(), source, settings);
        BindCharacterWriteToken(stmt);
        trans->Append(stmt);
    }
}

void Player::UpdatePlayerSetting(std::string const& source, uint32 index, uint32 value)
{
    if (PlayerSettingsStore::IsAltObservationSource(source)) return;
    if (source == "ip_paid_expansion" &&
        (m_preserveMalformedPaidSettingsRow || HasPaidExpansionSnapshotLoad()))
        return; // Managed receipt changes only through exact reconciliation.
    auto it = m_charSettingsMap.find(source);
    size_t const requiredSize = static_cast<size_t>(index) + 1;

    if (it == m_charSettingsMap.end())
    {
        // Settings not found, create new vector of appropriate size
        PlayerSettingVector settings(requiredSize); // default-initialized PlayerSetting
        settings[index].value = value;

        m_charSettingsMap.emplace(source, std::move(settings));
    }
    else
    {
        PlayerSettingVector& settings = it->second;
        if (settings.size() < requiredSize)
            settings.resize(requiredSize); // new elements default to zero

        settings[index].value = value;
    }
}

// Regional dialogue receipt is distinct from the trial reward and the parent blessing.
// A read never creates a setting row; previously accepted trials retain eligibility.
bool Player::HasPlrTrialDialogue(uint32 questId) const
{
    auto const bit = PlrDialogueGate::TrialBit(questId);
    if (!bit)
        return false;
    if (GetQuestRewardStatus(questId) || GetQuestStatus(questId) != QUEST_STATUS_NONE)
        return true;
    if (!sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED))
        return false;
    auto const it = m_charSettingsMap.find("naxx_plr_dialogue");
    return it != m_charSettingsMap.end() && !it->second.empty() &&
        PlrDialogueGate::IsUnlocked(it->second[0].value, questId);
}

bool Player::RecordPlrTrialDialogue(uint32 questId)
{
    auto const bit = PlrDialogueGate::TrialBit(questId);
    if (!bit || !sWorld->getBoolConfig(CONFIG_PLAYER_SETTINGS_ENABLED) ||
        getRace(true) != RACE_TAUREN || GetLevel() < 40 ||
        GetQuestStatus(91003) != QUEST_STATUS_INCOMPLETE || GetQuestRewardStatus(91003))
        return false;
    auto const it = m_charSettingsMap.find("naxx_plr_dialogue");
    auto const current = it != m_charSettingsMap.end() && !it->second.empty() ? it->second[0].value : 0u;
    if (!PlrDialogueGate::IsUnlocked(current, questId))
        UpdatePlayerSetting("naxx_plr_dialogue", 0, current | bit);
    return true;
}
