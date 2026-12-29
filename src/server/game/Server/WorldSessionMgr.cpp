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

#include "Chat.h"
#include "ChatPackets.h"
#include "RBAC.h"
#include "GameTime.h"
#include "Log.h"
#include "ManagedCharacterCoordinator.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "Metric.h"
#include "Player.h"
#include "World.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include <chrono>
#include <thread>

namespace
{
    thread_local WorldSessionMgr* activeWorldSessionUpdate=nullptr;
    class WorldSessionUpdateScope
    {
    public:
        explicit WorldSessionUpdateScope(WorldSessionMgr* manager) : _previous(activeWorldSessionUpdate)
        { activeWorldSessionUpdate=manager; }
        ~WorldSessionUpdateScope() { activeWorldSessionUpdate=_previous; }
        WorldSessionUpdateScope(WorldSessionUpdateScope const&)=delete;
        WorldSessionUpdateScope& operator=(WorldSessionUpdateScope const&)=delete;
    private:
        WorldSessionMgr* _previous;
    };
}

WorldSessionMgr* WorldSessionMgr::Instance()
{
    static WorldSessionMgr instance;
    return &instance;
}

WorldSessionMgr::WorldSessionMgr()
{
    _playerLimit = 0;
    _maxActiveSessionCount = 0;
    _maxQueuedSessionCount = 0;
    _playerCount = 0;
    _maxPlayerCount = 0;
    _stalePruneTimer = 0;
}

WorldSessionMgr::~WorldSessionMgr()
{
    ///- Empty the kicked session set
    while (!_sessions.empty())
    {
        // not remove from queue, prevent loading new sessions
        delete _sessions.begin()->second;
        _sessions.erase(_sessions.begin());
    }

    while (!_offlineSessions.empty())
    {
        delete _offlineSessions.begin()->second;
        _offlineSessions.erase(_offlineSessions.begin());
    }
}

/// Find a session by its id
WorldSession* WorldSessionMgr::FindSession(uint32 id) const
{
    SessionMap::const_iterator itr = _sessions.find(id);

    if (itr != _sessions.end())
        return itr->second;                                 // also can return nullptr for kicked session
    else
        return nullptr;
}

WorldSession* WorldSessionMgr::FindOfflineSession(uint32 id) const
{
    SessionMap::const_iterator itr = _offlineSessions.find(id);
    if (itr != _offlineSessions.end())
        return itr->second;
    else
        return nullptr;
}

WorldSession* WorldSessionMgr::FindOfflineSessionForCharacterGUID(ObjectGuid::LowType guidLow) const
{
    if (_offlineSessions.empty())
        return nullptr;

    for (SessionMap::const_iterator itr = _offlineSessions.begin(); itr != _offlineSessions.end(); ++itr)
        if (itr->second->GetGuidLow() == guidLow)
            return itr->second;

    return nullptr;
}

bool WorldSessionMgr::InitializeManagedCharacterCoordinator(uint64 dispatcherEpoch,bool startupRecoveryVerified)
{
    // Independent stopped-realm recovery and producer commissioning
    // remain required. Neither a caller's bool nor an empty active table
    // alone establishes safe startup. Do not initialize mid-session.
    if (activeWorldSessionUpdate!=this || !dispatcherEpoch || !startupRecoveryVerified || _managedCharacterCoordinator ||
        !_nativeAdmissionCoverage || !_nativeAutosaveCoverage || !_nativeFinalCoverage ||
        !_sessions.empty() || !_offlineSessions.empty() || !_addSessQueue.empty())
        return false;
    using Admission=Acore::CharacterWriteOrdering::ManagedCharacterAdmissionSql;
    if (!Admission::HasColdStartSchema()) return false;
    auto inventory=Admission::ReadStartupOwnerInventory();
    if (!inventory || !inventory->schemaPresent || !inventory->AllowsOrdinaryStartup()) return false;
    // The separate metadata/inventory reads above are deliberately
    // outside the one-read publication stamp window.
    auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!stamp) return false;
    auto clearance=Admission::ReadColdStartClearance();
    if (!clearance || clearance->GetRowCount()!=1 || clearance->GetFieldCount()!=1 ||
        clearance->Fetch()[0].IsNull() || clearance->Fetch()[0].Get<uint32>()!=1)
        return false;
    // Exactly one tracked raw SELECT between the idle observations.
    // A concurrent tracked publication invalidates the observation.
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(*stamp,changed);
    if (!gate.owns_lock() || !_sessions.empty() || !_offlineSessions.empty() || !_addSessQueue.empty())
        return false;
    _managedCharacterCoordinator=std::make_unique<Acore::CharacterWriteOrdering::ManagedCharacterCoordinator>(dispatcherEpoch);
    return true;
}

Acore::CharacterWriteOrdering::ManagedCharacterCoordinator* WorldSessionMgr::GetManagedCharacterCoordinator()
{
    if (activeWorldSessionUpdate!=this)
        return nullptr;
    return _managedCharacterCoordinator.get();
}

bool WorldSessionMgr::BlocksLegacyCharacterAdmission(uint32 account,uint32 guid) const
{
    if (!_managedCharacterCoordinator) return false;
    // All actual entry points below are world-manager-owned. A wrong
    // context must refuse rather than inspect mutable coordinator entries.
    if (activeWorldSessionUpdate!=this) return true;
    return _managedCharacterCoordinator->BlocksLegacyAdmission(account,guid);
}

void WorldSessionMgr::UpdateSessions(uint32 const diff)
{
    WorldSessionUpdateScope managedScope(this);
    // Once explicitly commissioned, progress outstanding operations even if
    // configuration changes or no sockets remain. Never recreate on reload.
    if (_managedCharacterCoordinator && !_managedCharacterCoordinator->Pump())
        LOG_ERROR("server.worldserver","Managed character coordinator pump refused; ownership retained for recovery");

    _stalePruneTimer += diff;
    if (_stalePruneTimer >= 10 * MINUTE * IN_MILLISECONDS)
    {
        _stalePruneTimer = 0;
        Seconds const now = GameTime::GetGameTime();

        // Drop play-history entries past the reset window so the map stays bounded even for
        // accounts that disconnect and never reconnect (login only erases their own entry).
        for (auto itr = _accountsPlayHistory.begin(); itr != _accountsPlayHistory.end();)
        {
            if ((now - itr->second.logoutTime) >= PLAY_TIME_LIMIT_FULL)
                itr = _accountsPlayHistory.erase(itr);
            else
                ++itr;
        }

        // Drop disconnect entries past the tolerance window so the map stays bounded on realms that never
        // reach PlayerLimit (HasRecentlyDisconnected only prunes _disconnects while the queue is active).
        time_t const tolerance = sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE);
        for (auto itr = _disconnects.begin(); itr != _disconnects.end();)
        {
            if ((now.count() - itr->second) >= tolerance)
                itr = _disconnects.erase(itr);
            else
                ++itr;
        }
    }

    {
        METRIC_DETAILED_NO_THRESHOLD_TIMER("world_update_time",
            METRIC_TAG("type", "Add sessions"),
            METRIC_TAG("parent_type", "Update sessions"));

        ///- Add new sessions
        WorldSession* sess = nullptr;
        while (_addSessQueue.next(sess))
        {
            AddSession_(sess);
        }
    }

    ///- Then send an update signal to remaining ones
    for (SessionMap::iterator itr = _sessions.begin(), next; itr != _sessions.end(); itr = next)
    {
        next = itr;
        ++next;

        ///- and remove not active sessions from the list
        WorldSession* pSession = itr->second;
        // A retained native final-save operation cannot fall into the
        // ordinary disconnect/replacement/delete path. Only the exact
        // verified retirement may release this retention.
        pSession->ObserveManagedFullSaveGameplayHold();
        if (pSession->PollManagedNativeAutosave() ||
            pSession->RetainManagedFinalLogoutForManager() ||
            pSession->RetainManagedNativeLifecycleForManager())
            continue;
        WorldSessionFilter updater(pSession);

        // pussywizard:
        if (pSession->HandleSocketClosed())
        {
            Seconds const now = GameTime::GetGameTime();

            if (pSession->IsAffectedByCAIS())
            {
                // a reconnect builds a fresh session and carries time from _accountsPlayHistory, so persist it
                // here at socket-close time rather than during offline cleanup (which runs ~60s later)
                AccountPlayHistory& history = _accountsPlayHistory[pSession->GetAccountId()];
                history.playedTime = pSession->GetConsecutivePlayTime(now);
                history.logoutTime = now;
            }

            if (!RemoveQueuedPlayer(pSession) && sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE))
                _disconnects[pSession->GetAccountId()] = now.count();
            _sessions.erase(itr);
            // there should be no offline session if current one is logged onto a character
            SessionMap::iterator iter;
            if ((iter = _offlineSessions.find(pSession->GetAccountId())) != _offlineSessions.end())
            {
                WorldSession* tmp = iter->second;
                _offlineSessions.erase(iter);
                delete tmp;
            }
            pSession->SetOfflineTime(now.count());
            _offlineSessions[pSession->GetAccountId()] = pSession;
            continue;
        }

        [[maybe_unused]] uint32 currentSessionId = itr->first;
        METRIC_DETAILED_TIMER("world_update_sessions_time", METRIC_TAG("account_id", std::to_string(currentSessionId)));

        if (!pSession->UpdateFromWorldManager(diff, updater))
        {
            // A socket may close in this update, including during native
            // hydration. Never delete the original retained owner.
            if (pSession->RetainManagedNativeLifecycleForManager()) continue;
            Seconds const now = GameTime::GetGameTime();

            if (pSession->IsAffectedByCAIS())
            {
                AccountPlayHistory& history = _accountsPlayHistory[pSession->GetAccountId()];
                history.playedTime = pSession->GetConsecutivePlayTime(now);
                history.logoutTime = now;
            }

            if (!RemoveQueuedPlayer(pSession) && sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE))
                _disconnects[pSession->GetAccountId()] = now.count();
            _sessions.erase(itr);
            delete pSession;
        }
    }

    // pussywizard:
    if (_offlineSessions.empty())
        return;
    uint32 currTime = GameTime::GetGameTime().count();
    for (SessionMap::iterator itr = _offlineSessions.begin(), next; itr != _offlineSessions.end(); itr = next)
    {
        next = itr;
        ++next;
        WorldSession* pSession = itr->second;
        pSession->ObserveManagedFullSaveGameplayHold();
        if (pSession->PollManagedNativeAutosave(true) ||
            pSession->RetainManagedFinalLogoutForManager() ||
            pSession->RetainManagedNativeLifecycleForManager(true))
            continue;
        // A session with a logout already running leaves when that countdown ends, so closing the client early
        // with EXIT NOW doesn't shorten it. A client crash (or sudden ALT+F4) waits out the full interval so a
        // dropped connection can be reclaimed.
        if (!pSession->GetPlayer() || pSession->IsKicked() || pSession->ShouldLogOut(currTime) ||
            pSession->GetOfflineTime() + sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE) < currTime)
        {
            _offlineSessions.erase(itr);
            delete pSession;
        }
    }
}

/// Remove a given session
bool WorldSessionMgr::KickSession(uint32 id)
{
    ///- Find the session, kick the user, but we can't delete session at this moment to prevent iterator invalidation
    SessionMap::const_iterator itr = _sessions.find(id);

    if (itr != _sessions.end() && itr->second)
    {
        if (itr->second->PlayerLoading())
            return false;

        itr->second->KickPlayer("KickSession", false);
    }

    return true;
}

/// Kick (and save) all players
void WorldSessionMgr::KickAll()
{
    _queuedPlayer.clear();                                 // prevent send queue update packet and login queued sessions

    // session not removed at kick and will removed in next update tick
    for (SessionMap::const_iterator itr = _sessions.begin(); itr != _sessions.end(); ++itr)
        itr->second->KickPlayer("KickAll sessions");

    // pussywizard: kick offline sessions
    for (SessionMap::const_iterator itr = _offlineSessions.begin(); itr != _offlineSessions.end(); ++itr)
        itr->second->KickPlayer("KickAll offline sessions");
}

// Shutdown-only continuation. Do not accept logins, execute arbitrary
// packet/query callbacks, recreate claims or replay uncertain purchases.
bool WorldSessionMgr::DrainManagedShutdown()
{
    WorldSessionUpdateScope managedScope(this);
    auto retained=[this]()
    {
        for (auto const* sessions : {&_sessions,&_offlineSessions})
            for (auto const& [account,session] : *sessions)
            {
                (void)account;
                if (session && session->HasManagedNativeLifecycle()) return true;
            }
        return false;
    };
    if (!_managedCharacterCoordinator) return !retained();
    auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    do
    {
        if (!_managedCharacterCoordinator->Pump()) return false;
        for (auto const* sessions : {&_sessions,&_offlineSessions})
            for (auto const& [account,session] : *sessions)
            {
                (void)account;
                if (!session || !session->HasManagedNativeLifecycle()) continue;
                // Cancel only unsubmitted admission through its existing
                // disconnected-owner check. Retained claims remain held.
                session->ObserveManagedFullSaveGameplayHold();
                if (session->PollManagedNativeAutosave(true)) continue;
                if (session->RetainManagedFinalLogoutForManager()) continue;
                (void)session->RetainManagedNativeLifecycleForManager(true);
            }
        if (!retained() && _managedCharacterCoordinator->HasNoRetainedEntries())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now()<deadline);
    LOG_ERROR("server.worldserver","Managed shutdown drain expired with retained ownership; stopped-realm recovery required");
    return false;
}

/// Kick (and save) all players with security level less `sec`
void WorldSessionMgr::KickAllLess(AccountTypes sec)
{
    // session not removed at kick and will removed in next update tick
    for (SessionMap::const_iterator itr = _sessions.begin(); itr != _sessions.end(); ++itr)
        if (itr->second->GetSecurity() < sec)
            itr->second->KickPlayer("KickAllLess");
}

void WorldSessionMgr::AddSession(WorldSession* session)
{
    _addSessQueue.add(session);
}

void WorldSessionMgr::AddQueuedPlayer(WorldSession* session)
{
    session->SetInQueue(true);
    _queuedPlayer.push_back(session);

    // The 1st SMSG_AUTH_RESPONSE needs to contain other info too.
    session->SendAuthResponse(AUTH_WAIT_QUEUE, false, GetQueuePos(session));
}

bool WorldSessionMgr::RemoveQueuedPlayer(WorldSession* session)
{
    uint32 sessions = GetActiveSessionCount();

    uint32 position = 1;
    Queue::iterator iter = _queuedPlayer.begin();

    // search to remove and count skipped positions
    bool found = false;

    for (; iter != _queuedPlayer.end(); ++iter, ++position)
    {
        if (*iter == session)
        {
            session->SetInQueue(false);
            session->ResetTimeOutTime(false);
            iter = _queuedPlayer.erase(iter);
            found = true;
            break;
        }
    }

    // if session not queued then it was an active session
    if (!found)
    {
        ASSERT(sessions > 0);
        --sessions;
    }

    // accept first in queue
    if ((!GetPlayerAmountLimit() || sessions < GetPlayerAmountLimit()) && !_queuedPlayer.empty())
    {
        WorldSession* pop_sess = _queuedPlayer.front();
        pop_sess->InitializeSession();
        _queuedPlayer.pop_front();

        // update iter to point first queued socket or end() if queue is empty now
        iter = _queuedPlayer.begin();
        position = 1;
    }

    // update queue position from iter to end()
    for (; iter != _queuedPlayer.end(); ++iter, ++position)
        (*iter)->SendAuthWaitQueue(position);

    return found;
}

int32 WorldSessionMgr::GetQueuePos(WorldSession* session)
{
    uint32 position = 1;

    for (Queue::const_iterator iter = _queuedPlayer.begin(); iter != _queuedPlayer.end(); ++iter, ++position)
        if ((*iter) == session)
            return position;

    return 0;
}

void WorldSessionMgr::AddSession_(WorldSession* session)
{
    ASSERT(session);

    // Do not destroy/replace a managed owner via the ordinary duplicate
    // login path. This remains enforced with the feature switch off.
    // No automatic takeover: retirement/recovery must release the entry.
    if (BlocksLegacyCharacterAdmission(session->GetAccountId()))
    {
        session->KickPlayer("Managed character ownership retained; reconnect requires recovery");
        delete session;
        return;
    }

    // Do not replace a connected controlled-relog session while its
    // final save is pending. This save-only lane does not charge gold.
    auto retainedSession=[](WorldSession* existing)
    {
        return existing && (existing->HasControlledRelogSavePending() || existing->HasManagedNativeLifecycle());
    };
    if (retainedSession(FindSession(session->GetAccountId())) ||
        retainedSession(FindOfflineSession(session->GetAccountId())))
    {
        session->KickPlayer("Protected character lifecycle retained");
        delete session;
        return;
    }

    // The exclusive purchase lane is not a managed coordinator owner.
    // Inspect existing attached buyers before duplicate login can kick or
    // destroy them. An absent experimental schema remains legacy-safe.
    auto retainedPurchase=[](WorldSession* existing)
    {
        auto* player=existing?existing->GetPlayer():nullptr;
        return player && !Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(
            player->GetGUID().GetCounter(),false);
    };
    if (retainedPurchase(FindSession(session->GetAccountId())) ||
        retainedPurchase(FindOfflineSession(session->GetAccountId())))
    {
        session->KickPlayer("Character purchase recovery required before replacing session");
        delete session;
        return;
    }

    // kick existing session with same account (if any)
    // if character on old session is being loaded, then return
    if (!KickSession(session->GetAccountId()))
    {
        session->KickPlayer("kick existing session with same account");
        delete session; // session not added yet in session list, so not listed in queue
        return;
    }

    SessionMap::const_iterator old = _sessions.find(session->GetAccountId());
    if (old != _sessions.end())
    {
        WorldSession* oldSession = old->second;

        if (!RemoveQueuedPlayer(oldSession) && sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE))
            _disconnects[session->GetAccountId()] = GameTime::GetGameTime().count();

        // don't allow resetting consecutive play time on double login to same account
        session->SetPreviousPlayedTime(old->second->GetConsecutivePlayTime(GameTime::GetGameTime()));

        // pussywizard:
        if (oldSession->HandleSocketClosed())
        {
            // there should be no offline session if current one is logged onto a character
            SessionMap::iterator iter;
            if ((iter = _offlineSessions.find(oldSession->GetAccountId())) != _offlineSessions.end())
            {
                WorldSession* tmp = iter->second;
                _offlineSessions.erase(iter);
                delete tmp;
            }
            oldSession->SetOfflineTime(GameTime::GetGameTime().count());
            _offlineSessions[oldSession->GetAccountId()] = oldSession;
        }
        else
            delete oldSession;
    }
    else
    {
        auto itr = _accountsPlayHistory.find(session->GetAccountId());
        if (itr != _accountsPlayHistory.end())
        {
            // carry consecutive play time only if the offline gap was under the reset window
            if ((GameTime::GetGameTime() - itr->second.logoutTime) < PLAY_TIME_LIMIT_FULL)
                session->SetPreviousPlayedTime(itr->second.playedTime);

            // entry consumed on login; erase so _accountsPlayHistory cannot grow unbounded
            _accountsPlayHistory.erase(itr);
        }
    }

    _sessions[session->GetAccountId()] = session;

    uint32 Sessions = GetActiveAndQueuedSessionCount();
    uint32 pLimit = GetPlayerAmountLimit();

    // don't count this session when checking player limit
    --Sessions;

    // Trial accounts do not get account-flag queue priority. RBAC_PERM_SKIP_QUEUE is still honored
    // since it can be granted intentionally to specific accounts.
    bool trialQueueRestricted = sWorld->getBoolConfig(CONFIG_TRIAL_RESTRICTION_QUEUE) && session->IsTrialAccount();
    bool canSkipQueue = session->HasPermission(rbac::RBAC_PERM_SKIP_QUEUE) || (!trialQueueRestricted && session->CanSkipQueue());

    if (pLimit > 0 && Sessions >= pLimit && !canSkipQueue && !HasRecentlyDisconnected(session))
    {
        AddQueuedPlayer(session);
        UpdateMaxSessionCounters();
        return;
    }

    session->InitializeSession();

    UpdateMaxSessionCounters();
}

bool WorldSessionMgr::HasRecentlyDisconnected(WorldSession* session)
{
    if (!session)
        return false;

    if (uint32 tolerance = sWorld->getIntConfig(CONFIG_INTERVAL_DISCONNECT_TOLERANCE))
    {
        for (DisconnectMap::iterator i = _disconnects.begin(); i != _disconnects.end();)
        {
            if ((GameTime::GetGameTime().count() - i->second) < tolerance)
            {
                if (i->first == session->GetAccountId())
                    return true;
                ++i;
            }
            else
                _disconnects.erase(i++);
        }
    }
    return false;
}

void WorldSessionMgr::UpdateMaxSessionCounters()
{
    _maxActiveSessionCount = std::max(_maxActiveSessionCount, uint32(_sessions.size() - _queuedPlayer.size()));
    _maxQueuedSessionCount = std::max(_maxQueuedSessionCount, uint32(_queuedPlayer.size()));
}

/// Send a packet to all players (except self if mentioned)
void WorldSessionMgr::SendGlobalMessage(WorldPacket const* packet, WorldSession* self, TeamId teamId)
{
    SessionMap::const_iterator itr;
    for (itr = _sessions.begin(); itr != _sessions.end(); ++itr)
    {
        if (itr->second &&
            itr->second->GetPlayer() &&
            itr->second->GetPlayer()->IsInWorld() &&
            itr->second != self &&
            (teamId == TEAM_NEUTRAL || itr->second->GetPlayer()->GetTeamId() == teamId))
        {
            itr->second->SendPacket(packet);
        }
    }
}

/// Send a packet to all GMs (except self if mentioned)
void WorldSessionMgr::SendGlobalGMMessage(WorldPacket const* packet, WorldSession* self, TeamId teamId)
{
    SessionMap::iterator itr;
    for (itr = _sessions.begin(); itr != _sessions.end(); ++itr)
    {
        if (itr->second &&
            itr->second->GetPlayer() &&
            itr->second->GetPlayer()->IsInWorld() &&
            itr->second != self &&
            itr->second->HasPermission(rbac::RBAC_PERM_RECEIVE_GLOBAL_GM_TEXTMESSAGE) &&
            (teamId == TEAM_NEUTRAL || itr->second->GetPlayer()->GetTeamId() == teamId))
        {
            itr->second->SendPacket(packet);
        }
    }
}

/// Send a server message to the user(s)
void WorldSessionMgr::SendServerMessage(ServerMessageType messageID, std::string stringParam /*= ""*/, Player* player /*= nullptr*/)
{
    WorldPackets::Chat::ChatServerMessage chatServerMessage;
    chatServerMessage.MessageID = int32(messageID);
    if (messageID <= SERVER_MSG_STRING)
        chatServerMessage.StringParam = stringParam;

    if (player)
        player->SendDirectMessage(chatServerMessage.Write());
    else
        SendGlobalMessage(chatServerMessage.Write());
}

void WorldSessionMgr::DoForAllOnlinePlayers(std::function<void(Player*)> exec)
{
    std::shared_lock lock(*HashMapHolder<Player>::GetLock());
    for (auto const& it : ObjectAccessor::GetPlayers())
    {
        if (Player* player = it.second)
        {
            if (!player->IsInWorld())
            {
                continue;
            }

            exec(player);
        }
    }
}
