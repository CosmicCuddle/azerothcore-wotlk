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

/** \file
    \ingroup u2w
*/

#include "TC9Sidecar.h"
#include "WorldSession.h"
#include "AchievementMgr.h"
#include "ReputationMgr.h"
#include "WorldSessionMgr.h"
#include "CharacterOwnerCallbackContext.h"
#include "ManagedCharacterCoordinator.h"
#include "ManagedRepairQuotePrice.h"
#include "ExclusiveReferencePreference.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "Config.h"
#include "Creature.h"
#include <limits>
#include <cstdlib>
#include "AccountMgr.h"
#include "BattlegroundMgr.h"
#include "BanMgr.h"
#include "CharacterPackets.h"
#include "Common.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "GossipDef.h"
#include "Group.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "Hyperlinks.h"
#include "Item.h"
#include "Mail.h"
#include "MailMgr.h"
#include <sstream>
#include "Log.h"
#include "MapMgr.h"
#include "Metric.h"
#include "MiscPackets.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "OutdoorPvPMgr.h"
#include "PacketUtilities.h"
#include "Pet.h"
#include "Player.h"
#include "Realm.h"
#include "QueryHolder.h"
#include "ScriptMgr.h"
#include "SocialMgr.h"
#include "Transport.h"
#include "Tokenize.h"
#include "Vehicle.h"
#include "WardenWin.h"
#include "World.h"
#include "WorldGlobals.h"
#include "WorldPacket.h"
#include "WorldSocket.h"
#include "WorldState.h"
#include <zlib.h>

namespace
{
    std::string const DefaultPlayerName = "<none>";
}

bool MapSessionFilter::Process(WorldPacket* packet)
{
    ClientOpcodeHandler const* opHandle = opcodeTable[static_cast<OpcodeClient>(packet->GetOpcode())];

    //let's check if our has an anxiety disorder can be really processed in Map::Update()
    if (opHandle->ProcessingPlace == PROCESS_INPLACE)
        return true;

    //we do not process thread-unsafe packets
    if (opHandle->ProcessingPlace == PROCESS_THREADUNSAFE)
        return false;

    Player* player = m_pSession->GetPlayer();
    if (!player)
        return false;

    //in Map::Update() we do not process packets where player is not in world!
    return player->IsInWorld();
}

//we should process ALL packets when player is not in world/logged in
//OR packet handler is not thread-safe!
bool WorldSessionFilter::Process(WorldPacket* packet)
{
    ClientOpcodeHandler const* opHandle = opcodeTable[static_cast<OpcodeClient>(packet->GetOpcode())];

    //check if packet handler is supposed to be safe
    if (opHandle->ProcessingPlace == PROCESS_INPLACE)
        return true;

    //thread-unsafe packets should be processed in World::UpdateSessions()
    if (opHandle->ProcessingPlace == PROCESS_THREADUNSAFE)
        return true;

    //no player attached? -> our client! ^^
    Player* player = m_pSession->GetPlayer();
    if (!player)
        return true;

    //lets process all packets for non-in-the-world player
    return !player->IsInWorld();
}

/// WorldSession constructor
WorldSession::WorldSession(uint32 id, std::string&& name, uint32 accountFlags, std::shared_ptr<WorldSocket> sock, AccountTypes sec, uint8 expansion,
    time_t mute_time, LocaleConstant locale, uint32 recruiter, bool isARecruiter, bool skipQueue, uint32 TotalTime) :
    m_muteTime(mute_time),
    m_timeOutTime(0),
    AntiDOS(this),
    m_GUIDLow(0),
    _player(nullptr),
    m_Socket(sock),
    _security(sec),
    _skipQueue(skipQueue),
    _accountId(id),
    _RBACData(nullptr),
    _accountName(std::move(name)),
    _accountFlags(accountFlags),
    m_expansion(expansion),
    m_total_time(TotalTime),
    _lastUpdateTime(GameTime::GetGameTime()),
    _createTime(GameTime::GetGameTime()),
    _previousPlayTime(0),
    _logoutTime(0),
    m_inQueue(false),
    m_playerLoading(false),
    m_playerLogout(false),
    m_playerRecentlyLogout(false),
    m_playerSave(false),
    m_sessionDbcLocale(sWorld->GetAvailableDbcLocale(locale)),
    m_sessionDbLocaleIndex(locale),
    m_latency(0),
    m_TutorialsChanged(false),
    recruiterId(recruiter),
    isRecruiter(isARecruiter),
    m_currentVendorEntry(0),
    _calendarEventCreationCooldown(0),
    _addonMessageReceiveCount(0),
    _timeSyncClockDeltaQueue(6),
    _timeSyncClockDelta(0),
    _pendingTimeSyncRequests(),
    _orderCounter(0),
    _headless(!sock)
{
    memset(m_Tutorials, 0, sizeof(m_Tutorials));

    _offlineTime = 0;
    _kicked = false;

    _timeSyncNextCounter = 0;
    _timeSyncTimer = 0;

    if (sock)
    {
        m_Address = sock->GetRemoteIpAddress().to_string();
        ResetTimeOutTime(false);
        LoginDatabase.Execute("UPDATE account SET online = 1 WHERE id = {};", GetAccountId()); // One-time query
    }
    else
        m_Address = "headless";
}

/// WorldSession destructor
WorldSession::~WorldSession()
{
    // Destruction cannot safely defer a native logout: the original
    // Player/session must outlive its retained operation. This invariant
    // is never a normal shutdown mechanism or a recovery executor.
    if (HasManagedNativeLifecycle())
    {
        LOG_FATAL("server.worldserver","Refusing destruction of retained managed character session");
        std::_Exit(EXIT_FAILURE);
    }
    if (!_headless)
        LoginDatabase.Execute("UPDATE account SET totaltime = {} WHERE id = {}", GetTotalTime(), GetAccountId());

    ///- unload player if not unloaded
    if (_player)
        LogoutPlayer(true);

    /// - If have unclosed socket, close it
    if (m_Socket)
    {
        m_Socket->CloseSocket();
        m_Socket = nullptr;
    }

    delete _RBACData;

    ///- empty incoming packet queue
    WorldPacket* packet = nullptr;
    while (_recvQueue.next(packet))
        delete packet;

    if (!_headless)
        LoginDatabase.Execute("UPDATE account SET online = 0 WHERE id = {};", GetAccountId());     // One-time query
}

void WorldSession::UpdateAccountFlag(uint32 flag, bool remove /*= flase*/)
{
    if (remove)
        _accountFlags &= ~flag;
    else
        _accountFlags |= flag;

    // Async update
    LoginDatabasePreparedStatement* stmt = LoginDatabase.GetPreparedStatement(LOGIN_UPD_SET_ACCOUNT_FLAG);
    stmt->SetData(0, _accountFlags);
    stmt->SetData(1, GetAccountId());
    LoginDatabase.Execute(stmt);
}

void WorldSession::ValidateAccountFlags()
{
    bool hasGMFlag = HasAccountFlag(ACCOUNT_FLAG_GM);

    if (IsGMAccount() && !hasGMFlag)
        UpdateAccountFlag(ACCOUNT_FLAG_GM);
    else if (hasGMFlag && !IsGMAccount())
        UpdateAccountFlag(ACCOUNT_FLAG_GM, true);
}

bool WorldSession::IsGMAccount() const
{
    return GetSecurity() >= SEC_GAMEMASTER;
}

bool WorldSession::IsTrialAccount() const
{
    return HasAccountFlag(ACCOUNT_FLAG_TRIAL);
}

bool WorldSession::IsInternetGameRoomAccount() const
{
    return HasAccountFlag(ACCOUNT_FLAG_IGR);
}

bool WorldSession::IsRecurringBillingAccount() const
{
    return HasAccountFlag(ACCOUNT_FLAG_RECURRING_BILLING);
}

bool WorldSession::IsAffectedByCAIS() const
{
    // China realm system for restricting consecutive play time (anti-addiction).
    // There is no known per-account flag for it, so a realm-wide config gate is used;
    // swap this out if a per-account/realm-region source is found later.
    return sWorld->getBoolConfig(CONFIG_CAIS_ENABLED);
}

uint8 WorldSession::GetBillingPlanFlags() const
{
    uint8 flags = SESSION_NONE;

    if (IsRecurringBillingAccount())
        flags |= SESSION_RECURRING_BILL;

    if (IsTrialAccount())
        flags |= SESSION_FREE_TRIAL;

    if (IsInternetGameRoomAccount())
        flags |= SESSION_IGR;

    if (IsAffectedByCAIS())
        flags |= SESSION_ENABLE_CAIS;

    return flags;
}

std::string const& WorldSession::GetPlayerName() const
{
    return _player ? _player->GetName() : DefaultPlayerName;
}

std::string WorldSession::GetPlayerInfo() const
{
    std::ostringstream ss;

    ss << "[Player: ";

    if (!m_playerLoading && _player)
    {
        ss << _player->GetName() << ' ' << _player->GetGUID().ToString() << ", ";
    }

    ss << "Account: " << GetAccountId() << "]";

    return ss.str();
}

void WorldSession::SendAreaTriggerMessage(std::string_view str)
{
    std::vector<std::string_view> lines = Acore::Tokenize(str, '\n', true);
    for (std::string_view line : lines)
    {
        uint32 length = line.size() + 1;
        WorldPacket data(SMSG_AREA_TRIGGER_MESSAGE, 4 + length);
        data << length;
        data << line.data();
        SendPacket(&data);
    }
}

/// Get player guid if available. Use for logging purposes only
ObjectGuid::LowType WorldSession::GetGuidLow() const
{
    return GetPlayer() ? GetPlayer()->GetGUID().GetCounter() : 0;
}

/// Send a packet to the client
void WorldSession::SendPacket(WorldPacket const* packet)
{
    sScriptMgr->OnPacketSent(this, *packet);

    if (!m_Socket)
        return;

#if defined(ACORE_DEBUG)
    // Code for network use statistic
    static uint64 sendPacketCount = 0;
    static uint64 sendPacketBytes = 0;

    static time_t firstTime = GameTime::GetGameTime().count();
    static time_t lastTime = firstTime;                     // next 60 secs start time

    static uint64 sendLastPacketCount = 0;
    static uint64 sendLastPacketBytes = 0;

    time_t cur_time = GameTime::GetGameTime().count();

    if ((cur_time - lastTime) < 60)
    {
        sendPacketCount += 1;
        sendPacketBytes += packet->size();

        sendLastPacketCount += 1;
        sendLastPacketBytes += packet->size();
    }
    else
    {
        uint64 minTime = uint64(cur_time - lastTime);
        uint64 fullTime = uint64(lastTime - firstTime);

        LOG_DEBUG("network", "Send all time packets count: {} bytes: {} avr.count/sec: {} avr.bytes/sec: {} time: {}", sendPacketCount, sendPacketBytes, float(sendPacketCount) / fullTime, float(sendPacketBytes) / fullTime, uint32(fullTime));

        LOG_DEBUG("network", "Send last min packets count: {} bytes: {} avr.count/sec: {} avr.bytes/sec: {}", sendLastPacketCount, sendLastPacketBytes, float(sendLastPacketCount) / minTime, float(sendLastPacketBytes) / minTime);

        lastTime = cur_time;
        sendLastPacketCount = 1;
        sendLastPacketBytes = packet->wpos();               // wpos is real written size
    }
#endif                                                      // !ACORE_DEBUG

    if (!sScriptMgr->CanPacketSend(this, *packet))
    {
        return;
    }

    m_Socket->SendPacket(*packet);
}

/// Add an incoming packet to the queue
void WorldSession::QueuePacket(WorldPacket* new_packet)
{
    (void)TryQueuePacket(new_packet);
}

bool WorldSession::TryQueuePacket(WorldPacket* new_packet)
{
    std::unique_ptr<WorldPacket> packet(new_packet);
    if (!packet) return false;
    std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
    if (_managedSaveIngressClosed || _managedSaveIngressRejected.load()) return false;
    if (HasManagedFullSaveGameplayHold())
    {
        // Limit queued packet COUNT during the protected interval.
        // A pre-existing oversized queue is not discarded or processed.
        // A rejected packet invalidates this connection's command stream.
        constexpr std::size_t maxHeldPackets=256;
        if (!_recvQueue.try_add_bounded(packet.get(),maxHeldPackets))
        {
            _managedSaveIngressRejected.store(true);
            return false;
        }
    }
    else
        _recvQueue.add(packet.get());
    (void)packet.release();
    return true;
}

// Only the original manager invokes the three hold methods. Network
// threads publish rejection, but cannot mutate the retained character.
void WorldSession::BeginManagedFullSaveGameplayHold()
{
    std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
    _managedSaveHoldStarted=std::chrono::steady_clock::now();
    _managedSaveStallReported=false;
    _managedFullSaveGameplayHold.store(true);
}

void WorldSession::ReleaseManagedFullSaveGameplayHold()
{
    {
        std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
        _managedFullSaveGameplayHold.store(false);
    }
    // A rejection racing with successful proof must still close the
    // connection before ordinary packet processing can resume.
    ObserveManagedFullSaveGameplayHold();
}

// Manager only, after map updates have joined. A disconnected original
// command stream is not valid input to a later character attachment.
// Distinct from a backlog overflow: do not manufacture that diagnosis.
void WorldSession::AbandonDisconnectedManagedSaveIngress()
{
    std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
    _managedSaveIngressClosed=true;
    WorldPacket* abandoned=nullptr;
    while (_recvQueue.next(abandoned))
        delete abandoned;
}

void WorldSession::ObserveManagedFullSaveGameplayHold()
{
    if (_managedSaveIngressRejected.load() && !_managedSaveIngressReported)
    {
        _managedSaveIngressReported=true;
        // The stream is incomplete and cannot be resumed, even if the
        // save subsequently verifies. The sticky ingress veto prevents
        // any new enqueue. The manager runs after map updates have joined.
        {
            std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
            WorldPacket* abandoned=nullptr;
            while (_recvQueue.next(abandoned))
                delete abandoned;
        }
        LOG_ERROR("server","Managed save packet backlog rejected for account {}; retaining original transaction outcome",GetAccountId());
        KickPlayer(std::string("Managed save packet backlog exceeded"));
    }
    // Elapsed time is not evidence of commit or rollback. A warning
    // never clears the hold, resubmits the write or initiates a debit.
    if (HasManagedFullSaveGameplayHold() && !_managedSaveStallReported &&
        std::chrono::steady_clock::now()-_managedSaveHoldStarted>=std::chrono::seconds(30))
    {
        _managedSaveStallReported=true;
        LOG_WARN("server","Managed full save still retained after 30 seconds for account {}",GetAccountId());
    }
}

/// Logging helper for unexpected opcodes
void WorldSession::LogUnexpectedOpcode(WorldPacket* packet, char const* status, char const* reason)
{
    LOG_ERROR("network.opcode", "Received unexpected opcode {} Status: {} Reason: {} from {}",
        GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), status, reason, GetPlayerInfo());
}

/// Logging helper for unexpected opcodes
void WorldSession::LogUnprocessedTail(WorldPacket* packet)
{
    if (!sLog->ShouldLog("network.opcode", LogLevel::LOG_LEVEL_TRACE) || packet->rpos() >= packet->wpos())
        return;

    LOG_TRACE("network.opcode", "Unprocessed tail data (read stop at {} from {}) Opcode {} from {}",
        uint32(packet->rpos()), uint32(packet->wpos()), GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), GetPlayerInfo());

    packet->print_storage();
}

/// Update the WorldSession (triggered by World update)
bool WorldSession::Update(uint32 diff, PacketFilter& updater)
{
    return UpdateInternal(diff, updater, false);
}

bool WorldSession::UpdateFromWorldManager(uint32 diff, PacketFilter& updater)
{
    return UpdateInternal(diff, updater, true);
}

bool WorldSession::UpdateInternal(uint32 diff, PacketFilter& updater, bool fromWorldManager)
{
    // Mask any enclosing callback context during nested session updates.
    Acore::CharacterWriteOrdering::OwnerCallbackContext::Scope suppress(nullptr,nullptr,0);
    // Map sessions can still update even when the world manager retains
    // this session. Leave queued packets and generic callbacks untouched.
    // Only the dedicated manager save/retirement driver may continue.
    if (HasManagedFullSaveGameplayHold()) return true;
    // A detached controlled-relog buyer with a closed socket has no Player
    // to move to the offline-session pool. Keep this session in the manager
    // until its exact final-save future terminates. Do not run other packet
    // handlers, script callbacks or purchase delivery on an abandoned socket.
    // Unknown submission outcome: keep the exact account guard even
    // after the socket closes. Do not process packets or other callbacks.
    if (fromWorldManager && updater.ProcessUnsafe() && !GetPlayer() &&
        _controlledRelogSave.phase==ControlledRelogPhase::Quarantined)
    {
        if (m_Socket && !m_Socket->IsOpen())
            m_Socket = nullptr;
        return true;
    }
    if (fromWorldManager && updater.ProcessUnsafe() && !GetPlayer() &&
        IsSocketClosed() && _controlledRelogSave.phase==ControlledRelogPhase::WaitingSave)
    {
        PollControlledRelogSave(); // closed socket cancels delivery, never authorizes debit
        return _controlledRelogSave.phase==ControlledRelogPhase::WaitingSave;
    }
    ///- Before we process anything:
    /// If necessary, kick the player because the client didn't send anything for too long
    /// (or they've been idling in character select)
    if (m_Socket && IsConnectionIdle() && !HasPermission(rbac::RBAC_PERM_IGNORE_IDLE_CONNECTION))
        m_Socket->CloseSocket();

    if (updater.ProcessUnsafe())
        UpdateTimeOutTime(diff);

    ///- Retrieve packets from the receive queue and call the appropriate handlers
    /// not process packets if socket already closed
    WorldPacket* packet = nullptr;

    //! Delete packet after processing by default
    bool deletePacket = true;
    std::vector<WorldPacket*> requeuePackets;
    uint32 processedPackets = 0;
    time_t currentTime = GameTime::GetGameTime().count();

    if (GetPlayer() && GetPlayer()->IsInWorld() && IsAffectedByCAIS())
    {
        CheckPlayedTimeLimit(Seconds(currentTime));
        _lastUpdateTime = Seconds(currentTime);
    }

    constexpr uint32 MAX_PROCESSED_PACKETS_IN_SAME_WORLDSESSION_UPDATE = 150;

    while (m_Socket && _recvQueue.next(packet, updater))
    {
        OpcodeClient opcode = static_cast<OpcodeClient>(packet->GetOpcode());
        ClientOpcodeHandler const* opHandle = opcodeTable[opcode];

        METRIC_DETAILED_TIMER("worldsession_update_opcode_time", METRIC_TAG("opcode", opHandle->Name));
        LOG_DEBUG("network", "message id {} ({}) under READ", opcode, opHandle->Name);

        WorldSession::DosProtection::Policy const evaluationPolicy = AntiDOS.EvaluateOpcode(*packet, currentTime);
        switch (evaluationPolicy)
        {
            case WorldSession::DosProtection::Policy::Kick:
            case WorldSession::DosProtection::Policy::Ban:
                processedPackets = MAX_PROCESSED_PACKETS_IN_SAME_WORLDSESSION_UPDATE;
                break;
            case WorldSession::DosProtection::Policy::BlockingThrottle:
                requeuePackets.push_back(packet);
                deletePacket = false;
                processedPackets = MAX_PROCESSED_PACKETS_IN_SAME_WORLDSESSION_UPDATE;
                break;
            default:
                break;
        }

        if (evaluationPolicy == WorldSession::DosProtection::Policy::Process
            || evaluationPolicy == WorldSession::DosProtection::Policy::Log)
        {
            try
            {
                switch (opHandle->Status)
                {
                case STATUS_LOGGEDIN:
                    if (!_player)
                    {
                        // skip STATUS_LOGGEDIN opcode unexpected errors if player logout sometime ago - this can be network lag delayed packets
                        //! If player didn't log out a while ago, it means packets are being sent while the server does not recognize
                        //! the client to be in world yet. We will re-add the packets to the bottom of the queue and process them later.
                        if (!m_playerRecentlyLogout)
                        {
                            //requeuePackets.push_back(packet);
                            //deletePacket = false;

                            LOG_DEBUG("network", "Delaying processing of message with status STATUS_LOGGEDIN: No players in the world for account id {}", GetAccountId());
                        }
                    }
                    else if (_player->IsInWorld())
                    {
                        if (!sScriptMgr->CanPacketReceive(this, *packet))
                            break;

                        opHandle->Call(this, *packet);
                        LogUnprocessedTail(packet);
                    }

                    // lag can cause STATUS_LOGGEDIN opcodes to arrive after the player started a transfer
                    break;
                case STATUS_LOGGEDIN_OR_RECENTLY_LOGGOUT:
                    if (!_player && !m_playerRecentlyLogout) // There's a short delay between _player = null and m_playerRecentlyLogout = true during logout
                    {
                        LogUnexpectedOpcode(packet, "STATUS_LOGGEDIN_OR_RECENTLY_LOGGOUT",
                            "the player has not logged in yet and not recently logout");
                    }
                    else
                    {
                        // not expected _player or must checked in packet hanlder
                        if (!sScriptMgr->CanPacketReceive(this, *packet))
                            break;

                        opHandle->Call(this, *packet);
                        LogUnprocessedTail(packet);
                    }
                    break;
                case STATUS_TRANSFER:
                    if (_player && !_player->IsInWorld())
                    {
                        if (!sScriptMgr->CanPacketReceive(this, *packet))
                            break;

                        opHandle->Call(this, *packet);
                        LogUnprocessedTail(packet);
                    }
                    break;
                case STATUS_AUTHED:
                    if (m_inQueue) // prevent cheating
                        break;

                    // some auth opcodes can be recieved before STATUS_LOGGEDIN_OR_RECENTLY_LOGGOUT opcodes
                    // however when we recieve CMSG_CHAR_ENUM we are surely no longer during the logout process.
                    if (packet->GetOpcode() == CMSG_CHAR_ENUM)
                        m_playerRecentlyLogout = false;

                    if (!sScriptMgr->CanPacketReceive(this, *packet))
                        break;

                    opHandle->Call(this, *packet);
                    LogUnprocessedTail(packet);
                    break;
                case STATUS_NEVER:
                    LOG_ERROR("network.opcode", "Received not allowed opcode {} from {}",
                        GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), GetPlayerInfo());
                    break;
                case STATUS_UNHANDLED:
                    LOG_DEBUG("network.opcode", "Received not handled opcode {} from {}",
                        GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), GetPlayerInfo());
                    break;
                }
            }
            catch (WorldPackets::InvalidHyperlinkException const& ihe)
            {
                LOG_ERROR("network", "{} sent {} with an invalid link:\n{}", GetPlayerInfo(),
                    GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), ihe.GetInvalidValue());

                if (sWorld->getIntConfig(CONFIG_CHAT_STRICT_LINK_CHECKING_KICK))
                {
                    KickPlayer("WorldSession::Update Invalid chat link");
                }
            }
            catch (WorldPackets::IllegalHyperlinkException const& ihe)
            {
                LOG_ERROR("network", "{} sent {} which illegally contained a hyperlink:\n{}", GetPlayerInfo(),
                    GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), ihe.GetInvalidValue());

                if (sWorld->getIntConfig(CONFIG_CHAT_STRICT_LINK_CHECKING_KICK))
                {
                    KickPlayer("WorldSession::Update Illegal chat link");
                }
            }
            catch (WorldPackets::PacketArrayMaxCapacityException const& pamce)
            {
                LOG_ERROR("network", "PacketArrayMaxCapacityException: {} while parsing {} from {}.",
                    pamce.what(), GetOpcodeNameForLogging(static_cast<OpcodeClient>(packet->GetOpcode())), GetPlayerInfo());
            }
            catch (ByteBufferException const&)
            {
                LOG_ERROR("network", "WorldSession::Update ByteBufferException occured while parsing a packet (opcode: {}) from client {}, accountid={}. Skipped packet.", packet->GetOpcode(), GetRemoteAddress(), GetAccountId());
                if (sLog->ShouldLog("network", LogLevel::LOG_LEVEL_DEBUG))
                {
                    LOG_DEBUG("network", "Dumping error causing packet:");
                    packet->hexlike();
                }
            }
        }

        if (deletePacket)
            delete packet;

        deletePacket = true;

        processedPackets++;

        //process only a max amout of packets in 1 Update() call.
        //Any leftover will be processed in next update
        if (processedPackets > MAX_PROCESSED_PACKETS_IN_SAME_WORLDSESSION_UPDATE)
            break;
    }

    _recvQueue.readd(requeuePackets.begin(), requeuePackets.end());

    METRIC_VALUE("processed_packets", processedPackets);
    METRIC_VALUE("addon_messages", _addonMessageReceiveCount.load());
    _addonMessageReceiveCount = 0;

    if (!updater.ProcessUnsafe()) // <=> updater is of type MapSessionFilter
    {
        // Send time sync packet every 10s.
        if (_timeSyncTimer > 0)
        {
            if (diff >= _timeSyncTimer)
            {
                SendTimeSync();
            }
            else
            {
                _timeSyncTimer -= diff;
            }
        }
    }

    ProcessQueryCallbacksInternal(fromWorldManager && updater.ProcessUnsafe());

    // Delivery may have entered quarantine and closed the socket in THIS
    // update. Do not reach session hooks or the ordinary no-socket removal
    // path: the manager must retain the exact account guard until recovery.
    if (fromWorldManager && updater.ProcessUnsafe() && !GetPlayer() &&
        _controlledRelogSave.phase==ControlledRelogPhase::Quarantined)
    {
        if (m_Socket && !m_Socket->IsOpen())
            m_Socket = nullptr;
        return true;
    }

    //check if we are safe to proceed with logout
    //logout procedure should happen only in World::UpdateSessions() method!!!
    if (updater.ProcessUnsafe())
    {
        sScriptMgr->OnSessionUpdate(this, diff);

        if (m_Socket && m_Socket->IsOpen() && _warden)
        {
            _warden->Update(diff);
        }

        if (ShouldLogOut(currentTime) && !m_playerLoading)
        {
            if (HasManagedNativeLifecycle()) RequestManagedNativeLogout();
            else LogoutPlayer(true);
        }

        if (m_Socket && !m_Socket->IsOpen())
        {
            if (GetPlayer() && _warden)
                _warden->Update(diff);

            m_Socket = nullptr;
        }

        if (!m_Socket)
        {
            // The socket may have closed during this very update. Retain
            // the manager-owned session and its admission guard until the
            // final save completes; the next tick takes the cancellation path.
            if (fromWorldManager && (HasManagedNativeLifecycle() ||
                (!GetPlayer() && _controlledRelogSave.phase==ControlledRelogPhase::WaitingSave)))
                return true;
            return false;                                       //Will remove this session from the world session map
        }
    }

    return true;
}

bool WorldSession::HandleSocketClosed()
{
    if (!HasManagedNativeLifecycle() && m_Socket && !m_Socket->IsOpen() && !IsKicked() && GetPlayer() && !PlayerLogout() && GetPlayer()->m_taxi.empty() && GetPlayer()->IsInWorld() && !World::IsStopped())
    {
        m_Socket = nullptr;
#if defined(COSMIC_F14_SESSION_DISCONNECT_EXPERIMENT) && COSMIC_F14_SESSION_DISCONNECT_EXPERIMENT >= 1
        // The authenticated client is now gone while the Player remains in world.
        // Publish that boundary before the session is handed to the offline pool.
        sScriptMgr->OnF14PlayerSessionDisconnected(GetPlayer());
#endif
        GetPlayer()->TradeCancel(false);
        return true;
    }

    return false;
}

bool WorldSession::IsSocketClosed() const
{
    return !m_Socket || !m_Socket->IsOpen();
}

void WorldSession::CheckPlayedTimeLimit(Seconds now)
{
    Seconds const previousPlayed = GetConsecutivePlayTime(_lastUpdateTime);
    Seconds const currentPlayed = GetConsecutivePlayTime(now);

    if ((previousPlayed < PLAY_TIME_LIMIT_FULL) &&
        (currentPlayed >= PLAY_TIME_LIMIT_FULL))
    {
        SendPlayTimeWarning(PTF_UNHEALTHY_TIME, 0);
        GetPlayer()->SetPlayerFlag(PLAYER_FLAGS_NO_PLAY_TIME);
        GetPlayer()->RemovePlayerFlag(PLAYER_FLAGS_PARTIAL_PLAY_TIME);
    }
    else if ((previousPlayed < PLAY_TIME_LIMIT_APPROACHING_FULL) &&
        (currentPlayed >= PLAY_TIME_LIMIT_APPROACHING_FULL))
    {
        SendPlayTimeWarning(PTF_APPROACHING_NO_PLAY_TIME, int32((PLAY_TIME_LIMIT_FULL - currentPlayed).count()));
        GetPlayer()->SetPlayerFlag(PLAYER_FLAGS_PARTIAL_PLAY_TIME);
        GetPlayer()->RemovePlayerFlag(PLAYER_FLAGS_NO_PLAY_TIME);
    }
    else if ((previousPlayed < PLAY_TIME_LIMIT_PARTIAL) &&
        (currentPlayed >= PLAY_TIME_LIMIT_PARTIAL))
    {
        SendPlayTimeWarning(PTF_APPROACHING_NO_PLAY_TIME, int32((PLAY_TIME_LIMIT_FULL - currentPlayed).count()));
        GetPlayer()->SetPlayerFlag(PLAYER_FLAGS_PARTIAL_PLAY_TIME);
        GetPlayer()->RemovePlayerFlag(PLAYER_FLAGS_NO_PLAY_TIME);
    }
    else if ((previousPlayed < PLAY_TIME_LIMIT_APPROACHING_PARTIAL) &&
        (currentPlayed >= PLAY_TIME_LIMIT_APPROACHING_PARTIAL))
    {
        SendPlayTimeWarning(PTF_APPROACHING_PARTIAL_PLAY_TIME, int32((PLAY_TIME_LIMIT_PARTIAL - currentPlayed).count()));
    }
}

void WorldSession::SendPlayTimeWarning(PlayTimeFlag flag, int32 playTimeRemaining)
{
    WorldPackets::Misc::PlayTimeWarning playTimeWarning;
    playTimeWarning.Flag = flag;
    playTimeWarning.PlayTimeRemaining = playTimeRemaining;
    SendPacket(playTimeWarning.Write());
}

bool WorldSession::PrepareNativePlayerLogout(bool redirecting,
    CharacterDatabaseTransaction const& finalTransaction,
    Acore::CharacterWriteOrdering::ManagedCurrentPetSaveIdentity const* originalPet,
    ObjectGuid originalPetGuid,Acore::CharacterWriteOrdering::ManagedCurrentPetSaveImage* petImage)
{
    if (!_player || bool(originalPet)!=bool(petImage) ||
        (originalPet && (!finalTransaction || !originalPetGuid)) ||
        (finalTransaction && (redirecting || !PlayerLogout() ||
            (bool(_player->GetPet())!=bool(originalPet)))))
        return false;
    auto* originalPlayer=_player;
    //! Call script hook before other logout events
    sScriptMgr->OnPlayerBeforeLogout(_player);

    if (ObjectGuid lguid = _player->GetLootGUID())
        DoLootRelease(lguid);

    ///- If the player just died before logging out, make him appear as a ghost
    //FIXME: logout must be delayed in case lost connection with client in time of combat
    if (_player->GetDeathTimer())
    {
        _player->GetThreatMgr().RemoveMeFromThreatLists();
        _player->BuildPlayerRepop();
        _player->RepopAtGraveyard();
    }
    else if (_player->HasSpiritOfRedemptionAura())
    {
        // this will kill character by SPELL_AURA_SPIRIT_OF_REDEMPTION
        _player->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        _player->KillPlayer();
        _player->BuildPlayerRepop();
        _player->RepopAtGraveyard();
    }
    else if (_player->HasPendingBind())
    {
        _player->RepopAtGraveyard();
        _player->SetPendingBind(0, 0);
    }

    // pussywizard: leave whole bg on logout (character stays ingame when necessary)
    // pussywizard: GetBattleground() checked inside
    _player->LeaveBattleground();

    // pussywizard: checked first time
    if (!_player->IsBeingTeleportedFar() && !_player->m_InstanceValid && !_player->IsGameMaster())
        _player->RepopAtGraveyard();

    sOutdoorPvPMgr->HandlePlayerLeaveZone(_player, _player->GetZoneId());
    sWorldState->HandlePlayerLeaveZone(_player, static_cast<AreaTableIDs>(_player->GetZoneId()));

    // pussywizard: remove from battleground queues on logout
    for (int i = 0; i < PLAYER_MAX_BATTLEGROUND_QUEUES; ++i)
        if (BattlegroundQueueTypeId bgQueueTypeId = _player->GetBattlegroundQueueTypeId(i))
        {
            // track if player logs out after invited to join BG
            if (_player->IsInvitedForBattlegroundInstance())
            {
                if (sWorld->getBoolConfig(CONFIG_BATTLEGROUND_TRACK_DESERTERS))
                {
                    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_INS_DESERTER_TRACK);
                    stmt->SetData(0, _player->GetGUID().GetCounter());
                    stmt->SetData(1, BG_DESERTION_TYPE_INVITE_LOGOUT);
                    CharacterDatabase.Execute(stmt);
                }

                sScriptMgr->OnPlayerBattlegroundDesertion(_player, BG_DESERTION_TYPE_INVITE_LOGOUT);
            }

            if (bgQueueTypeId >= BATTLEGROUND_QUEUE_2v2 && bgQueueTypeId < MAX_BATTLEGROUND_QUEUE_TYPES && _player->IsInvitedForBattlegroundQueueType(bgQueueTypeId))
                sScriptMgr->OnPlayerBattlegroundDesertion(_player, ARENA_DESERTION_TYPE_INVITE_LOGOUT);

            _player->RemoveBattlegroundQueueId(bgQueueTypeId);
            sBattlegroundMgr->GetBattlegroundQueue(bgQueueTypeId).RemovePlayer(_player->GetGUID(), true);
        }

    ///- If the player is in a guild, update the guild roster and broadcast a logout message to other guild members
    if (Guild* guild = sGuildMgr->GetGuildById(_player->GetGuildId()))
        guild->HandleMemberLogout(this);

    ///- Remove pet
    if (finalTransaction)
    {
        if (originalPet)
        {
            if (!_player->RemovePetInternal(nullptr,PET_SAVE_AS_CURRENT,false,finalTransaction,
                originalPet,originalPetGuid,petImage)) return false;
        }
        else if (_player->GetPet()) return false; // hook created a new uncovered pet
    }
    else
        _player->RemovePet(nullptr, PET_SAVE_AS_CURRENT);

    // pussywizard: on logout remove auras that are removed at map change (before saving to db)
    // there are some positive auras from boss encounters that can be kept by logging out and logging in after boss is dead, and may be used on next bosses
    _player->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_CHANGE_MAP);

    if (!redirecting)
    {
        if (Group *group = _player->GetGroupInvite())
            sWorld->getBoolConfig(CONFIG_LEAVE_GROUP_ON_LOGOUT)
                ? _player->UninviteFromGroup()  // Can disband group.
                : group->RemoveInvite(_player); // Just removes invite.

        // remove player from the group if he is:
        // a) in group; b) not in raid group; c) logging out normally (not being kicked or disconnected) d) LeaveGroupOnLogout is enabled
        if (!sToCloud9Sidecar->ClusterModeEnabled() && _player->GetGroup() && !_player->GetGroup()->isRaidGroup() && !_player->GetGroup()->isLFGGroup() && m_Socket && sWorld->getBoolConfig(CONFIG_LEAVE_GROUP_ON_LOGOUT))
            _player->RemoveFromGroup();
        // Remove player from active loot rolls in LFG groups (player stays in group but should not block rolls)
        else if (Group* group = _player->GetGroup())
            if (group->isLFGGroup())
                group->RemovePlayerFromRolls(_player->GetGUID());

        // pussywizard: checked second time after being removed from a group
        if (!_player->IsBeingTeleportedFar() && !_player->m_InstanceValid && !_player->IsGameMaster())
            _player->RepopAtGraveyard();
    }

    // Repop at Graveyard or other player far teleport will prevent saving player because of not present map
    // Teleport player immediately for correct player save
    while (_player && _player->IsBeingTeleportedFar())
        HandleMoveWorldportAck();

    // Managed capture cannot continue with a replacement Player or a
    // pet summoned by a later logout hook. Legacy callers retain behavior.
    return !finalTransaction || (_player==originalPlayer && !_player->GetPet());
}

void WorldSession::ClearNativeLogoutBuyback(Player& player)
{
    uint32 eslot;
    for (int j = BUYBACK_SLOT_START; j < BUYBACK_SLOT_END; ++j)
    {
        eslot = j - BUYBACK_SLOT_START;
        player.SetGuidValue(PLAYER_FIELD_VENDORBUYBACK_SLOT_1 + (eslot * 2), ObjectGuid::Empty);
        player.SetUInt32Value(PLAYER_FIELD_BUYBACK_PRICE_1 + eslot, 0);
        player.SetUInt32Value(PLAYER_FIELD_BUYBACK_TIMESTAMP_1 + eslot, 0);
    }
}

// Same native post-save cleanup. The managed caller has already obtained
// the exact final-save proof and retains the account until retirement.
void WorldSession::FinishNativePlayerLogout(bool redirecting,
    std::optional<TransactionFuture>* managedOffline,bool* managedRemovedFromMap)
{
    ///- Leave all channels before player delete...
    _player->CleanupChannels();

    //! Send update to group and reset stored max enchanting level
    if (_player->GetGroup())
    {
        _player->GetGroup()->SendUpdate();
        _player->GetGroup()->ResetMaxEnchantingLevel();

        if (_player->GetMap()->IsDungeon() || _player->GetMap()->IsRaidOrHeroicDungeon())
        {
            Map::PlayerList const &playerList = _player->GetMap()->GetPlayers();
            if (playerList.IsEmpty())
                _player->TeleportToEntryPoint();
        }
    }

    if (!redirecting)
    {
        //! Broadcast a logout message to the player's friends
        sSocialMgr->SendFriendStatus(_player, FRIEND_OFFLINE, _player->GetGUID(), true);
        sSocialMgr->RemovePlayerSocial(_player->GetGUID());

        //! Call script hook before deletion
        sScriptMgr->OnPlayerLogout(_player);
    }

    METRIC_EVENT("player_events", "Logout", _player->GetName());

    LOG_INFO("entities.player", "Account: {} (IP: {}) Logout Character:[{}] ({}) Level: {}",
        GetAccountId(), GetRemoteAddress(), _player->GetName(), _player->GetGUID().ToString(), _player->GetLevel());

    ObjectGuid const playerGuid = _player->GetGUID();

    //! Remove the player from the world
    // the player may not be in the world when logging out
    // e.g if he got disconnected during a transfer to another map
    // calls to GetMap in this case may cause crashes
    _player->CleanupsBeforeDelete();
    if (Map* _map = _player->FindMap())
    {
        _map->RemovePlayerFromMap(_player, true);
        _map->AfterPlayerUnlinkFromMap();
        if (managedRemovedFromMap) *managedRemovedFromMap=true;
        if (_controlledRelogSave.phase==ControlledRelogPhase::Detaching &&
            _controlledRelogSave.guid==playerGuid.GetCounter())
            _controlledRelogSave.removedFromMap=true;
    }

    SetPlayer(nullptr); // pointer already deleted

    //! Send the 'logout complete' packet to the client
    //! Client will respond by sending 3x CMSG_CANCEL_TRADE, which we currently dont handle
    if (!managedOffline)
    {
        SendPacket(WorldPackets::Character::LogoutComplete().Write());
        LOG_DEBUG("network", "SESSION: Sent SMSG_LOGOUT_COMPLETE Message");
    }

    //! Mark all characters of the account offline, unless a script running several per account handles it instead
    if (!redirecting && sScriptMgr->OnPlayerCanMarkAccountOffline(playerGuid, GetAccountId()))
    {
        CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_UPD_ACCOUNT_ONLINE);
        stmt->SetData(0, GetAccountId());
        if (managedOffline)
        {
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(stmt);
            auto ack=CharacterDatabase.AsyncCommitTransaction(tx);
            managedOffline->emplace(std::move(ack.m_future));
        }
        else if (_controlledRelogSave.phase==ControlledRelogPhase::Detaching &&
            _controlledRelogSave.guid==playerGuid.GetCounter() &&
            _controlledRelogSave.account==GetAccountId())
        {
            // This is the existing post-cleanup offline write, not a
            // substitute for the preceding full character save.
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(stmt);
            auto ack=CharacterDatabase.AsyncCommitTransaction(tx);
            _controlledRelogSave.offlineSave.emplace(std::move(ack.m_future));
        }
        else
            CharacterDatabase.Execute(stmt);
    }
}

/// %Log the player out
void WorldSession::LogoutPlayer(bool save, bool redirecting)
{
    if (HasManagedNativeLifecycle())
    {
        // Every direct caller, including redirects and no-save logout,
        // must retain the original managed owner. Neither may drop it
        // through the legacy hook/serializer/detach sequence.
        RequestManagedNativeLogout();
        return;
    }
    // Notify before transfers, hooks or final-save preparation. Never
    // delay or suppress normal logout on a repair interruption.
    if (_player) _player->_repairProducerActivity.RecordMandatory();
    if (_repairProducerSignal) (void)_repairProducerSignal->Interrupt();
    if (_loginSubmissionOwner.Cancel())
        m_playerLoading = false;
    // Cancellation invalidates delivery, not the SQL worker task.
    // finish pending transfers before starting the logout
    while (_player && _player->IsBeingTeleportedFar())
        HandleMoveWorldportAck();

    m_playerLogout = true;
    m_playerSave = save;

    if (_player)
    {
        // Ordinary logout uses the exact same native pre-save sequence.
        (void)PrepareNativePlayerLogout(redirecting,{},nullptr,ObjectGuid::Empty,nullptr);

        ///- empty buyback items and save the player in the database
        // some save parts only correctly work in case player present in map/player_lists (pets, etc)
        if (save)
        {
            ClearNativeLogoutBuyback(*_player);
            if (_controlledRelogSave.phase==ControlledRelogPhase::Detaching && !redirecting &&
                _controlledRelogSave.guid==_player->GetGUID().GetCounter() &&
                _controlledRelogSave.account==GetAccountId())
            {
                // Same ordinary full-save preparation and retry semantics,
                // but retain the acknowledgement of this exact transaction.
                auto tx=CharacterDatabase.BeginTransaction();
                auto prepared=_player->PrepareFullSaveTransaction(tx,false,true);
                auto ack=CharacterDatabase.AsyncCommitTransaction(tx);
                _controlledRelogSave.finalSave.emplace(std::move(ack.m_future));
                if (prepared==Player::FullSavePreparation::DeferredTeleport)
                    _controlledRelogSave.revalidate=nullptr;
            }
            else
                _player->SaveToDB(false, true);
        }

        FinishNativePlayerLogout(redirecting,nullptr,nullptr);
    }

    m_playerLogout = false;
    m_playerSave = false;
    m_playerRecentlyLogout = true;
    SetLogoutStartTime(0);
    if (_controlledRelogSave.phase==ControlledRelogPhase::Detaching)
    {
        // Even a structurally invalid handoff must retain submitted
        // futures until terminal. Missing/vetoed offline marking cannot
        // authorize payment, but must not discard the earlier save.
        if (!save || redirecting || GetPlayer() || !_controlledRelogSave.removedFromMap ||
            !_controlledRelogSave.finalSave || !_controlledRelogSave.finalSave->valid() ||
            !_controlledRelogSave.offlineSave || !_controlledRelogSave.offlineSave->valid() ||
            _altOwnerAttachmentGeneration!=_controlledRelogSave.generation+1)
            _controlledRelogSave.revalidate=nullptr;
        _controlledRelogSave.phase=ControlledRelogPhase::WaitingSave;
    }
}

/// Kick a player out of the World
void WorldSession::KickPlayer(std::string const& reason, bool setKicked)
{
    if (m_Socket)
    {
        LOG_INFO("network.kick", "Account: {} Character: '{}' {} kicked with reason: {}", GetAccountId(), _player ? _player->GetName() : "<none>",
            _player ? _player->GetGUID().ToString() : "", reason);

        m_Socket->CloseSocket();
    }

    if (setKicked)
        SetKicked(true); // pussywizard: the session won't be left ingame for 60 seconds and to also kick offline session
}

bool WorldSession::ValidateHyperlinksAndMaybeKick(std::string_view str)
{
    if (Acore::Hyperlinks::CheckAllLinks(str))
        return true;

    LOG_ERROR("network", "Player {} {} sent a message with an invalid link:\n{}", GetPlayer()->GetName(),
        GetPlayer()->GetGUID().ToString(), str);

    if (sWorld->getIntConfig(CONFIG_CHAT_STRICT_LINK_CHECKING_KICK))
        KickPlayer("WorldSession::ValidateHyperlinksAndMaybeKick Invalid chat link");

    return false;
}

bool WorldSession::DisallowHyperlinksAndMaybeKick(std::string_view str)
{
    if (str.find('|') == std::string_view::npos)
        return true;

    LOG_ERROR("network", "Player {} {} sent a message which illegally contained a hyperlink:\n{}", GetPlayer()->GetName(),
        GetPlayer()->GetGUID().ToString(), str);

    if (sWorld->getIntConfig(CONFIG_CHAT_STRICT_LINK_CHECKING_KICK))
        KickPlayer("WorldSession::DisallowHyperlinksAndMaybeKick Illegal chat link");

    return false;
}

void WorldSession::SetSessionDbLocaleIndex(LocaleConstant locale)
{
    m_sessionDbLocaleIndex = IsLocaleRegistered(locale) ? locale : DEFAULT_LOCALE;

    // the gossip menu of the player keeps its own copy of the locale
    if (_player && _player->PlayerTalkClass)
        _player->PlayerTalkClass->GetGossipMenu().SetLocale(m_sessionDbLocaleIndex);
}

std::string WorldSession::GetAcoreString(uint32 entry) const
{
    return sObjectMgr->GetAcoreString(entry, GetSessionDbLocaleIndex());
}

std::string const* WorldSession::GetModuleString(std::string module, uint32 id) const
{
    return sObjectMgr->GetModuleString(module, id, GetSessionDbLocaleIndex());
}

void WorldSession::Handle_NULL(WorldPacket& null)
{
    LOG_ERROR("network.opcode", "Received unhandled opcode {} from {}",
        GetOpcodeNameForLogging(static_cast<OpcodeClient>(null.GetOpcode())), GetPlayerInfo());
}

void WorldSession::Handle_EarlyProccess(WorldPacket& recvPacket)
{
    LOG_ERROR("network.opcode", "Received opcode {} that must be processed in WorldSocket::ReadDataHandler from {}",
        GetOpcodeNameForLogging(static_cast<OpcodeClient>(recvPacket.GetOpcode())), GetPlayerInfo());
}

void WorldSession::Handle_ServerSide(WorldPacket& recvPacket)
{
    LOG_ERROR("network.opcode", "Received server-side opcode {} from {}",
        GetOpcodeNameForLogging(static_cast<OpcodeServer>(recvPacket.GetOpcode())), GetPlayerInfo());
}

void WorldSession::Handle_Deprecated(WorldPacket& recvPacket)
{
    LOG_ERROR("network.opcode", "Received deprecated opcode {} from {}",
        GetOpcodeNameForLogging(static_cast<OpcodeClient>(recvPacket.GetOpcode())), GetPlayerInfo());
}

void WorldSession::SendAuthWaitQueue(uint32 position)
{
    if (position == 0)
    {
        WorldPacket packet(SMSG_AUTH_RESPONSE, 1);
        packet << uint8(AUTH_OK);
        SendPacket(&packet);
    }
    else
    {
        WorldPacket packet(SMSG_AUTH_RESPONSE, 6);
        packet << uint8(AUTH_WAIT_QUEUE);
        packet << uint32(position);
        packet << uint8(0);                                 // unk
        SendPacket(&packet);
    }
}

void WorldSession::LoadAccountData(PreparedQueryResult result, uint32 mask)
{
    for (uint32 i = 0; i < NUM_ACCOUNT_DATA_TYPES; ++i)
        if (mask & (1 << i))
            m_accountData[i] = AccountData();

    if (!result)
        return;

    do
    {
        Field* fields = result->Fetch();
        uint32 type = fields[0].Get<uint8>();
        if (type >= NUM_ACCOUNT_DATA_TYPES)
        {
            LOG_ERROR("network", "Table `{}` have invalid account data type ({}), ignore.", mask == GLOBAL_CACHE_MASK ? "account_data" : "character_account_data", type);
            continue;
        }

        if ((mask & (1 << type)) == 0)
        {
            LOG_ERROR("network", "Table `{}` have non appropriate for table  account data type ({}), ignore.", mask == GLOBAL_CACHE_MASK ? "account_data" : "character_account_data", type);
            continue;
        }

        m_accountData[type].Time = time_t(fields[1].Get<uint32>());
        m_accountData[type].Data = fields[2].Get<std::string>();
    } while (result->NextRow());
}

void WorldSession::SetAccountData(AccountDataType type, time_t tm, std::string const& data)
{
    uint32 id = 0;
    CharacterDatabaseStatements index;
    if ((1 << type) & GLOBAL_CACHE_MASK)
    {
        id = GetAccountId();
        index = CHAR_REP_ACCOUNT_DATA;
    }
    else
    {
        // _player can be nullptr and packet received after logout but m_GUID still store correct guid
        if (!m_GUIDLow)
            return;

        id = m_GUIDLow;
        index = CHAR_REP_PLAYER_ACCOUNT_DATA;
    }

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(index);
    stmt->SetData(0, id);
    stmt->SetData(1, type);
    stmt->SetData(2, uint32(tm));
    stmt->SetData(3, data);
    CharacterDatabase.Execute(stmt);

    m_accountData[type].Time = tm;
    m_accountData[type].Data = data;
}

void WorldSession::SendAccountDataTimes(uint32 mask)
{
    WorldPacket data(SMSG_ACCOUNT_DATA_TIMES, 4 + 1 + 4 + 8 * 4); // changed in WotLK
    data << uint32(GameTime::GetGameTime().count());                             // unix time of something
    data << uint8(1);
    data << uint32(mask);                                   // type mask
    for (uint32 i = 0; i < NUM_ACCOUNT_DATA_TYPES; ++i)
        if (mask & (1 << i))
            data << uint32(GetAccountData(AccountDataType(i))->Time);// also unix time
    SendPacket(&data);
}

void WorldSession::LoadTutorialsData(PreparedQueryResult result)
{
    memset(m_Tutorials, 0, sizeof(uint32) * MAX_ACCOUNT_TUTORIAL_VALUES);

    if (result)
    {
        for (uint8 i = 0; i < MAX_ACCOUNT_TUTORIAL_VALUES; ++i)
        {
            m_Tutorials[i] = (*result)[i].Get<uint32>();
        }
    }

    m_TutorialsChanged = false;
}

void WorldSession::SendTutorialsData()
{
    WorldPacket data(SMSG_TUTORIAL_FLAGS, 4 * MAX_ACCOUNT_TUTORIAL_VALUES);
    for (uint8 i = 0; i < MAX_ACCOUNT_TUTORIAL_VALUES; ++i)
        data << m_Tutorials[i];
    SendPacket(&data);
}

void WorldSession::SaveTutorialsData(CharacterDatabaseTransaction trans)
{
    AppendTutorialSave(trans,true);
}

bool WorldSession::PrepareManagedTutorialSave(CharacterDatabaseTransaction const& trans)
{
    if (!trans || _managedTutorialSave) return false;
    ManagedTutorialSaveImage image;
    image.account=GetAccountId();
    image.dirty=m_TutorialsChanged;
    for (uint8 i=0;i<MAX_ACCOUNT_TUTORIAL_VALUES;++i)
        image.values[i]=m_Tutorials[i];
    _managedTutorialSave=std::move(image);
    AppendTutorialSave(trans,false);
    return MatchesManagedTutorialSave();
}

bool WorldSession::MatchesManagedTutorialSave() const
{
    if (!_managedTutorialSave || _managedTutorialSave->account!=GetAccountId() ||
        _managedTutorialSave->dirty!=m_TutorialsChanged) return false;
    for (uint8 i=0;i<MAX_ACCOUNT_TUTORIAL_VALUES;++i)
        if (_managedTutorialSave->values[i]!=m_Tutorials[i]) return false;
    return true;
}

void WorldSession::AcknowledgeManagedTutorialSave()
{
    if (_managedTutorialSave->dirty) m_TutorialsChanged=false;
    _managedTutorialSave.reset();
}

void WorldSession::AppendTutorialSave(CharacterDatabaseTransaction trans,bool consume)
{
    if (!m_TutorialsChanged)
        return;

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_HAS_TUTORIALS);
    stmt->SetData(0, GetAccountId());
    bool hasTutorials = bool(CharacterDatabase.Query(stmt));

    stmt = CharacterDatabase.GetPreparedStatement(hasTutorials ? CHAR_UPD_TUTORIALS : CHAR_INS_TUTORIALS);

    for (uint8 i = 0; i < MAX_ACCOUNT_TUTORIAL_VALUES; ++i)
        stmt->SetData(i, m_Tutorials[i]);
    stmt->SetData(MAX_ACCOUNT_TUTORIAL_VALUES, GetAccountId());
    trans->Append(stmt);

    if (consume) m_TutorialsChanged = false;
}

void WorldSession::ReadMovementInfo(WorldPacket& data, MovementInfo* mi)
{
    data >> mi->flags;
    data >> mi->flags2;
    data >> mi->time;
    data >> mi->pos.PositionXYZOStream();

    if (mi->HasMovementFlag(MOVEMENTFLAG_ONTRANSPORT))
    {
        data >> mi->transport.guid.ReadAsPacked();

        data >> mi->transport.pos.PositionXYZOStream();
        data >> mi->transport.time;
        data >> mi->transport.seat;

        if (mi->HasExtraMovementFlag(MOVEMENTFLAG2_INTERPOLATED_MOVEMENT))
            data >> mi->transport.time2;
    }

    if (mi->HasMovementFlag(MovementFlags(MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_FLYING)) || (mi->HasExtraMovementFlag(MOVEMENTFLAG2_ALWAYS_ALLOW_PITCHING)))
        data >> mi->pitch;

    data >> mi->fallTime;

    if (mi->HasMovementFlag(MOVEMENTFLAG_FALLING))
    {
        data >> mi->jump.zspeed;
        data >> mi->jump.sinAngle;
        data >> mi->jump.cosAngle;
        data >> mi->jump.xyspeed;
    }

    if (mi->HasMovementFlag(MOVEMENTFLAG_SPLINE_ELEVATION))
        data >> mi->splineElevation;

    //! Anti-cheat checks. Please keep them in seperate if () blocks to maintain a clear overview.
    //! Might be subject to latency, so just remove improper flags.
#ifdef ACORE_DEBUG
#define REMOVE_VIOLATING_FLAGS(check, maskToRemove) \
    { \
        if (check) \
        { \
            LOG_DEBUG("entities.unit", "WorldSession::ReadMovementInfo: Violation of MovementFlags found ({}). " \
                "MovementFlags: {}, MovementFlags2: {} for player {}. Mask {} will be removed.", \
                STRINGIZE(check), mi->GetMovementFlags(), mi->GetExtraMovementFlags(), GetPlayer()->GetGUID().ToString(), maskToRemove); \
            mi->RemoveMovementFlag((maskToRemove)); \
        } \
    }
#else
#define REMOVE_VIOLATING_FLAGS(check, maskToRemove) \
        if (check) \
            mi->RemoveMovementFlag((maskToRemove));
#endif

    /*! This must be a packet spoofing attempt. MOVEMENTFLAG_ROOT sent from the client is not valid
        in conjunction with any of the moving movement flags such as MOVEMENTFLAG_FORWARD.
        It will freeze clients that receive this player's movement info.
    */
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_ROOT),
        MOVEMENTFLAG_ROOT);

    //! Cannot hover without SPELL_AURA_HOVER
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_HOVER) && !GetPlayer()->HasHoverAura(),
        MOVEMENTFLAG_HOVER);

    //! Cannot ascend and descend at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_ASCENDING) && mi->HasMovementFlag(MOVEMENTFLAG_DESCENDING),
        MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING);

    //! Cannot move left and right at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_LEFT) && mi->HasMovementFlag(MOVEMENTFLAG_RIGHT),
        MOVEMENTFLAG_LEFT | MOVEMENTFLAG_RIGHT);

    //! Cannot strafe left and right at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_STRAFE_LEFT) && mi->HasMovementFlag(MOVEMENTFLAG_STRAFE_RIGHT),
        MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT);

    //! Cannot pitch up and down at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_PITCH_UP) && mi->HasMovementFlag(MOVEMENTFLAG_PITCH_DOWN),
        MOVEMENTFLAG_PITCH_UP | MOVEMENTFLAG_PITCH_DOWN);

    //! Cannot move forwards and backwards at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_FORWARD) && mi->HasMovementFlag(MOVEMENTFLAG_BACKWARD),
        MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD);

    //! Cannot walk on water without SPELL_AURA_WATER_WALK
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_WATERWALKING) &&
        !GetPlayer()->HasWaterWalkAura() &&
        !GetPlayer()->HasGhostAura(),
        MOVEMENTFLAG_WATERWALKING);

    //! Cannot feather fall without SPELL_AURA_FEATHER_FALL
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_FALLING_SLOW) && !GetPlayer()->HasFeatherFallAura(),
        MOVEMENTFLAG_FALLING_SLOW);

    /*! Cannot fly if no fly auras present. Exception is being a GM.
        Note that we check for account level instead of Player::IsGameMaster() because in some
        situations it may be feasable to use .gm fly on as a GM without having .gm on,
        e.g. aerial combat.
    */

    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_FLYING | MOVEMENTFLAG_CAN_FLY) && GetSecurity() == SEC_PLAYER && !GetPlayer()->m_mover->HasFlyAura() && !GetPlayer()->m_mover->HasIncreaseMountedFlightSpeedAura(),
        MOVEMENTFLAG_FLYING | MOVEMENTFLAG_CAN_FLY);

    //! Cannot fly and fall at the same time
    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY) && mi->HasMovementFlag(MOVEMENTFLAG_FALLING),
        MOVEMENTFLAG_FALLING);

    REMOVE_VIOLATING_FLAGS(mi->HasMovementFlag(MOVEMENTFLAG_SPLINE_ENABLED) &&
        (!GetPlayer()->movespline->Initialized() || GetPlayer()->movespline->Finalized()), MOVEMENTFLAG_SPLINE_ENABLED);

#undef REMOVE_VIOLATING_FLAGS
}

void WorldSession::WriteMovementInfo(WorldPacket* data, MovementInfo* mi)
{
    *data << mi->guid.WriteAsPacked();

    *data << mi->flags;
    *data << mi->flags2;
    *data << mi->time;
    *data << mi->pos.PositionXYZOStream();

    if (mi->HasMovementFlag(MOVEMENTFLAG_ONTRANSPORT))
    {
        *data << mi->transport.guid.WriteAsPacked();

        *data << mi->transport.pos.PositionXYZOStream();
        *data << mi->transport.time;
        *data << mi->transport.seat;

        if (mi->HasExtraMovementFlag(MOVEMENTFLAG2_INTERPOLATED_MOVEMENT))
            *data << mi->transport.time2;
    }

    if (mi->HasMovementFlag(MovementFlags(MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_FLYING)) || mi->HasExtraMovementFlag(MOVEMENTFLAG2_ALWAYS_ALLOW_PITCHING))
        *data << mi->pitch;

    *data << mi->fallTime;

    if (mi->HasMovementFlag(MOVEMENTFLAG_FALLING))
    {
        *data << mi->jump.zspeed;
        *data << mi->jump.sinAngle;
        *data << mi->jump.cosAngle;
        *data << mi->jump.xyspeed;
    }

    if (mi->HasMovementFlag(MOVEMENTFLAG_SPLINE_ELEVATION))
        *data << mi->splineElevation;
}

void WorldSession::ReadAddonsInfo(ByteBuffer& data)
{
    if (data.rpos() + 4 > data.size())
        return;

    uint32 size;
    data >> size;

    if (!size)
        return;

    if (size > 0xFFFFF)
    {
        LOG_ERROR("network", "WorldSession::ReadAddonsInfo addon info too big, size {}", size);
        return;
    }

    uLongf uSize = size;

    uint32 pos = data.rpos();

    ByteBuffer addonInfo;
    addonInfo.resize(size);

    if (uncompress(addonInfo.contents(), &uSize, data.contents() + pos, data.size() - pos) == Z_OK)
    {
        try
        {
            uint32 addonsCount;
            addonInfo >> addonsCount;                         // addons count

            for (uint32 i = 0; i < addonsCount; ++i)
            {
                std::string addonName;
                uint8 enabled;
                uint32 crc, unk1;

                // check next addon data format correctness
                if (addonInfo.rpos() + 1 > addonInfo.size())
                    return;

                addonInfo >> addonName;

                addonInfo >> enabled >> crc >> unk1;

                LOG_DEBUG("network", "ADDON: Name: {}, Enabled: 0x{:x}, CRC: 0x{:x}, Unknown2: 0x{:x}", addonName, enabled, crc, unk1);

                AddonInfo addon(addonName, enabled, crc, 2, true);

                SavedAddon const* savedAddon = AddonMgr::GetAddonInfo(addonName);
                if (savedAddon)
                {
                    bool match = true;

                    if (addon.CRC != savedAddon->CRC)
                        match = false;

                    if (!match)
                        LOG_DEBUG("network", "ADDON: {} was known, but didn't match known CRC (0x{:x})!", addon.Name, savedAddon->CRC);
                    else
                        LOG_DEBUG("network", "ADDON: {} was known, CRC is correct (0x{:x})", addon.Name, savedAddon->CRC);
                }
                else
                {
                    AddonMgr::SaveAddon(addon);

                    LOG_DEBUG("network", "ADDON: {} (0x{:x}) was not known, saving...", addon.Name, addon.CRC);
                }

                /// @todo: Find out when to not use CRC/pubkey, and other possible states.
                m_addonsList.push_back(addon);
            }

            uint32 currentTime;
            addonInfo >> currentTime;
            LOG_DEBUG("network", "ADDON: CurrentTime: {}", currentTime);

            if (addonInfo.rpos() != addonInfo.size())
                LOG_DEBUG("network", "packet under-read!");
        }
        catch (ByteBufferException const& e)
        {
            LOG_ERROR("network", "Addon packet read error! {}", e.what());
        }
    }
    else
        LOG_ERROR("network", "Addon packet uncompress error!");
}

void WorldSession::SendAddonsInfo()
{
    uint8 addonPublicKey[256] =
    {
        0xC3, 0x5B, 0x50, 0x84, 0xB9, 0x3E, 0x32, 0x42, 0x8C, 0xD0, 0xC7, 0x48, 0xFA, 0x0E, 0x5D, 0x54,
        0x5A, 0xA3, 0x0E, 0x14, 0xBA, 0x9E, 0x0D, 0xB9, 0x5D, 0x8B, 0xEE, 0xB6, 0x84, 0x93, 0x45, 0x75,
        0xFF, 0x31, 0xFE, 0x2F, 0x64, 0x3F, 0x3D, 0x6D, 0x07, 0xD9, 0x44, 0x9B, 0x40, 0x85, 0x59, 0x34,
        0x4E, 0x10, 0xE1, 0xE7, 0x43, 0x69, 0xEF, 0x7C, 0x16, 0xFC, 0xB4, 0xED, 0x1B, 0x95, 0x28, 0xA8,
        0x23, 0x76, 0x51, 0x31, 0x57, 0x30, 0x2B, 0x79, 0x08, 0x50, 0x10, 0x1C, 0x4A, 0x1A, 0x2C, 0xC8,
        0x8B, 0x8F, 0x05, 0x2D, 0x22, 0x3D, 0xDB, 0x5A, 0x24, 0x7A, 0x0F, 0x13, 0x50, 0x37, 0x8F, 0x5A,
        0xCC, 0x9E, 0x04, 0x44, 0x0E, 0x87, 0x01, 0xD4, 0xA3, 0x15, 0x94, 0x16, 0x34, 0xC6, 0xC2, 0xC3,
        0xFB, 0x49, 0xFE, 0xE1, 0xF9, 0xDA, 0x8C, 0x50, 0x3C, 0xBE, 0x2C, 0xBB, 0x57, 0xED, 0x46, 0xB9,
        0xAD, 0x8B, 0xC6, 0xDF, 0x0E, 0xD6, 0x0F, 0xBE, 0x80, 0xB3, 0x8B, 0x1E, 0x77, 0xCF, 0xAD, 0x22,
        0xCF, 0xB7, 0x4B, 0xCF, 0xFB, 0xF0, 0x6B, 0x11, 0x45, 0x2D, 0x7A, 0x81, 0x18, 0xF2, 0x92, 0x7E,
        0x98, 0x56, 0x5D, 0x5E, 0x69, 0x72, 0x0A, 0x0D, 0x03, 0x0A, 0x85, 0xA2, 0x85, 0x9C, 0xCB, 0xFB,
        0x56, 0x6E, 0x8F, 0x44, 0xBB, 0x8F, 0x02, 0x22, 0x68, 0x63, 0x97, 0xBC, 0x85, 0xBA, 0xA8, 0xF7,
        0xB5, 0x40, 0x68, 0x3C, 0x77, 0x86, 0x6F, 0x4B, 0xD7, 0x88, 0xCA, 0x8A, 0xD7, 0xCE, 0x36, 0xF0,
        0x45, 0x6E, 0xD5, 0x64, 0x79, 0x0F, 0x17, 0xFC, 0x64, 0xDD, 0x10, 0x6F, 0xF3, 0xF5, 0xE0, 0xA6,
        0xC3, 0xFB, 0x1B, 0x8C, 0x29, 0xEF, 0x8E, 0xE5, 0x34, 0xCB, 0xD1, 0x2A, 0xCE, 0x79, 0xC3, 0x9A,
        0x0D, 0x36, 0xEA, 0x01, 0xE0, 0xAA, 0x91, 0x20, 0x54, 0xF0, 0x72, 0xD8, 0x1E, 0xC7, 0x89, 0xD2
    };

    WorldPacket data(SMSG_ADDON_INFO, 4);

    for (AddonsList::iterator itr = m_addonsList.begin(); itr != m_addonsList.end(); ++itr)
    {
        data << uint8(itr->State);

        uint8 crcpub = itr->UsePublicKeyOrCRC;
        data << uint8(crcpub);
        if (crcpub)
        {
            uint8 usepk = (itr->CRC != STANDARD_ADDON_CRC); // If addon is Standard addon CRC
            data << uint8(usepk);
            if (usepk)                                      // if CRC is wrong, add public key (client need it)
            {
                LOG_DEBUG("network", "ADDON: CRC (0x{:x}) for addon {} is wrong (does not match expected 0x{:x}), sending pubkey", itr->CRC, itr->Name, STANDARD_ADDON_CRC);
                data.append(addonPublicKey, sizeof(addonPublicKey));
            }

            data << uint32(0);                              /// @todo: Find out the meaning of this.
        }

        uint8 unk3 = 0;                                     // 0 is sent here
        data << uint8(unk3);
        if (unk3)
        {
            // String, length 256 (null terminated)
            data << uint8(0);
        }
    }

    m_addonsList.clear();

    AddonMgr::BannedAddonList const* bannedAddons = AddonMgr::GetBannedAddons();
    data << uint32(bannedAddons->size());
    for (AddonMgr::BannedAddonList::const_iterator itr = bannedAddons->begin(); itr != bannedAddons->end(); ++itr)
    {
        data << uint32(itr->Id);
        data.append(itr->NameMD5);
        data.append(itr->VersionMD5);
        data << uint32(itr->Timestamp);
        data << uint32(1);  // IsBanned
    }

    SendPacket(&data);
}

void WorldSession::SetPlayer(Player* player)
{
    if (_player != player)
    {
        // Old Player may already be destroyed here. Signal the retained
        // value only, never dereference it or release its durable hold.
        if (_repairProducerSignal) (void)_repairProducerSignal->Interrupt();
        _repairProducerSignal.reset();
        if (_altOwnerAttachmentGeneration != std::numeric_limits<uint64>::max())
            ++_altOwnerAttachmentGeneration;
        _managedReferencePreviewPending=false;
        _exclusiveReferenceChoice={};
        _defaultReferenceChecked=false;
        ClearControlledRelogOffer();
        _repairConfirmation.Clear();
        _confirmedFrozenRepair.reset(); // local value only; never release the durable hold
        _unpublishedRepairCancellation={}; // coordinator retains any original hold
        if (_repairOfferStageActive) _repairOfferStageInterrupted=true;
        _controlledQuoteEpoch=0;
        if (!(_controlledRelogSave.phase==ControlledRelogPhase::Detaching && !player))
            CancelControlledRelogSave();
        _managedReferenceWriterCoverage.store(false);
        _managedReferenceBlockedReported=false;
        // Keep any submitted reward's original plan and detached object
        // for this session's remaining lifetime. Never resume publication
        // against a replacement Player or infer completion from detachment.
        _pendingChallengeRewardCoverage=nullptr;
        _commissionedChallengeRewardCoverage=nullptr;
        _commissionedChallengeDeathCoverage=nullptr;
        _commissionedChallengeBatchCoverage=nullptr;
        _commissionedChallengeSemiCoverage=nullptr;
        _commissionedIpPurchaseCoverage=nullptr; // original retained plan cannot move to another attachment
        _managedIpPurchasePoll=nullptr; // retain pending flag and plan; never replay on replacement
        // Retain original death, penalty and reward plans on detachment; never replay it for
        // a replacement attachment or infer no effect from a disconnect.
        _completedChallengeRewardMail.reset(); // never deliver a result to a replacement attachment
        // The coordinator retains the durable operation for recovery.
        // Never treat a detached session as successful delivery.
        _submittedManagedReferenceChange.reset();
        _preparedManagedReferenceChange.reset();
    }
    _player = player;

    // set m_GUID that can be used while player loggined and later until m_playerRecentlyLogout not reset
    if (_player)
        m_GUIDLow = _player->GetGUID().GetCounter();
}

bool WorldSession::IsAltProgressionOwnerCallback(Player const* player) const
{
    // Check exact current attachment, not merely a thread id or callback.
    // Offline/headless, transfer, loading and closing states require their
    // own explicit recovery path; never enable a purchase there.
    return player && GetPlayer() == player &&
        _altOwnerAttachmentGeneration != std::numeric_limits<uint64>::max() &&
        Acore::CharacterWriteOrdering::OwnerCallbackContext::Matches(this, player, _altOwnerAttachmentGeneration) &&
        player->GetSession() == this && !IsSocketClosed() && !IsHeadless() &&
        !IsKicked() && !PlayerLoading() && !PlayerLogout() && player->IsInWorld() &&
        !player->IsBeingTeleportedNear() && !player->IsBeingTeleportedFar();
}

// Observe the exact original managed snapshot only before SetPlayer
// changes the empty attachment generation. The early persistent-state
// hook runs here; the late pre-inventory hook does not inherit authority.
bool WorldSession::HasManagedPersistentAdmissionOwner(Player const* player) const
{
    namespace W=Acore::CharacterWriteOrdering;
    auto const* observation=_managedPersistentAdmission;
    if (!player || !observation || observation->player!=player ||
        !observation->owner || !observation->key || !observation->holder ||
        !_managedSessionToken || GetPlayer() || !PlayerLoading() ||
        IsHeadless() || IsKicked() || IsSocketClosed() ||
        observation->generation!=_altOwnerAttachmentGeneration ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,observation->generation) ||
        sWorldSessionMgr->GetManagedCharacterCoordinator()!=observation->owner ||
        player->GetSession()!=this || !player->GetGUID().IsPlayer() ||
        player->GetGUID().GetCounter()!=observation->key->guid ||
        observation->key->account!=GetAccountId() ||
        observation->holder->GetAccountId()!=GetAccountId() ||
        observation->holder->GetGuid()!=player->GetGUID())
        return false;
    return observation->owner->MatchesTakenAdmissionSnapshot(*observation->key,*observation->holder,
        {_managedSessionToken,observation->generation});
}

namespace
{
    bool MatchesOriginalChallengeRewardItem(Acore::CharacterWriteOrdering::ManagedChallengeRewardMail const& p,
        Player const& receiver,Item const& item,bool allowOriginalQueue=false)
    {
        // Match the identical fields used by Item::BuildItemRow. The
        // existing owner column is low GUID on this non-crossrealm lane.
        if (receiver.GetGUID().GetRawValue()!=p.fence.key.guid ||
            item.GetOwnerGUID()!=receiver.GetGUID() || item.GetGUID().GetCounter()!=p.item ||
            item.GetEntry()!=p.entry || item.GetCount()!=p.count ||
            item.GetState()!=ITEM_NEW || item.IsInWorld() || (!allowOriginalQueue && item.IsInUpdateQueue()) ||
            item.IsInBag() || item.IsInTrade() || item.IsWrapped() || item.IsNotEmptyBag() ||
            item.GetGuidValue(ITEM_FIELD_CREATOR).GetCounter()!=p.creator ||
            item.GetGuidValue(ITEM_FIELD_GIFTCREATOR).GetCounter()!=p.giftCreator ||
            item.GetUInt32Value(ITEM_FIELD_DURATION)!=p.duration ||
            item.GetUInt32Value(ITEM_FIELD_FLAGS)!=p.flags ||
            item.GetUInt32Value(ITEM_FIELD_DURABILITY)!=p.durability ||
            item.GetUInt32Value(ITEM_FIELD_CREATE_PLAYED_TIME)!=p.played ||
            item.GetItemRandomPropertyId()!=p.randomProperty ||
            item.GetEnchantmentsString()!=p.enchantments || item.GetText()!=p.text)
            return false;
        std::ostringstream charges;
        for (uint8 i=0;i<MAX_ITEM_PROTO_SPELLS;++i)
            charges<<item.GetSpellCharges(i)<<' ';
        return charges.str()==p.charges;
    }

    // Native CreateItem may queue a fresh reward while setting its
    // random properties/enchantments. Accept only its own exact queue
    // entry, not another Item with the same GUID or an inconsistent
    // position. Detach only inside the already-reserved ordered lane.
    bool ChallengeRewardQueueMatches(Player& receiver,Item const& original)
    {
        auto const& queue=receiver.GetItemUpdateQueue();
        size_t matches=0;
        for (auto const* item:queue)
        {
            if (!item) continue;
            if (item==&original)
                ++matches;
            else if (item->GetGUID()==original.GetGUID())
                return false;
        }
        if (!original.IsInUpdateQueue())
            return matches==0;
        auto const pos=original.GetQueuePos();
        return matches==1 && pos<queue.size() && queue[pos]==&original;
    }

    bool ChallengeRewardMailboxVacant(Player& receiver,
        Acore::CharacterWriteOrdering::ManagedChallengeRewardMail const& p,Item const& original)
    {
        if (receiver.GetMail(p.mail) || receiver.GetMItem(p.item) ||
            receiver.GetItemByGuid(original.GetGUID()))
            return false;
        for (auto const* mail:receiver.GetMails())
            for (auto const& attachment:mail->items)
                if (attachment.item_guid==p.item) return false;
        return true;
    }
}

bool WorldSession::MatchesManagedChallengeDeathCoverage(
    Acore::CharacterWriteOrdering::ManagedChallengeHardcoreDeath const& plan,bool reconciled)
{
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const coverage=_commissionedChallengeDeathCoverage;
    if (!coverage || !owner || !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.deathLevel) return false;
    ManagedChallengeHardcoreDeathRequest event{plan.activated,plan.diedAt,plan.schema,plan.handler,
        plan.xpBits,plan.disableLevel,plan.itemRewardAmount,plan.deathLevel};
    if (!coverage(player,event,reconciled) || _commissionedChallengeDeathCoverage!=coverage ||
        !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.deathLevel) return false;
    // Stable legacy slots: Hardcore remains enabled, death marker is set.
    // The commissioned module additionally verifies the full original run.
    return !reconciled || (player->PeekPlayerSetting("mod-challenge-modes",0).value==1 &&
        player->PeekPlayerSetting("mod-challenge-modes",8).value==1);
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeHardcoreDeath(
    ManagedChallengeHardcoreDeathRequest const& event)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Submission=ManagedChallengeMailSubmission;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!owner || !_commissionedChallengeDeathCoverage || _challengeDeathRequestActive ||
        _managedIpPurchaseActive || _pendingManagedIpPurchase ||
        _challengeRewardCreationActive || _heldChallengeRewardCreation || _heldChallengeRewardCreationItem ||
        _pendingChallengeHardcoreDeath || !_managedSessionToken || !IsAltProgressionOwnerCallback(player) ||
        player->IsAlive() || player->GetLevel()!=event.deathLevel ||
        !event.activated || event.diedAt<event.activated || event.schema<1 || event.schema>3 ||
        event.handler!=1 || !event.deathLevel || event.deathLevel>255)
        return {};
    auto const now=GameTime::GetGameTime().count();
    if (now<=0 || event.diedAt>static_cast<uint64>(now)) return {};
    _challengeDeathRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeDeathRequestActive};
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto fence=owner->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),session);
    if (!fence) return {};
    W::ManagedChallengeHardcoreDeath plan{*fence,0,session.generation,event.activated,event.diedAt,
        event.schema,event.handler,event.xpBits,event.disableLevel,event.itemRewardAmount,event.deathLevel};
    if (!MatchesManagedChallengeDeathCoverage(plan,false) || !owner->MatchesAttachedFence(*fence)) return {};
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
        return {};
    plan.operation=ids->Fetch()[0].Get<uint64>();
    if (!W::ManagedChallengeHardcoreDeathSql::Valid(plan) ||
        !MatchesManagedChallengeDeathCoverage(plan,false) || !owner->MatchesAttachedFence(*fence)) return {};
    // Retain exact event even on conservative submission refusal. Never
    // tell the caller to replay or fall back to the legacy death writer.
    _pendingChallengeHardcoreDeath=std::make_shared<W::ManagedChallengeHardcoreDeath const>(plan);
    return {owner->SubmitChallengeHardcoreDeath(plan,session)?Submission::Pending:Submission::Held,plan.operation};
}

WorldSession::ManagedChallengeDeathResult WorldSession::InspectManagedChallengeHardcoreDeath(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeDeathResult;
    using State=W::ManagedCharacterCoordinator::State;
    auto const plan=_pendingChallengeHardcoreDeath;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!operation || !plan || plan->operation!=operation) return Result::Unknown;
    if (!owner || !MatchesManagedCharacterAttachment(*owner,plan->fence,GetPlayer()) ||
        plan->generation!=_altOwnerAttachmentGeneration || !_commissionedChallengeDeathCoverage)
        return Result::Held;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto state=owner->Status(plan->fence.key.guid).value_or(State::Blocked);
    switch (state)
    {
        case State::ChallengeHardcoreDeathSaving:
        case State::ChallengeHardcoreDeathProof:
        case State::ChallengeHardcoreDeathReleaseProof:
            return Result::Pending;
        case State::ChallengeHardcoreDeathHeld:
        case State::ChallengeHardcoreDeathReleaseReady:
            return owner->MatchesChallengeHardcoreDeathHeld(*plan,session,state)?
                Result::NeedsReconciliation:Result::Held;
        default:
            return Result::Held;
    }
}

WorldSession::ManagedChallengeDeathResult WorldSession::ConfirmManagedChallengeHardcoreDeath(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeDeathResult;
    using State=W::ManagedCharacterCoordinator::State;
    if (_challengeDeathRequestActive) return Result::Held;
    auto const status=InspectManagedChallengeHardcoreDeath(operation);
    if (status!=Result::NeedsReconciliation) return status;
    auto const plan=_pendingChallengeHardcoreDeath;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    _challengeDeathRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeDeathRequestActive};
    // Coverage verifies module cache and event before taking the pool
    // gate. Never call module hooks or SQL with that gate locked.
    if (!MatchesManagedChallengeDeathCoverage(*plan,true) || _pendingChallengeHardcoreDeath!=plan)
    {
        owner->BlockChallengeHardcoreDeath(*plan,session);
        return Result::Held;
    }
    auto state=owner->Status(plan->fence.key.guid);
    if (state==State::ChallengeHardcoreDeathHeld)
    {
        auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
        if (!stamp) return Result::Pending;
        return owner->BeginChallengeHardcoreDeathRelease(*plan,session,*stamp)?
            Result::Pending:Result::Held;
    }
    auto stamp=owner->ReadChallengeHardcoreDeathReleaseStamp(*plan,session);
    if (!stamp) return Result::Held;
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(*stamp,changed);
    if (!gate.owns_lock())
    {
        if (changed) owner->BlockChallengeHardcoreDeath(*plan,session);
        return changed?Result::Held:Result::Pending;
    }
    if (_pendingChallengeHardcoreDeath!=plan || !MatchesManagedCharacterAttachment(*owner,plan->fence,player) ||
        player->IsAlive() || player->GetLevel()!=plan->deathLevel ||
        player->PeekPlayerSetting("mod-challenge-modes",0).value!=1 ||
        player->PeekPlayerSetting("mod-challenge-modes",8).value!=1)
    {
        owner->BlockChallengeHardcoreDeath(*plan,session);
        return Result::Held;
    }
    if (!owner->CompleteChallengeHardcoreDeathRelease(*plan,session)) return Result::Held;
    _pendingChallengeHardcoreDeath.reset();
    return Result::Verified;
}

// Compare all original equipment slots, including empty slots.
bool WorldSession::MatchesManagedChallengeSemiPreimage(
    Acore::CharacterWriteOrdering::ManagedChallengeSemiPenalty const& plan)
{
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const coverage=_commissionedChallengeSemiCoverage;
    if (!coverage || !owner || !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.request.deathLevel || player->GetMoney()!=plan.request.money ||
        player->GetTradeData() || player->m_itemUpdateQueueBlocked)
        return false;
    if (!coverage(player,plan.request,false) || _commissionedChallengeSemiCoverage!=coverage ||
        !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.request.deathLevel || player->GetMoney()!=plan.request.money ||
        player->GetTradeData() || player->m_itemUpdateQueueBlocked)
        return false;
    static_assert(EQUIPMENT_SLOT_END==19);
    for (uint8 slot=0;slot<EQUIPMENT_SLOT_END;++slot)
    {
        auto const& expected=plan.request.worn[slot];
        auto const* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,slot);
        if (bool(item)!=bool(expected.item)) return false;
        if (item && (!item->IsEquipped() || item->GetOwnerGUID()!=player->GetGUID() ||
            item->GetGUID().GetCounter()!=expected.item || item->GetEntry()!=expected.entry ||
            item->GetCount()!=expected.count || item->GetBagSlot()!=INVENTORY_SLOT_BAG_0 || item->GetSlot()!=slot))
            return false;
    }
    return true;
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeSemiIntent(
    Acore::CharacterWriteOrdering::ChallengeSemiPenaltyRequest const& request)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Submission=ManagedChallengeMailSubmission;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!owner || !_commissionedChallengeSemiCoverage || _challengeSemiRequestActive ||
        _managedIpPurchaseActive || _pendingManagedIpPurchase ||
        _challengeRewardCreationActive || _heldChallengeRewardCreation || _heldChallengeRewardCreationItem ||
        _pendingChallengeSemiPenalty || _pendingChallengeHardcoreDeath || _pendingChallengeRewardBatch ||
        _pendingChallengeRewardMail || _completedChallengeRewardMail ||
        !_managedSessionToken || !IsAltProgressionOwnerCallback(player) ||
        !W::ManagedChallengeSemiPenaltySql::ValidRequest(request)) return {};
    auto const now=GameTime::GetGameTime().count();
    if (now<=0 || request.diedAt>static_cast<uint64>(now)) return {};
    _challengeSemiRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeSemiRequestActive};
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto fence=owner->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),session);
    if (!fence) return {};
    W::ManagedChallengeSemiPenalty plan{*fence,0,session.generation,request};
    if (!MatchesManagedChallengeSemiPreimage(plan) || !owner->MatchesAttachedFence(*fence)) return {};
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull()) return {};
    plan.operation=ids->Fetch()[0].Get<uint64>();
    if (!W::ManagedChallengeSemiPenaltySql::Valid(plan) ||
        !MatchesManagedChallengeSemiPreimage(plan) || !owner->MatchesAttachedFence(*fence)) return {};
    _pendingChallengeSemiPenalty=std::make_shared<W::ManagedChallengeSemiPenalty const>(plan);
    return {owner->SubmitChallengeSemiIntent(std::move(plan),session)?
        Submission::Pending:Submission::Held,_pendingChallengeSemiPenalty->operation};
}

WorldSession::ManagedChallengeSemiIntentResult WorldSession::InspectManagedChallengeSemiIntent(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeSemiIntentResult;
    using State=W::ManagedCharacterCoordinator::State;
    auto const plan=_pendingChallengeSemiPenalty;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!operation || !plan || plan->operation!=operation) return Result::Unknown;
    if (!owner || !_commissionedChallengeSemiCoverage ||
        !MatchesManagedCharacterAttachment(*owner,plan->fence,GetPlayer()) ||
        plan->generation!=_altOwnerAttachmentGeneration) return Result::Held;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    switch (owner->Status(plan->fence.key.guid).value_or(State::Blocked))
    {
        case State::ChallengeSemiIntentSaving:
        case State::ChallengeSemiIntentProof:
            return Result::Pending;
        case State::ChallengeSemiIntentHeld:
            return owner->MatchesChallengeSemiIntentHeld(*plan,session)?
                Result::IntentVerified:Result::Held;
        default:
            return Result::Held;
    }
}

bool WorldSession::MatchesManagedChallengeSemiPostimage(
    Acore::CharacterWriteOrdering::ManagedChallengeSemiPenalty const& plan,bool checkCoverage)
{
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const coverage=_commissionedChallengeSemiCoverage;
    if (!coverage || !owner || !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.request.deathLevel || player->GetMoney()!=0 ||
        player->GetTradeData() || player->m_itemUpdateQueueBlocked)
        return false;
    if (checkCoverage && (!coverage(player,plan.request,true) ||
        _commissionedChallengeSemiCoverage!=coverage ||
        !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation || player->IsAlive() ||
        player->GetLevel()!=plan.request.deathLevel || player->GetMoney()!=0 ||
        player->GetTradeData() || player->m_itemUpdateQueueBlocked)) return false;
    for (uint8 slot=0;slot<EQUIPMENT_SLOT_END;++slot)
        if (player->GetItemByPos(INVENTORY_SLOT_BAG_0,slot)) return false;
    for (auto const& row:plan.request.worn)
        if (row.item)
        {
            if (player->GetItemByGuid(ObjectGuid::Create<HighGuid::Item>(row.item))) return false;
            for (auto const* item:player->m_itemUpdateQueue)
                if (item && item->GetGUID().GetCounter()==row.item) return false;
        }
    return true;
}

// One fixed continuation for the original acknowledged creature-death
// event. No raw module SQL, no public destruction callback, no retry
// after an uncertain effect or a consumed native object.
WorldSession::ManagedChallengeSemiPenaltyResult WorldSession::AdvanceManagedChallengeSemiPenalty(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeSemiPenaltyResult;
    using State=W::ManagedCharacterCoordinator::State;
    auto const plan=_pendingChallengeSemiPenalty;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!operation || !plan || plan->operation!=operation) return Result::Unknown;
    if (!owner || !_commissionedChallengeSemiCoverage || _challengeSemiRequestActive ||
        !MatchesManagedCharacterAttachment(*owner,plan->fence,player) ||
        plan->generation!=_altOwnerAttachmentGeneration) return Result::Held;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    _challengeSemiRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeSemiRequestActive};
    auto const state=owner->Status(plan->fence.key.guid).value_or(State::Blocked);
    switch (state)
    {
        case State::ChallengeSemiIntentSaving:
        case State::ChallengeSemiIntentProof:
        case State::ChallengeSemiEffectSaving:
        case State::ChallengeSemiEffectProof:
        case State::ChallengeSemiEffectReleaseProof:
            return Result::Pending;
        case State::ChallengeSemiIntentHeld:
        {
            if (!MatchesManagedChallengeSemiPreimage(*plan) || _pendingChallengeSemiPenalty!=plan ||
                !owner->MatchesChallengeSemiIntentHeld(*plan,session))
            { owner->BlockChallengeSemiPenalty(*plan,session); return Result::Held; }
            // Native player mutation only inside the already continued
            // original ticket. Complete producer coverage must stay held.
            return owner->SubmitChallengeSemiEffect(*plan,session,
                [this,player,plan](CharacterDatabaseTransaction const& tx)
                {
                    if (GetPlayer()!=player || _pendingChallengeSemiPenalty!=plan ||
                        !MatchesManagedChallengeSemiPreimage(*plan)) return false;
                    return player->AppendManagedSemiPenaltyEffect(tx,plan->request) &&
                        GetPlayer()==player && _pendingChallengeSemiPenalty==plan &&
                        MatchesManagedChallengeSemiPostimage(*plan,true);
                })?Result::Pending:Result::Held;
        }
        case State::ChallengeSemiEffectHeld:
        case State::ChallengeSemiEffectReleaseReady:
            break;
        default:
            return Result::Held;
    }
    if (!owner->MatchesChallengeSemiEffectHeld(*plan,session,state) ||
        !MatchesManagedChallengeSemiPostimage(*plan,true) || _pendingChallengeSemiPenalty!=plan)
    { owner->BlockChallengeSemiPenalty(*plan,session); return Result::Held; }
    if (state==State::ChallengeSemiEffectHeld)
    {
        auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
        if (!stamp) return Result::Pending;
        return owner->BeginChallengeSemiEffectRelease(*plan,session,*stamp)?Result::Pending:Result::Held;
    }
    auto stamp=owner->ReadChallengeSemiEffectReleaseStamp(*plan,session);
    if (!stamp) return Result::Held;
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(*stamp,changed);
    if (!gate.owns_lock())
    {
        if (changed) owner->BlockChallengeSemiPenalty(*plan,session);
        return changed?Result::Held:Result::Pending;
    }
    // No module coverage callback or SQL under the pool gate.
    if (_pendingChallengeSemiPenalty!=plan || !MatchesManagedChallengeSemiPostimage(*plan,false))
    { owner->BlockChallengeSemiPenalty(*plan,session); return Result::Held; }
    if (!owner->CompleteChallengeSemiEffectRelease(*plan,session)) return Result::Held;
    _pendingChallengeSemiPenalty.reset();
    return Result::Verified;
}

bool WorldSession::MatchesManagedChallengeBatchCoverage(
    Acore::CharacterWriteOrdering::ManagedChallengeRewardBatch const& plan,bool reconciled)
{
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const coverage=_commissionedChallengeBatchCoverage;
    if (!coverage || !owner || !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation ||
        player->GetLevel()!=plan.request.observedLevel) return false;
    if (!coverage(player,plan.request,reconciled) || _commissionedChallengeBatchCoverage!=coverage ||
        !MatchesManagedCharacterAttachment(*owner,plan.fence,player) ||
        _altOwnerAttachmentGeneration!=plan.generation ||
        player->GetLevel()!=plan.request.observedLevel) return false;
    return true;
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeRewardBatch(
    Acore::CharacterWriteOrdering::ChallengeRewardRequest const& request)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Submission=ManagedChallengeMailSubmission;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!owner || !_commissionedChallengeBatchCoverage || _challengeBatchRequestActive ||
        _managedIpPurchaseActive || _pendingManagedIpPurchase ||
        _challengeRewardCreationActive || _heldChallengeRewardCreation || _heldChallengeRewardCreationItem ||
        _pendingChallengeRewardBatch || _pendingChallengeHardcoreDeath ||
        _pendingChallengeRewardMail || _completedChallengeRewardMail ||
        !_managedSessionToken || !IsAltProgressionOwnerCallback(player) ||
        player->GetLevel()!=request.observedLevel ||
        !W::ManagedChallengeRewardBatchSql::ValidRequest(request)) return {};
    auto const now=GameTime::GetGameTime().count();
    if (now<=0 || request.requestedAt>static_cast<uint64>(now)) return {};
    _challengeBatchRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeBatchRequestActive};
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto fence=owner->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),session);
    if (!fence) return {};
    W::ManagedChallengeRewardBatch plan{*fence,0,session.generation,request};
    if (!MatchesManagedChallengeBatchCoverage(plan,false) || !owner->MatchesAttachedFence(*fence)) return {};
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
        return {};
    plan.operation=ids->Fetch()[0].Get<uint64>();
    if (!W::ManagedChallengeRewardBatchSql::Valid(plan) ||
        !MatchesManagedChallengeBatchCoverage(plan,false) || !owner->MatchesAttachedFence(*fence)) return {};
    _pendingChallengeRewardBatch=std::make_shared<W::ManagedChallengeRewardBatch const>(plan);
    return {owner->SubmitChallengeRewardBatch(std::move(plan),session)?
        Submission::Pending:Submission::Held,_pendingChallengeRewardBatch->operation};
}

WorldSession::ManagedChallengeRewardBatchResult WorldSession::InspectManagedChallengeRewardBatch(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeRewardBatchResult;
    using State=W::ManagedCharacterCoordinator::State;
    auto const plan=_pendingChallengeRewardBatch;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!operation || !plan || plan->operation!=operation) return Result::Unknown;
    if (!owner || !MatchesManagedCharacterAttachment(*owner,plan->fence,GetPlayer()) ||
        plan->generation!=_altOwnerAttachmentGeneration || !_commissionedChallengeBatchCoverage)
        return Result::Held;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto state=owner->Status(plan->fence.key.guid).value_or(State::Blocked);
    switch (state)
    {
        case State::ChallengeRewardBatchSaving:
        case State::ChallengeRewardBatchProof:
        case State::ChallengeRewardBatchReleaseProof:
            return Result::Pending;
        case State::ChallengeRewardBatchHeld:
        case State::ChallengeRewardBatchReleaseReady:
            return owner->MatchesChallengeRewardBatchHeld(*plan,session,state)?
                Result::NeedsReconciliation:Result::Held;
        default:
            return Result::Held;
    }
}

WorldSession::ManagedChallengeRewardBatchResult WorldSession::ConfirmManagedChallengeRewardBatch(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeRewardBatchResult;
    using State=W::ManagedCharacterCoordinator::State;
    if (_challengeBatchRequestActive) return Result::Held;
    auto const status=InspectManagedChallengeRewardBatch(operation);
    if (status!=Result::NeedsReconciliation) return status;
    auto const plan=_pendingChallengeRewardBatch;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    _challengeBatchRequestActive=true;
    struct Reset { bool& active; ~Reset(){active=false;} } reset{_challengeBatchRequestActive};
    // Module verifies full original run and ledger and reconciles native
    // titles/talents/achievements or completion restrictions ONCE, before
    // this call. The independent coverage check must be local-only.
    if (!MatchesManagedChallengeBatchCoverage(*plan,true) || _pendingChallengeRewardBatch!=plan)
    {
        owner->BlockChallengeRewardBatch(*plan,session);
        return Result::Held;
    }
    auto state=owner->Status(plan->fence.key.guid);
    if (state==State::ChallengeRewardBatchHeld)
    {
        auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
        if (!stamp) return Result::Pending;
        return owner->BeginChallengeRewardBatchRelease(*plan,session,*stamp)?
            Result::Pending:Result::Held;
    }
    auto stamp=owner->ReadChallengeRewardBatchReleaseStamp(*plan,session);
    if (!stamp) return Result::Held;
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(*stamp,changed);
    if (!gate.owns_lock())
    {
        if (changed) owner->BlockChallengeRewardBatch(*plan,session);
        return changed?Result::Held:Result::Pending;
    }
    if (_pendingChallengeRewardBatch!=plan || !MatchesManagedCharacterAttachment(*owner,plan->fence,player) ||
        player->GetLevel()!=plan->request.observedLevel)
    {
        owner->BlockChallengeRewardBatch(*plan,session);
        return Result::Held;
    }
    if (!owner->CompleteChallengeRewardBatchRelease(*plan,session)) return Result::Held;
    _pendingChallengeRewardBatch.reset();
    return Result::Verified;
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeRewardMail(
    ManagedChallengeMailRequest request,std::unique_ptr<Item>& original)
{
    if (_managedIpPurchaseActive || _pendingManagedIpPurchase ||
        _challengeRewardCreationActive || _heldChallengeRewardCreation || _heldChallengeRewardCreationItem)
        return {};
    return RequestManagedChallengeRewardMailInternal(std::move(request),original,0);
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeRewardMail(
    ManagedChallengeMailRequest request)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Submission=ManagedChallengeMailSubmission;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const coverage=_commissionedChallengeRewardCoverage;
    if (!coordinator || !coverage || _managedIpPurchaseActive || _pendingManagedIpPurchase ||
        _challengeRewardCreationActive || _challengeRewardRequestActive ||
        _challengeRewardCaptureActive || _heldChallengeRewardCreation || _heldChallengeRewardCreationItem ||
        _pendingChallengeRewardMail || _pendingChallengeRewardItem || _completedChallengeRewardMail ||
        _pendingChallengeHardcoreDeath || _pendingChallengeRewardBatch || _pendingChallengeSemiPenalty ||
        !_managedSessionToken || !IsAltProgressionOwnerCallback(player) ||
        !player->GetGUID().IsPlayer() || !request.activated || !request.schema || !request.handler ||
        request.level<2 || request.level>player->GetLevel() ||
        (request.disableLevel && request.level>request.disableLevel) ||
        request.rule.empty() || request.rule.size()>64 ||
        request.rule.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=std::string::npos ||
        !request.entry || !request.count || player->m_itemUpdateQueueBlocked)
        return {};
    auto const* proto=sObjectMgr->GetItemTemplate(request.entry);
    if (!proto || request.count>proto->GetMaxStackSize()) return {};
    auto const generation=_altOwnerAttachmentGeneration;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,generation};
    auto fence=coordinator->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),attachment);
    if (!fence) return {};
    auto sameOwner=[&]()
    {
        return _commissionedChallengeRewardCoverage==coverage &&
            generation==_altOwnerAttachmentGeneration &&
            MatchesManagedCharacterAttachment(*coordinator,*fence,player) &&
            coordinator->MatchesAttachedFence(*fence) && !player->m_itemUpdateQueueBlocked &&
            request.level<=player->GetLevel();
    };
    _challengeRewardCreationActive=true;
    struct ResetCreation { bool& active; ~ResetCreation(){active=false;} } reset{_challengeRewardCreationActive};
    // The independent coverage must include actual Item::Create and
    // random-property/creation hook side effects, before any creation.
    if (!sameOwner() || !coverage(player) || !sameOwner()) return {};
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull()) return {};
    auto const operation=ids->Fetch()[0].Get<uint64>();
    if (!operation || !sameOwner()) return {};
    W::ManagedChallengeRewardMail preflight{};
    preflight.fence=*fence; preflight.operation=operation; preflight.generation=generation;
    preflight.activated=request.activated; preflight.schema=request.schema; preflight.handler=request.handler;
    preflight.xpBits=request.xpBits; preflight.disableLevel=request.disableLevel; preflight.level=request.level;
    preflight.rule=request.rule; preflight.entry=request.entry; preflight.count=request.count;
    auto eligible=CharacterDatabase.Query("SELECT IF(({}),1,0)",W::ManagedChallengeRewardMailSql::CreationEligibility(preflight));
    if (!eligible || eligible->GetRowCount()!=1 || eligible->GetFieldCount()!=1 ||
        eligible->Fetch()[0].IsNull() || eligible->Fetch()[0].Get<uint32>()!=1 ||
        !sameOwner() || !coverage(player) || !sameOwner()) return {};
    // From here on retain the immutable attempt even if native creation
    // refuses or throws. The exact object is retained before Create.
    _heldChallengeRewardCreation.emplace(RetainedChallengeRewardCreation{
        operation,generation,fence->key.guid,fence->key.account,request,
        std::make_shared<W::DurableCharacterFence const>(*fence)});
    try
    {
        auto* item=Item::CreateItemInternal(request.entry,request.count,player,false,0,
            &_heldChallengeRewardCreationItem);
        if (!item || item!=_heldChallengeRewardCreationItem.get() || !sameOwner() ||
            item->IsInUpdateQueue() || !ChallengeRewardQueueMatches(*player,*item) ||
            !coverage(player) || !sameOwner())
            return {Submission::Held,operation};
        auto result=RequestManagedChallengeRewardMailInternal(std::move(request),_heldChallengeRewardCreationItem,operation);
        if (result.state==Submission::Pending && result.operation==operation &&
            !_heldChallengeRewardCreationItem)
        {
            _heldChallengeRewardCreation.reset();
            return result;
        }
        // No reissue or ordinary save, including pre-publication refusal.
        return {Submission::Held,operation};
    }
    catch (...) { return {Submission::Held,operation}; }
}

WorldSession::ManagedChallengeMailSubmissionResult WorldSession::RequestManagedChallengeRewardMailInternal(
    ManagedChallengeMailRequest request,std::unique_ptr<Item>& original,uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Submission=ManagedChallengeMailSubmission;
    auto const coverage=_commissionedChallengeRewardCoverage;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto* originalItem=original.get();
    if (operation && (!_challengeRewardCreationActive || !_heldChallengeRewardCreation ||
        _heldChallengeRewardCreation->operation!=operation ||
        _heldChallengeRewardCreation->generation!=_altOwnerAttachmentGeneration ||
        _heldChallengeRewardCreation->request!=request ||
        &_heldChallengeRewardCreationItem!=&original || !_heldChallengeRewardCreation->fence ||
        !coordinator || !coordinator->MatchesAttachedFence(*_heldChallengeRewardCreation->fence) ||
        !MatchesManagedCharacterAttachment(*coordinator,*_heldChallengeRewardCreation->fence,player)))
        return {};
    if (!operation && (_challengeRewardCreationActive || _heldChallengeRewardCreation ||
        _heldChallengeRewardCreationItem)) return {};
    if (_challengeRewardRequestActive || _challengeRewardCaptureActive || _pendingChallengeRewardMail ||
        _pendingChallengeRewardItem || _completedChallengeRewardMail || !coverage || !coordinator ||
        !_managedSessionToken || !IsAltProgressionOwnerCallback(player) || !originalItem ||
        !player->GetGUID().IsPlayer() || !request.activated || !request.schema || !request.handler ||
        request.level<2 || request.level>player->GetLevel() ||
        (request.disableLevel && request.level>request.disableLevel) ||
        request.rule.empty() || request.rule.size()>64 ||
        request.rule.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=std::string::npos ||
        !request.entry || !request.count || originalItem->GetEntry()!=request.entry ||
        originalItem->GetCount()!=request.count || !originalItem->GetTemplate() ||
        request.count>originalItem->GetTemplate()->GetMaxStackSize())
        return {};

    _challengeRewardRequestActive=true;
    struct ResetRequest { bool& active; ~ResetRequest(){active=false;} } reset{_challengeRewardRequestActive};
    auto const generation=_altOwnerAttachmentGeneration;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,generation};
    auto fence=coordinator->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),attachment);
    if (!fence) return {};
    auto sameOwner=[&]()
    {
        return _commissionedChallengeRewardCoverage==coverage &&
            original.get()==originalItem && generation==_altOwnerAttachmentGeneration &&
            MatchesManagedCharacterAttachment(*coordinator,*fence,player) &&
            coordinator->MatchesAttachedFence(*fence);
    };
    if (!sameOwner() || !coverage(player) || !sameOwner()) return {};

    W::ManagedChallengeRewardMail plan{};
    plan.fence=*fence;
    plan.generation=generation;
    plan.activated=request.activated;
    plan.schema=request.schema;
    plan.handler=request.handler;
    plan.xpBits=request.xpBits;
    plan.disableLevel=request.disableLevel;
    plan.level=request.level;
    plan.rule=request.rule;
    plan.entry=request.entry;
    plan.count=request.count;
    auto const itemGuid=originalItem->GetGUID().GetCounter();
    if (!itemGuid || itemGuid>std::numeric_limits<uint32>::max()) return {};
    plan.item=static_cast<uint32>(itemGuid);
    plan.creator=originalItem->GetGuidValue(ITEM_FIELD_CREATOR).GetCounter();
    plan.giftCreator=originalItem->GetGuidValue(ITEM_FIELD_GIFTCREATOR).GetCounter();
    plan.duration=originalItem->GetUInt32Value(ITEM_FIELD_DURATION);
    plan.flags=originalItem->GetUInt32Value(ITEM_FIELD_FLAGS);
    plan.durability=originalItem->GetUInt32Value(ITEM_FIELD_DURABILITY);
    plan.played=originalItem->GetUInt32Value(ITEM_FIELD_CREATE_PLAYED_TIME);
    plan.randomProperty=originalItem->GetItemRandomPropertyId();
    plan.enchantments=originalItem->GetEnchantmentsString();
    plan.text=originalItem->GetText();
    std::ostringstream charges;
    for (uint8 i=0;i<MAX_ITEM_PROTO_SPELLS;++i)
        charges<<originalItem->GetSpellCharges(i)<<' ';
    plan.charges=charges.str();
    if (!MatchesOriginalChallengeRewardItem(plan,*player,*originalItem,true) ||
        player->m_itemUpdateQueueBlocked || !ChallengeRewardQueueMatches(*player,*originalItem))
        return {};

    if (operation)
        plan.operation=operation;
    else
    {
        auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
        if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
            return {};
        plan.operation=ids->Fetch()[0].Get<uint64>();
    }
    if (!plan.operation || !sameOwner()) return {};
    plan.mail=sObjectMgr->GenerateMailID();
    auto const now=GameTime::GetGameTime().count();
    if (now<=0 || static_cast<uint64>(now)<request.activated ||
        static_cast<uint64>(now)>std::numeric_limits<uint32>::max()) return {};
    MailDraft draft("Challenge milestone reward","Your earned challenge reward.");
    draft.AddItem(originalItem);
    auto const lifetime=draft.ResolveExpirationDelay(MailSender(uint32(34337)),0);
    if (!lifetime || lifetime>std::numeric_limits<uint32>::max()-static_cast<uint64>(now))
        return {};
    plan.claimed=static_cast<uint64>(now);
    plan.delivered=static_cast<uint32>(now);
    plan.expires=plan.delivered+lifetime;
    if (!W::ManagedChallengeRewardMailSql::Valid(plan) || !sameOwner() ||
        !coverage(player) || !sameOwner()) return {};

    // The private adapter may retain an uncertain lane even on refusal.
    // Return the original operation ID, never authorize a second award.
    return {SubmitManagedChallengeRewardMail(plan,original,coverage) ?
        Submission::Pending : Submission::Held,plan.operation};
}

bool WorldSession::SubmitManagedChallengeRewardMail(
    Acore::CharacterWriteOrdering::ManagedChallengeRewardMail const& plan,std::unique_ptr<Item>& original,
    ChallengeRewardCoverageCheck coverage)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (_challengeRewardCaptureActive || _pendingChallengeRewardMail || _pendingChallengeRewardItem ||
        _completedChallengeRewardMail ||
        !coverage || !coordinator || !original ||
        !W::ManagedChallengeRewardMailSql::Valid(plan) ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        plan.generation!=_altOwnerAttachmentGeneration ||
        !MatchesOriginalChallengeRewardItem(plan,*player,*original,true) ||
        !ChallengeRewardMailboxVacant(*player,plan,*original) ||
        player->m_itemUpdateQueueBlocked || !ChallengeRewardQueueMatches(*player,*original))
        return false;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    _challengeRewardCaptureActive=true;
    struct ResetCapture { bool& active; ~ResetCapture(){active=false;} } reset{_challengeRewardCaptureActive};
    if (!coverage(player) || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    // Allocate the immutable retained plan BEFORE any transaction is
    // published, so successful submission cannot lose it on allocation.
    auto retained=std::make_shared<W::ManagedChallengeRewardMail const>(plan);
    // The existing mail hook runs once inside reserved preparation.
    // Its producer coverage must be reviewed independently before entry.
    // The caller retains unique ownership on refusal; never delete
    // a still-queued item or fall back to ordinary SaveToDB.
    // No queue mutation before lane reservation.
    bool const submitted=coordinator->SubmitChallengeRewardMail(*retained,session,[&](CharacterDatabaseTransaction const& tx)
    {
        auto const& captured=*retained;
        // The coordinator deliberately refuses reentrant lookups while
        // staging. Its retained lane/fence is checked before _pumping;
        // recheck only local owner context here, never reenter FindKey.
        if (sWorldSessionMgr->GetManagedCharacterCoordinator()!=coordinator ||
            !IsAltProgressionOwnerCallback(player) ||
            !_managedSessionToken || _managedSessionToken!=session.token ||
            _altOwnerAttachmentGeneration!=session.generation ||
            !MatchesOriginalChallengeRewardItem(captured,*player,*original,true) ||
            !ChallengeRewardMailboxVacant(*player,captured,*original) ||
            player->m_itemUpdateQueueBlocked || !ChallengeRewardQueueMatches(*player,*original))
            return false;
        if (original->IsInUpdateQueue())
            original->RemoveFromUpdateQueueOf(player);
        if (!MatchesOriginalChallengeRewardItem(captured,*player,*original) ||
            !ChallengeRewardQueueMatches(*player,*original))
            return false;
        MailDraft draft("Challenge milestone reward","Your earned challenge reward.");
        draft.AddItem(original.get());
        if (!draft.CheckManagedChallengeRewardHook(player,*original,captured.delivered,captured.expires))
            return false;
        // Hooks may change the item, attachment or local queue. Verify
        // the original immutable plan again before appending any mail
        // rows. This does not undo side effects of unreviewed hooks.
        if (sWorldSessionMgr->GetManagedCharacterCoordinator()!=coordinator ||
            !IsAltProgressionOwnerCallback(player) ||
            _managedSessionToken!=session.token ||
            _altOwnerAttachmentGeneration!=session.generation ||
            !MatchesOriginalChallengeRewardItem(captured,*player,*original) ||
            !ChallengeRewardMailboxVacant(*player,captured,*original) ||
            !ChallengeRewardQueueMatches(*player,*original))
            return false;
        if (!coverage(player) || !IsAltProgressionOwnerCallback(player) ||
            _managedSessionToken!=session.token || _altOwnerAttachmentGeneration!=session.generation)
            return false;
        return draft.AppendManagedChallengeRewardRows(tx,player->GetGUID(),captured.item,
            captured.entry,captured.count,captured.mail,captured.delivered,captured.expires);
    });
    if (!submitted)
        return false;
    _pendingChallengeRewardMail=std::move(retained);
    _pendingChallengeRewardItem=std::move(original);
    _pendingChallengeRewardCoverage=coverage;
    return true;
}

void WorldSession::PollManagedChallengeRewardMail()
{
    namespace W=Acore::CharacterWriteOrdering;
    using State=W::ManagedCharacterCoordinator::State;
    auto const plan=_pendingChallengeRewardMail;
    auto const coverage=_pendingChallengeRewardCoverage;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!plan || !_pendingChallengeRewardItem || !coverage || !owner ||
        !MatchesManagedCharacterAttachment(*owner,plan->fence,player) ||
        plan->generation!=_altOwnerAttachmentGeneration)
        return;
    auto const state=owner->Status(plan->fence.key.guid);
    if (state!=State::ChallengeRewardMailHeld && state!=State::ChallengeRewardMailReleaseReady)
        return;

    // Only the exact original session can continue. Recheck coverage
    // before requesting the fresh proof and before local publication,
    // never while holding the pool's publication mutex.
    if (!coverage(player) || _pendingChallengeRewardCoverage!=coverage ||
        _pendingChallengeRewardMail!=plan ||
        !MatchesManagedCharacterAttachment(*owner,plan->fence,player) ||
        plan->generation!=_altOwnerAttachmentGeneration)
    {
        _pendingChallengeRewardCoverage=nullptr;
        return; // original durable lane remains held for recovery
    }
    if (state==State::ChallengeRewardMailHeld)
    {
        BeginManagedChallengeRewardRelease(*plan,*_pendingChallengeRewardItem,true);
        return;
    }
    if (PublishManagedChallengeRewardMail(*plan,_pendingChallengeRewardItem,true))
    {
        // Retain the exact verified result until the original owner
        // consumes it. No new reward can replace it in the meantime.
        _completedChallengeRewardMail=plan;
        _pendingChallengeRewardMail.reset();
        _pendingChallengeRewardCoverage=nullptr;
    }
    else if (!_pendingChallengeRewardItem)
        _pendingChallengeRewardCoverage=nullptr; // insertion occurred; do not replay
}

WorldSession::ManagedChallengeMailResult WorldSession::TakeManagedChallengeMailResult(uint64 operation)
{
    namespace W=Acore::CharacterWriteOrdering;
    using Result=ManagedChallengeMailResult;
    using State=W::ManagedCharacterCoordinator::State;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!operation || !owner || !_managedSessionToken ||
        !IsAltProgressionOwnerCallback(player) || !player->GetGUID().IsPlayer())
        return Result::Unknown;

    auto matchesOriginal=[&](W::ManagedChallengeRewardMail const& p)
    {
        return p.operation==operation && p.generation==_altOwnerAttachmentGeneration &&
            p.fence.key.guid==player->GetGUID().GetCounter() &&
            p.fence.key.account==GetAccountId();
    };
    auto const completed=_completedChallengeRewardMail;
    if (completed && matchesOriginal(*completed))
    {
        // This is a historical result, not a new permission to grant.
        // A later verified save under the SAME original owner may advance
        // the revision without undoing the already delivered reward.
        auto const& before=completed->fence;
        auto current=owner->ReadAttachedFence(before.key.guid,before.key.account,
            {_managedSessionToken,_altOwnerAttachmentGeneration});
        if (!current || current->epoch!=before.epoch || current->key.token!=before.key.token ||
            current->revision<=before.revision)
            return Result::Held;
        _completedChallengeRewardMail.reset();
        return Result::Verified;
    }

    // An original creation that never reached a positive submission is
    // still held, not proof of absence or permission to create again.
    if (_heldChallengeRewardCreation && _heldChallengeRewardCreation->operation==operation &&
        _heldChallengeRewardCreation->generation==_altOwnerAttachmentGeneration &&
        _heldChallengeRewardCreation->guid==player->GetGUID().GetCounter() &&
        _heldChallengeRewardCreation->account==GetAccountId())
        return Result::Held;
    auto const pending=_pendingChallengeRewardMail;
    if (!pending || !matchesOriginal(*pending))
        return Result::Unknown;
    if (!_pendingChallengeRewardCoverage || !_pendingChallengeRewardItem ||
        !MatchesManagedCharacterAttachment(*owner,pending->fence,player))
        return Result::Held;
    switch (owner->Status(pending->fence.key.guid).value_or(State::Blocked))
    {
        case State::ChallengeRewardMailSaving:
        case State::ChallengeRewardMailProof:
        case State::ChallengeRewardMailHeld:
        case State::ChallengeRewardMailReleaseProof:
        case State::ChallengeRewardMailReleaseReady:
            return Result::Pending;
        default:
            return Result::Held;
    }
}

bool WorldSession::BeginManagedChallengeRewardRelease(
    Acore::CharacterWriteOrdering::ManagedChallengeRewardMail const& plan,Item const& original,
    bool exclusiveCoverageStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveCoverageStillVerified || !coordinator ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        !MatchesOriginalChallengeRewardItem(plan,*player,original) ||
        !ChallengeRewardMailboxVacant(*player,plan,original) ||
        !ChallengeRewardQueueMatches(*player,original))
        return false;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    return stamp && coordinator->BeginChallengeRewardMailRelease(plan,session,*stamp);
}

bool WorldSession::PublishManagedChallengeRewardMail(
    Acore::CharacterWriteOrdering::ManagedChallengeRewardMail const& plan,std::unique_ptr<Item>& original,
    bool exclusiveCoverageStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const session{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto stamp=coordinator->ReadChallengeRewardReleaseStamp(plan,session);
    if (!stamp) return false;
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(*stamp,changed);
    if (!gate.owns_lock())
    {
        if (changed) coordinator->BlockChallengeRewardRelease(plan,session);
        return false;
    }
    if (!exclusiveCoverageStillVerified || !original ||
        plan.expires<=static_cast<uint64>(GameTime::GetGameTime().count()) ||
        !MatchesOriginalChallengeRewardItem(plan,*player,*original) ||
        !ChallengeRewardMailboxVacant(*player,plan,*original) ||
        !ChallengeRewardQueueMatches(*player,*original))
    {
        coordinator->BlockChallengeRewardRelease(plan,session);
        return false;
    }

    // Preallocate the exact persisted mailbox entry. The original Item
    // stays uniquely owned until both local containers accept it.
    // An allocation failure must not leave a dangling item or mail row.
    try
    {
        auto mail=std::make_unique<Mail>();
        mail->messageID=plan.mail;
        mail->mailTemplateId=0;
        mail->subject="Challenge milestone reward";
        mail->body="Your earned challenge reward.";
        mail->money=0; mail->COD=0;
        mail->AddItem(plan.item,plan.entry);
        mail->messageType=MAIL_CREATURE;
        mail->stationery=MAIL_STATIONERY_DEFAULT;
        mail->sender=34337;
        mail->receiver=plan.fence.key.guid;
        mail->expire_time=plan.expires;
        mail->deliver_time=plan.delivered;
        mail->checked=MAIL_CHECK_MASK_COPIED;
        mail->state=MAIL_STATE_UNCHANGED;
        if (!player->mMitems.emplace(plan.item,original.get()).second)
        {
            coordinator->BlockChallengeRewardRelease(plan,session);
            return false;
        }
        try { player->AddMail(mail.get()); }
        catch (...) { player->mMitems.erase(plan.item); throw; }
        original->FSetState(ITEM_UNCHANGED);
        original.release();
        mail.release();
    }
    catch (...)
    {
        coordinator->BlockChallengeRewardRelease(plan,session);
        return false;
    }

    // Both local containers own the committed objects now. If completion
    // fails, retain the blocked owner and those objects for recovery;
    // never delete the durable reward or repeat insertion/announcement.
    if (!coordinator->CompleteChallengeRewardMailRelease(plan,session))
        return false;
    gate.unlock();
    sMailMgr->OnMailSent(plan.fence.key.guid);
    player->AddNewMailDeliverTime(plan.delivered);
    return true;
}

bool WorldSession::HasManagedRepairProfileOwner(Player const* player) const
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    return coordinator && _managedSessionToken && IsAltProgressionOwnerCallback(player) &&
        player->GetGUID().IsPlayer() &&
        coordinator->MatchesRepairProfileOwner(player->GetGUID().GetCounter(),GetAccountId(),
            {_managedSessionToken,_altOwnerAttachmentGeneration});
}

// Native login is staged by the actual authenticated opcode. It is
// consumed only in the subsequent world-manager-owned empty-session
// callback, never from a map/packet callback or through legacy fallback.
bool WorldSession::StageManagedNativeAdmission(std::shared_ptr<LoginQueryHolder> holder)
{
    auto* manager=sWorldSessionMgr;
    if (!manager->GetManagedCharacterCoordinator() || !manager->_nativeAdmissionCoverage ||
        HasManagedNativeLifecycle() || GetPlayer() || PlayerLoading() || !holder ||
        holder->GetAccountId()!=GetAccountId() || !holder->GetGuid().IsPlayer() ||
        IsKicked() || IsSocketClosed() || ProtectedWriteOwnershipEnabled() ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false))
        return false;
    _managedNativeAdmissionHolder=std::move(holder);
    _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::Staged;
    _managedNativeLifecycleRetained.store(true);
    m_playerLoading=true;
    return true;
}

void WorldSession::PollManagedNativeAdmission()
{
    namespace W=Acore::CharacterWriteOrdering;
    using Coverage=WorldSessionMgr::NativeAdmissionCoveragePhase;
    using State=W::ManagedCharacterCoordinator::State;
    auto* manager=sWorldSessionMgr;
    auto* owner=manager->GetManagedCharacterCoordinator();
    if (!HasManagedNativeLifecycle() ||
        (_managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Staged &&
         _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Claiming) ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration)) return;
    auto rejectUnsubmitted=[this]()
    {
        _managedNativeAdmissionHolder.reset();
        _managedNativeAdmissionKey.reset();
        _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::None;
        _managedNativeLifecycleRetained.store(false);
        m_playerLoading=false;
        SendCharLoginFailed(LoginFailureReason::DuplicateCharacter);
    };
    auto retain=[this,owner]()
    {
        if (owner && _managedNativeAdmissionKey && _managedSessionToken)
            (void)owner->BlockNativeAdmission(*_managedNativeAdmissionKey,
                {_managedSessionToken,_altOwnerAttachmentGeneration});
        _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::Held;
        _managedNativeAdmissionHolder.reset();
        _loginSubmissionOwner.Cancel();
        m_playerLoading=false;
        KickPlayer("Managed native login retained for recovery");
    };
    auto coverage=manager->_nativeAdmissionCoverage;
    if (_managedNativeAdmissionPhase==ManagedNativeAdmissionPhase::Staged)
    {
        auto holder=_managedNativeAdmissionHolder;
        if (!owner || !coverage || !holder || GetPlayer() || !PlayerLoading() ||
            IsSocketClosed() || IsKicked() || holder->GetAccountId()!=GetAccountId())
        { rejectUnsubmitted(); return; }
        auto guid=holder->GetGuid().GetCounter();
        if (!coverage(*this,guid,Coverage::Drain) || manager->_nativeAdmissionCoverage!=coverage ||
            owner->BlocksLegacyAdmission(GetAccountId(),guid))
        { rejectUnsubmitted(); return; }
        // Identity is a server-issued candidate. The unique durable
        // claim/epoch and ordered transaction remain the authority.
        auto ids=CharacterDatabase.Query("SELECT UPPER(REPLACE(UUID(),'-','')),UUID_SHORT()");
        if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=2 ||
            ids->Fetch()[0].IsNull() || ids->Fetch()[1].IsNull())
        { rejectUnsubmitted(); return; }
        W::DurableClaimKey key{guid,GetAccountId(),ids->Fetch()[0].Get<std::string>()};
        auto operation=ids->Fetch()[1].Get<uint64>();
        if (!W::ManagedCharacterAdmissionSql::Valid(key) || !operation ||
            !coverage(*this,guid,Coverage::Drain) || manager->_nativeAdmissionCoverage!=coverage)
        { rejectUnsubmitted(); return; }
        _managedNativeAdmissionKey=std::make_shared<W::DurableClaimKey const>(key);
        _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::Claiming;
        m_playerLoading=false; // existing native Begin owns this transition
        try
        {
            if (!BeginManagedCharacterAdmission(*owner,key,operation,holder,true))
            {
                if (owner->BlocksLegacyAdmission(GetAccountId(),guid)) retain();
                else rejectUnsubmitted();
                return;
            }
        }
        catch (...) { retain(); throw; }
        _managedNativeAdmissionHolder.reset(); // coordinator retains original holder
        return;
    }
    auto key=_managedNativeAdmissionKey;
    if (!key || !owner || !coverage || IsKicked() || IsSocketClosed() || GetPlayer() ||
        !PlayerLoading() || !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false))
    { retain(); return; }
    auto state=owner->Status(key->guid);
    if (!state || *state==State::Blocked) { retain(); return; }
    if (*state!=State::Ready) return;
    if (!coverage(*this,key->guid,Coverage::Hydrate) || manager->_nativeAdmissionCoverage!=coverage)
    { retain(); return; }
    bool reference=coverage(*this,key->guid,Coverage::Reference);
    if (manager->_nativeAdmissionCoverage!=coverage) { retain(); return; }
    try
    {
        if (!CompleteManagedCharacterAdmission(*owner,*key,true,reference))
        { retain(); return; }
    }
    catch (...) { retain(); throw; }
    _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::Attached;
}

void WorldSession::RequestManagedNativeLogout()
{
    if (!HasManagedNativeLifecycle() || _managedNativeLogoutRequested.exchange(true)) return;
    ClearControlledRelogOffer();
    // This request does not establish the map/serializer/late writer
    // hold. Until the native final driver is commissioned, preserve the
    // original owner instead of initiating an ordinary logout.
    if (auto* player=GetPlayer(); player && !IsSocketClosed())
        player->SendSystemMessage("Managed character logout requires protected save completion.");
}

bool WorldSession::RetainManagedNativeLifecycleForManager(bool offline)
{
    if (!HasManagedNativeLifecycle()) return false;
    if (!offline && !IsSocketClosed() && !IsKicked() &&
        _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Held) return false;
    if (_managedNativeAdmissionPhase==ManagedNativeAdmissionPhase::Staged ||
        _managedNativeAdmissionPhase==ManagedNativeAdmissionPhase::Claiming)
    {
        Acore::CharacterWriteOrdering::OwnerCallbackContext::Scope scope(this,nullptr,_altOwnerAttachmentGeneration);
        PollManagedNativeAdmission();
    }
    if (!HasManagedNativeLifecycle()) return false;
    if (_managedNativeAdmissionPhase==ManagedNativeAdmissionPhase::Attached)
        RequestManagedNativeLogout();
    return true;
}

bool WorldSession::BeginManagedCharacterAdmission(Acore::CharacterWriteOrdering::ManagedCharacterCoordinator& coordinator,
    Acore::CharacterWriteOrdering::DurableClaimKey const& key,uint64 operation,std::shared_ptr<LoginQueryHolder> holder,
    bool exclusiveDrainVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    if (!HasManagedNativeLifecycle() || _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Claiming ||
        !_managedNativeAdmissionKey || _managedNativeAdmissionKey->guid!=key.guid ||
        _managedNativeAdmissionKey->account!=key.account || _managedNativeAdmissionKey->token!=key.token ||
        ProtectedWriteOwnershipEnabled() ||
        sWorldSessionMgr->GetManagedCharacterCoordinator()!=&coordinator ||
        !exclusiveDrainVerified || !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration) ||
        GetPlayer() || PlayerLoading() || IsHeadless() || IsKicked() || IsSocketClosed() ||
        !holder || holder->_requiresWriteLease || holder->_writeLease ||
        key.account!=GetAccountId() || holder->GetAccountId()!=key.account ||
        !holder->GetGuid().IsPlayer() || holder->GetGuid()!=ObjectGuid::Create<HighGuid::Player>(key.guid) ||
        !CharacterDatabase.HasSingleAsyncConnection() || sToCloud9Sidecar->ClusterModeEnabled() ||
        sToCloud9Sidecar->IsCrossrealm() || GetSecurity()!=SEC_PLAYER ||
        !IsLegitCharacterForAccount(holder->GetGuid()) ||
        sWorldSessionMgr->FindSession(GetAccountId())!=this ||
        sWorldSessionMgr->FindOfflineSession(GetAccountId()) ||
        sWorldSessionMgr->FindOfflineSessionForCharacterGUID(key.guid) ||
        ObjectAccessor::FindConnectedPlayer(holder->GetGuid()))
        return false;
    if (!_managedSessionToken) _managedSessionToken=std::make_shared<W::ManagedSessionToken const>();
    // Acquire once through the existing process-local load boundary.
    // A retained purchase or other owner refuses admission; do not
    // acquire a successor or release a purchase as a side effect.
    auto originalLoad=std::shared_ptr<W::CharacterLoadLease>(W::CharacterLoadLease::Acquire(key.guid));
    if (!originalLoad) return false;
    if (!_loginSubmissionOwner.Begin(holder->_submission,W::LoginReadMode::ExperimentalSnapshot)) return false;
    holder->_writeLease=originalLoad;
    holder->_requiresWriteLease=true;
    if (!coordinator.BeginNativeSharedAdmission(key,operation,holder,true,
        W::ManagedSessionAttachment{_managedSessionToken,_altOwnerAttachmentGeneration},originalLoad))
    {
        holder->_requiresWriteLease=false;
        holder->_writeLease.reset();
        _loginSubmissionOwner.Cancel();
        return false;
    }
    m_playerLoading=true;
    return true;
}

bool WorldSession::CompleteManagedCharacterAdmission(Acore::CharacterWriteOrdering::ManagedCharacterCoordinator& coordinator,
    Acore::CharacterWriteOrdering::DurableClaimKey const& key,bool initializationWritersCovered,
    bool exclusiveReferenceWritersVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    if (!HasManagedNativeLifecycle() || _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Claiming ||
        !_managedNativeAdmissionKey || _managedNativeAdmissionKey->guid!=key.guid ||
        _managedNativeAdmissionKey->account!=key.account || _managedNativeAdmissionKey->token!=key.token ||
        sWorldSessionMgr->GetManagedCharacterCoordinator()!=&coordinator ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration) ||
        !_managedSessionToken || GetPlayer() || key.account!=GetAccountId())
        return false;
    W::ManagedSessionAttachment const original{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto refuseBeforeHydration=[&]()
    {
        // A wrong key or a non-original attachment must not cancel the
        // real pending login. Only exact native admission may be held.
        if (coordinator.BlockNativeAdmission(key,original))
        {
            _loginSubmissionOwner.Cancel();
            m_playerLoading=false;
            KickPlayer("Managed character admission requires recovery");
        }
        return false;
    };
    auto const guid=ObjectGuid::Create<HighGuid::Player>(key.guid);
    if (ProtectedWriteOwnershipEnabled() ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) ||
        !initializationWritersCovered || !PlayerLoading() || IsHeadless() || IsKicked() || IsSocketClosed() ||
        !_loginSubmissionOwner.HasPending() || !CharacterDatabase.HasSingleAsyncConnection() ||
        sToCloud9Sidecar->ClusterModeEnabled() || sToCloud9Sidecar->IsCrossrealm() ||
        GetSecurity()!=SEC_PLAYER || !IsLegitCharacterForAccount(guid) ||
        sWorldSessionMgr->FindSession(GetAccountId())!=this ||
        sWorldSessionMgr->FindOfflineSession(GetAccountId()) ||
        sWorldSessionMgr->FindOfflineSessionForCharacterGUID(key.guid) ||
        ObjectAccessor::FindConnectedPlayer(guid))
        return refuseBeforeHydration();

    auto snapshot=coordinator.TakeReadySnapshot(key,original);
    if (!snapshot) return false; // not ready, wrong identity or already consumed
    auto holder=std::dynamic_pointer_cast<LoginQueryHolder>(snapshot);
    if (!holder || holder->GetAccountId()!=key.account || holder->GetGuid()!=guid ||
        !holder->_requiresWriteLease || !coordinator.MatchesNativeLoadLease(key,holder->_writeLease))
        return refuseBeforeHydration();
    // The normal handler consumes the exact previously bound holder. Its
    // initialization side effects MUST be covered before calling this.
    // A failed hydration is not permission to release the original hold.
    auto refuseAfterHydration=[&]()
    {
        (void)coordinator.BlockNativeAdmission(key,original);
        // Do not leave an unconfirmed player accepting client packets.
        // Native final-save/cleanup coverage is still a commissioning
        // prerequisite; kicking alone does not establish writer drain.
        KickPlayer("Managed character attachment requires recovery");
        return false;
    };
    try { HandlePlayerLoginFromDBInternal(*holder,&coordinator,&key); }
    catch (...)
    {
        (void)refuseAfterHydration();
        throw; // retain the native exception policy; do not mask failed initialization
    }
    auto* player=GetPlayer();
    if (!player || player->GetSession()!=this || player->GetGUID()!=guid ||
        PlayerLoading() || IsKicked() || IsSocketClosed() || !player->HasPaidExpansionSnapshotLoad() ||
        !coordinator.MatchesNativeLoadLease(key,player->_characterWriteLease))
        return refuseAfterHydration();
    if (!coordinator.ConfirmAttachment(key,true,true,W::ManagedSessionAttachment{_managedSessionToken,_altOwnerAttachmentGeneration}))
        return refuseAfterHydration();
    // This is a separate ongoing writer-coverage attestation from the
    // genuine admission authority. Its default is false; neither startup
    // snapshot success nor ordinary login proves it.
    _managedReferenceWriterCoverage.store(exclusiveReferenceWritersVerified);

    // SetPlayer during hydration advanced the attachment generation.
    // The outer owner callback still describes the original empty
    // session, so bind a nested scope only after ConfirmAttachment.
    // This is not new writer coverage or an exemption from ordinary
    // session/teleport/ownership checks in subsequent operations.
    W::OwnerCallbackContext::Scope attachedScope(this,player,_altOwnerAttachmentGeneration);
    FinishPlayerLoginNotifications(player);
    return GetPlayer()==player && !IsKicked() && !IsSocketClosed();
}

bool WorldSession::MatchesManagedCharacterAttachment(Acore::CharacterWriteOrdering::ManagedCharacterCoordinator& coordinator,
    Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,Player const* player) const
{
    return sWorldSessionMgr->GetManagedCharacterCoordinator()==&coordinator &&
        _managedSessionToken && IsAltProgressionOwnerCallback(player) &&
        player && coordinator.MatchesNativeLoadLease(fence.key,player->_characterWriteLease) &&
        coordinator.MatchesSessionAttachment(fence,{_managedSessionToken,_altOwnerAttachmentGeneration});
}

// Private owner-context bridge, not an NPC quote or activation API.
// The immutable fixture plan must come from an independently confirmed
// quote and reviewed stable schema/writer coverage. Neither flag nor a
// local image comparison establishes that coverage.
bool WorldSession::SubmitManagedRepairIntentFixture(Acore::CharacterWriteOrdering::ManagedRepairFixture const& plan,
    bool exclusiveWriterDrainAndQuoteVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveWriterDrainAndQuoteVerified || !coordinator ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        !coordinator->MatchesAttachedFence(plan.fence) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto reserved=coordinator->BeginRepairFixture(plan.fence.key,plan.attempt,attachment,true,true);
    if (!reserved) return false;
    // Revalidate the immutable preimage under the acquired local hold.
    // A failed capture retains preparation; never fall back to stock repair.
    if (!player->MatchesManagedRepairFixturePreimage(*coordinator,plan))
        return false;
    return coordinator->SubmitRepairFixture(plan,attachment);
}

bool WorldSession::DecideManagedRepairIntentFixture(Acore::CharacterWriteOrdering::ManagedRepairFixture const& plan,
    bool exclusiveWritersAndQuoteStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesReservedRepairFixture(plan,attachment))
        return false;
    // Same owner callback and exact immutable plan, including unchanged
    // money, equipped item identity, durability and clean target queue.
    // False explicitly blocks the reserved operation, retaining its intent.
    bool const valid=exclusiveWritersAndQuoteStillVerified &&
        player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability);
    return coordinator->DecideReservedRepairFixture(plan,attachment,valid);
}

bool WorldSession::ReconcileManagedRepairFixtureHeld(Acore::CharacterWriteOrdering::ManagedRepairFixture const& plan,
    bool exclusiveWritersAndHooksVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveWritersAndHooksVerified || !coordinator ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->ClaimRepairFixtureReconciliation(plan,attachment)) return false;

    // Permission is now consumed, even on exception or partial local
    // mutation. The committed DB transaction is never retried/refunded.
    auto stillOwned=[&]()
    {
        return MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) &&
            coordinator->MatchesRepairFixtureReconciliation(plan,attachment);
    };
    auto fail=[&]()
    {
        coordinator->FinishRepairFixtureReconciliationHeld(plan,attachment,false);
        return false;
    };
    try
    {
        uint32 const afterMoney=plan.beforeMoney-plan.cost;
        // Apply the exact already-committed amount, not ModifyMoney,
        // whose mutable pricing hook could charge a second time/change
        // the confirmed amount. MoneyChanged/achievement effects remain
        // native; coverage of those hooks is required before binding.
        player->SetMoney(afterMoney);
        if (!stillOwned() ||
            !player->MatchesManagedRepairFixtureLocalImage(plan,afterMoney,plan.durability))
            return fail();

        Item* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,plan.slot);
        if (!item) return fail();
        item->SetUInt32Value(ITEM_FIELD_DURABILITY,plan.maximum);
        // Stock repair restores item contributions only on a broken
        // (zero durability) to repaired transition. Do not call the
        // charging repair routine, and do not clear/consume dirty state.
        if (!plan.durability)
            player->_ApplyItemMods(item,plan.slot,true);

        if (!stillOwned() ||
            !player->MatchesManagedRepairFixtureLocalImage(plan,afterMoney,plan.maximum))
            return fail();
        // Local comparison is NOT proof of all secondary quest/stat/aura
        // effects. Keep the lane and original Challenge hold even here.
        return coordinator->FinishRepairFixtureReconciliationHeld(plan,attachment,true);
    }
    catch (...)
    {
        return fail();
    }
}

// Private canonical quote bridge. These checks do not establish pricing
// authority, expiry, external producer drain or a live feature gate.
// The caller must be the exact owner callback and must separately prove them.
bool WorldSession::MatchesFrozenRepairQuoteLocalContext(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 localIdentity)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!localIdentity || !coordinator || !W::FrozenRepairQuoteFixtureSql::Valid(quote) ||
        quote.attachmentGeneration!=_altOwnerAttachmentGeneration ||
        !MatchesManagedCharacterAttachment(*coordinator,quote.preimage.fence,player) ||
        player->GetMapId()!=quote.map || player->GetInstanceId()!=quote.instance ||
        !player->IsAlive() || player->IsInFlight())
        return false;
    auto* npc=player->GetNPCIfCanInteractWith(ObjectGuid(quote.preimage.npc),UNIT_NPC_FLAG_REPAIR);
    if (!npc || npc->GetEntry()!=quote.npcEntry) return false;
    // The persisted quote intentionally has no generated attempt yet.
    // The local-image validator needs a nonzero identity, not a DB ID.
    // Never change the canonical quote or pass this temporary copy to SQL.
    auto local=quote.preimage;
    local.attempt=localIdentity;
    return player->MatchesManagedRepairFixtureLocalImage(local,local.beforeMoney,local.durability);
}

// Price evidence only. Caller still needs the original exact server
// confirmation, immutable profile and exclusive hook/writer coverage.
// Never call the legacy charging repair path or reprice after debit.
bool WorldSession::MatchesFrozenRepairQuotePrice(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 localIdentity,uint32* capturedCopper)
{
    if (!MatchesFrozenRepairQuoteLocalContext(quote,localIdentity)) return false;
    auto* player=GetPlayer();
    auto const& p=quote.preimage;
    auto sameContext=[&]()
    {
        return GetPlayer()==player && MatchesFrozenRepairQuoteLocalContext(quote,localIdentity);
    };
    // Require actual module evidence before accepting even a numerically
    // identical 1x price. No provider, incomplete ledger or earned benefit
    // outside the neutral first scope means refusal, not a cheaper fallback.
    auto const profile=sScriptMgr->ReadManagedRepairProfileEvidence(player);
    if (!Acore::ManagedRepairProfileEvidence::Matches(profile,quote) || !sameContext())
        return false;
    auto const npcGuid=ObjectGuid(p.npc);
    auto const* npc=player->GetNPCIfCanInteractWith(npcGuid,UNIT_NPC_FLAG_REPAIR);
    auto const* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,p.slot);
    if (!npc || !item) return false;
    auto const itemGuid=item->GetGUID();
    float discount=player->GetReputationPriceDiscount(npc);
    sScriptMgr->OnPlayerBeforeDurabilityRepair(player,npcGuid,itemGuid,discount,0);
    if (!sameContext()) return false;
    if (!sScriptMgr->OnPlayerCanUseRepairFunding(player,false) || !sameContext())
        return false;

    // Reacquire the exact item after every potentially mutating hook.
    item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,p.slot);
    uint32 nativeCopper=0;
    if (!item || item->GetGUID()!=itemGuid ||
        !player->CalculateManagedRepairFixtureBasePrice(item,discount,nativeCopper))
        return false;
    uint32 finalCopper=nativeCopper;
    if (!sScriptMgr->OnPlayerFinalRepairPrice(player,item,false,finalCopper) ||
        !sameContext()) return false;

    // Independently check the neutral Soul-tier Cost of Living profile
    // against the final registered price hook. No absent/doubled/stale
    // multiplier, repricing, client amount, or unauthorised boon accepted.
    constexpr uint32 cap=std::min<uint32>(MAX_MONEY_AMOUNT,std::numeric_limits<int32>::max());
    // Recheck profile after potentially mutating legacy price hooks.
    auto const afterProfile=sScriptMgr->ReadManagedRepairProfileEvidence(player);
    if (!Acore::ManagedRepairProfileEvidence::Matches(afterProfile,quote) || !sameContext())
        return false;
    auto const expected=Acore::ManagedRepairQuotePrice::NeutralProfileCopper(nativeCopper,quote.quarters[6],cap);
    if (!expected || finalCopper!=*expected || player->GetMoney()<*expected) return false;
    if (capturedCopper)
    {
        *capturedCopper=*expected;
        return true;
    }
    return p.cost==*expected;
}

void WorldSession::CancelFrozenRepairOfferFixture()
{
    if (!IsAltProgressionOwnerCallback(GetPlayer())) return;
    _repairConfirmation.Clear();
    if (_repairOfferStageActive) _repairOfferStageInterrupted=true;
    // Never clear a reserved/effect/uncertain writer operation here.
}

uint64 WorldSession::StageFrozenRepairConfirmationFixture(ObjectGuid npcGuid,ObjectGuid itemGuid,
    bool exclusiveProfileAndHooksVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* player=GetPlayer();
    if (!IsAltProgressionOwnerCallback(player)) return 0;
    // Every valid owner replacement attempt invalidates old consent, even
    // if allocation, pricing or subsequent validation refuses the new one.
    CancelFrozenRepairOfferFixture();
    if (_repairOfferStageActive || _confirmedFrozenRepair) return 0;
    _repairOfferStageActive=true;
    _repairOfferStageInterrupted=false;
    struct ResetStage { bool& active; ~ResetStage() { active=false; } } reset{_repairOfferStageActive};
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!exclusiveProfileAndHooksVerified || !coordinator || !_managedSessionToken ||
        HasControlledRelogSavePending() || IsLoggingOut() ||
        !player->IsAlive() || player->IsInFlight() || !npcGuid || !itemGuid)
        return 0;
    auto const generation=_altOwnerAttachmentGeneration;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,generation};
    auto fence=coordinator->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),attachment);
    if (!fence || !MatchesManagedCharacterAttachment(*coordinator,*fence,player)) return 0;

    // Candidate dispatcher ID only, before idle observation. No durable
    // payment attempt is allocated here. Never retry on allocator failure.
    auto const stamp=player->_repairProducerActivity.Arm();
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
        return 0;
    auto const operation=ids->Fetch()[0].Get<uint64>();
    auto sameOwner=[&]()
    {
        return !_repairOfferStageInterrupted && GetPlayer()==player &&
            MatchesManagedCharacterAttachment(*coordinator,*fence,player) &&
            coordinator->MatchesAttachedFence(*fence) &&
            player->_repairProducerActivity.Unchanged(stamp);
    };
    if (!operation || !sameOwner()) return 0;
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp) return 0;

    auto const profile=sScriptMgr->ReadManagedRepairProfileEvidence(player);
    if (!sameOwner() || profile.status!=Acore::ManagedRepairProfileEvidence::Status::VerifiedNeutral ||
        profile.overrides.size()>128) return 0;
    auto const* npc=player->GetNPCIfCanInteractWith(npcGuid,UNIT_NPC_FLAG_REPAIR);
    auto const* item=player->GetItemByGuid(itemGuid);
    if (!npc || !item || item->GetGUID()!=itemGuid || !item->IsEquipped() ||
        item->GetOwnerGUID()!=player->GetGUID() || item->GetBagSlot()!=INVENTORY_SLOT_BAG_0 ||
        !player->IsEquipmentPos(INVENTORY_SLOT_BAG_0,item->GetSlot())) return 0;
    auto const durability=item->GetUInt32Value(ITEM_FIELD_DURABILITY);
    auto const maximum=item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
    auto const now=GameTime::GetGameTime().count();
    if (now<=0 || durability>=maximum || maximum>std::numeric_limits<uint16>::max() ||
        !player->GetMoney() || itemGuid.GetCounter()>std::numeric_limits<uint32>::max()) return 0;

    W::FrozenRepairQuoteFixture quote{};
    // Cost=1 and request=operation are TEMPORARY local validation inputs
    // only, so the existing preimage validator can check the exact item
    // and money during price callbacks. Never stage, display or submit
    // these provisional values. The independently computed price replaces
    // cost and the confirmation object assigns the actual request.
    quote.preimage={*fence,0,npcGuid.GetRawValue(),static_cast<uint64>(now),
        static_cast<uint32>(itemGuid.GetCounter()),item->GetEntry(),player->GetMoney(),1,
        static_cast<uint16>(durability),static_cast<uint16>(maximum),item->GetSlot()};
    quote.request=operation;
    quote.attachmentGeneration=generation;
    quote.activatedAt=profile.activatedAt;
    quote.npcEntry=npc->GetEntry();
    quote.map=player->GetMapId();
    quote.instance=player->GetInstanceId();
    quote.schema=profile.schema;
    quote.handler=profile.handler;
    quote.classificationRevision=profile.classificationRevision;
    quote.quarters=profile.quarters;
    for (auto const& o:profile.overrides)
        quote.overrides.push_back({o.kind,o.npcEntry,o.offer,o.category,o.reason});
    uint32 copper=0;
    if (!Acore::ManagedRepairProfileEvidence::Matches(profile,quote) ||
        !MatchesFrozenRepairQuotePrice(quote,operation,&copper) || !sameOwner())
        return 0;
    quote.preimage.cost=copper;
    if (!W::FrozenRepairQuoteFixtureSql::Valid(quote) ||
        !MatchesFrozenRepairQuoteLocalContext(quote,operation) || !sameOwner()) return 0;
    auto const after=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!after || *after!=*poolStamp) return 0;

    quote.request=0; // Stage assigns the non-reused local consent ID.
    auto const request=_repairConfirmation.Stage(std::move(quote),operation,std::chrono::steady_clock::now());
    if (!request || !sameOwner() || !_repairConfirmation.Publish(request,std::chrono::steady_clock::now()))
    { _repairConfirmation.Clear(); return 0; }
    return request;
}

std::shared_ptr<Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const>
WorldSession::ReadPublishedFrozenRepairOfferFixture(uint64 request,ObjectGuid npc)
{
    auto* player=GetPlayer();
    if (_repairOfferStageActive || IsLoggingOut() || !IsAltProgressionOwnerCallback(player)) return {};
    auto offer=_repairConfirmation.Published(request,_altOwnerAttachmentGeneration,npc.GetRawValue(),
        std::chrono::steady_clock::now());
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!offer || !coordinator || !coordinator->MatchesAttachedFence(offer->preimage.fence) ||
        !MatchesFrozenRepairQuoteLocalContext(*offer,request) ||
        _repairConfirmation.Published(request,_altOwnerAttachmentGeneration,npc.GetRawValue(),
            std::chrono::steady_clock::now())!=offer)
        return {};
    return offer; // display only; confirmation revalidates the full price
}

bool WorldSession::ConfirmFrozenRepairOfferFixture(uint64 request,ObjectGuid npc,bool exclusiveDrainAndQuoteVerified)
{
    // The future validated native UI caller supplies only the selected
    // request and sender. No client-supplied price, profile or operation.
    auto* player=GetPlayer();
    if (_repairOfferStageActive)
    {
        if (IsAltProgressionOwnerCallback(player)) CancelFrozenRepairOfferFixture();
        return false;
    }
    if (!IsAltProgressionOwnerCallback(player) || _confirmedFrozenRepair) return false;
    auto confirmed=_repairConfirmation.Take(request,_altOwnerAttachmentGeneration,npc.GetRawValue(),
        std::chrono::steady_clock::now());
    if (!confirmed || !exclusiveDrainAndQuoteVerified || IsLoggingOut() || HasControlledRelogSavePending()) return false;
    // Guard the pricing callbacks in the consumed confirmation as well as
    // the original stage. A reentrant replacement/confirm invalidates the
    // pending consent and interrupts the outer call before publication.
    _repairOfferStageActive=true;
    _repairOfferStageInterrupted=false;
    struct ResetStage { bool& active; ~ResetStage() { active=false; } } reset{_repairOfferStageActive};
    // Retain the original immutable consent before entering preparation.
    // The local copy survives reentrant detachment, without retaining Player.
    // Single-use even on busy/refusal; never fall back or resubmit.
    _confirmedFrozenRepair=*confirmed;
    bool submitted=false;
    try
    {
        submitted=SubmitFrozenRepairQuoteFixture(*confirmed->quote,confirmed->operation,confirmed->expires,true);
    }
    catch (...) { /* outcome may be uncertain; retain any original hold */ }
    if (!submitted && _confirmedFrozenRepair &&
        _confirmedFrozenRepair->quote==confirmed->quote &&
        IsAltProgressionOwnerCallback(player))
    {
        auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
        if (coordinator && coordinator->MatchesAttachedFence(confirmed->quote->preimage.fence) &&
            !_repairRequestInterlock.Matches(confirmed->operation,confirmed->quote->attachmentGeneration) &&
            !_repairProducerSignal && !_unpublishedRepairCancellation.quote)
            _confirmedFrozenRepair.reset(); // proven still Attached, no original hold
    }
    return submitted;
}

// Advance only the original consumed offer. One existing phase per call,
// no new request/quote/transaction, no automatic retry after uncertain
// publication. Coverage is supplied by the eventual verified owner,
// not inferred from a profile, attachment or a successful fixture.
bool WorldSession::AdvanceConfirmedFrozenRepairFixture(bool exclusiveWritersStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    using State=W::ManagedCharacterCoordinator::State;
    auto* player=GetPlayer();
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!exclusiveWritersStillVerified || !coordinator || !_confirmedFrozenRepair ||
        _repairOfferStageActive || !IsAltProgressionOwnerCallback(player) ||
        !_managedSessionToken || IsLoggingOut() || HasControlledRelogSavePending())
        return false;
    auto const offer=*_confirmedFrozenRepair;
    if (!offer.quote) return false;
    auto const& quote=*offer.quote;
    auto const operation=offer.operation;
    auto const generation=_altOwnerAttachmentGeneration;
    if (!operation || quote.attachmentGeneration!=generation ||
        quote.preimage.fence.key.guid!=player->GetGUID().GetCounter() ||
        quote.preimage.fence.key.account!=GetAccountId() ||
        !_repairRequestInterlock.Matches(operation,generation) ||
        !_repairProducerSignal || !_repairProducerSignal->Matches(operation,generation) ||
        !player->_repairProducerActivity.MatchesMandatoryInterruption(_repairProducerSignal))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,generation};
    auto const state=coordinator->Status(quote.preimage.fence.key.guid);
    if (!state) return false;
    _repairOfferStageActive=true;
    _repairOfferStageInterrupted=false;
    struct ResetStage { bool& active; ~ResetStage() { active=false; } } reset{_repairOfferStageActive};

    auto completed=[&](bool result)
    {
        if (result && _confirmedFrozenRepair && _confirmedFrozenRepair->quote==offer.quote)
            _confirmedFrozenRepair.reset();
        return result;
    };
    if (*state==State::FrozenRepairUnpublishedReady &&
        _unpublishedRepairCancellation.quote && _unpublishedRepairCancellation.operation==operation &&
        _unpublishedRepairCancellation.generation==generation &&
        W::FrozenRepairQuoteFixtureSql::Same(*_unpublishedRepairCancellation.quote,quote))
        return completed(ConfirmUnpublishedRepairCancellationFixture(true));

    auto const observation=_repairLifecycleObservation;
    // The positive terminal release proof has its own retained identity.
    if (*state==State::RepairTerminalReleaseReady)
    {
        if (_repairTerminalObservation.operation!=operation ||
            _repairTerminalObservation.generation!=generation || !_repairTerminalObservation.attempt)
            return false;
        return completed(ConfirmFrozenRepairTerminalReleaseFixture(quote,operation,_repairTerminalObservation.attempt,true));
    }
    if (observation.operation!=operation || observation.generation!=generation)
        return false;
    switch (*state)
    {
        case State::FrozenRepairReservedHeld:
        {
            if (observation.phase!=RepairObservedPhase::Reservation) return false;
            auto id=coordinator->ReadFrozenRepairAttemptHeld(quote,operation,attachment);
            return id && DecideFrozenRepairQuoteFixture(quote,operation,*id,true);
        }
        case State::Blocked:
        {
            // Only the original acknowledged reservation may enter the
            // existing narrow no-debit path. An attempted effect clears
            // Reservation; uncertainty is never interpreted as no debit.
            if (observation.phase!=RepairObservedPhase::Reservation) return false;
            auto id=coordinator->ReadObservedBlockedFrozenRepairAttemptFixture(quote,operation,attachment);
            return id && AdvanceFrozenRepairNoDebitFixture(quote,operation,*id,true);
        }
        case State::FrozenRepairEffectHeld:
            return observation.attempt && observation.phase==RepairObservedPhase::Effect &&
                ReconcileFrozenRepairAndSubmitEvidenceFixture(quote,operation,observation.attempt,true);
        case State::RepairEvidenceHeld:
            return observation.attempt && observation.phase==RepairObservedPhase::Evidence &&
                SubmitFrozenRepairTerminalFixture(quote,operation,observation.attempt,true);
        case State::RepairTerminalHeld:
            return observation.attempt && observation.phase==RepairObservedPhase::Terminal &&
                BeginFrozenRepairTerminalReleaseFixture(quote,operation,observation.attempt,true);
        case State::RepairNoDebitFenceHeld:
        case State::RepairNoDebitReconciliationReady:
        case State::RepairNoDebitReconciledHeld:
        case State::RepairNoDebitTerminalHeld:
            return observation.attempt &&
                AdvanceFrozenRepairNoDebitFixture(quote,operation,observation.attempt,true);
        case State::RepairNoDebitReleaseReady:
            return observation.attempt && completed(
                AdvanceFrozenRepairNoDebitFixture(quote,operation,observation.attempt,true));
        default:
            return false; // in-flight/other state: no submission
    }
}

bool WorldSession::SubmitFrozenRepairQuoteFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,std::chrono::steady_clock::time_point expires,bool exclusiveDrainAndQuoteVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveDrainAndQuoteVerified || !coordinator ||
        !_repairOfferStageActive || _repairOfferStageInterrupted || IsLoggingOut() ||
        std::chrono::steady_clock::now()>=expires ||
        !MatchesFrozenRepairQuoteLocalContext(quote,operation) ||
        !coordinator->MatchesAttachedFence(quote.preimage.fence))
        return false;
    auto const playerStamp=player->_repairProducerActivity.Arm();
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp || *poolStamp>=std::numeric_limits<uint64>::max()-10 ||
        playerStamp>=std::numeric_limits<uint64>::max()-1 ||
        !player->_repairProducerActivity.Unchanged(playerStamp)) return false;
    // Arm before pricing. Do not reset the observation after a hook.
    if (!MatchesFrozenRepairQuotePrice(quote,operation) ||
        GetPlayer()!=player || !player->_repairProducerActivity.Unchanged(playerStamp))
        return false;
    auto const afterQuote=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!afterQuote || *afterQuote!=*poolStamp || _repairOfferStageInterrupted ||
        IsLoggingOut() || std::chrono::steady_clock::now()>=expires) return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    // Exclude the actual ordinary NPC repair request before entering the
    // original ordered lane. This is only ONE producer boundary and does
    // not replace the independent complete-writer coverage requirement.
    if (!_repairRequestInterlock.TryHold(operation,attachment.generation)) return false;
    auto reserved=coordinator->BeginFrozenRepairFixture(quote.preimage.fence.key,operation,attachment,true);
    if (!reserved)
    {
        // Begin may have retained a failed preparation. Release the
        // interlock only when the coordinator still has the exact original
        // Attached fence and no hold. Otherwise leave it for recovery.
        if (coordinator->MatchesAttachedFence(quote.preimage.fence))
            _repairRequestInterlock.Release(operation,attachment.generation);
        return false;
    }
    // Bind original interruption BEFORE first publication. Failure
    // retains preparation/interlock, never permits a legacy debit.
    if (_repairProducerSignal) return false;
    std::shared_ptr<W::RepairProducerInterruptionSignal const> signal;
    try { signal=coordinator->ReadFrozenRepairProducerSignal(*reserved,operation,attachment); }
    catch (...) { return false; }
    if (!signal || !player->_repairProducerActivity.BindMandatoryInterruption(signal,operation,attachment.generation))
        return false;
    _repairProducerSignal=std::move(signal);
    // Only a failure BEFORE the first SQL submission may request local
    // cancellation. No fallback or retry, and no cancellation if original
    // observations have changed. A failed submission below is ambiguous.
    if (_repairOfferStageInterrupted || IsLoggingOut() || std::chrono::steady_clock::now()>=expires ||
        !MatchesFrozenRepairQuoteLocalContext(quote,operation) ||
        GetPlayer()!=player || !player->_repairProducerActivity.Unchanged(playerStamp))
    {
        BeginUnpublishedRepairCancellationFixture(quote,operation,playerStamp,*poolStamp,
            exclusiveDrainAndQuoteVerified);
        return false;
    }
    if (!coordinator->SubmitFrozenRepairFixture(quote,operation,attachment,poolStamp)) return false;
    _repairLifecycleObservation={operation,attachment.generation,playerStamp,*poolStamp,0,RepairObservedPhase::Reservation,expires};
    return true;
}

// Dormant continuation for local preparation only. NPC interaction and
// consent expiry are not authority to release; only the same untouched
// preimage, original observations and independent exclusion can qualify.
bool WorldSession::BeginUnpublishedRepairCancellationFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 playerStamp,uint64 poolStamp,bool exclusiveWritersVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto plan=quote.preimage;
    plan.attempt=operation;
    if (_unpublishedRepairCancellation.quote || !exclusiveWritersVerified || !operation ||
        !poolStamp || poolStamp>=std::numeric_limits<uint64>::max()-1 ||
        !coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        !player->_repairProducerActivity.Unchanged(playerStamp) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability))
        return false;
    auto const observed=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!observed || *observed!=poolStamp ||
        !player->_repairProducerActivity.Unchanged(playerStamp)) return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    // Allocate before initiating proof so no post-submission allocation
    // failure loses the exact value needed by the continuation.
    auto immutable=std::make_shared<W::FrozenRepairQuoteFixture const>(quote);
    if (!coordinator->BeginUnpublishedFrozenRepairCancellationFixture(*immutable,operation,attachment))
        return false;
    _unpublishedRepairCancellation={std::move(immutable),operation,attachment.generation,playerStamp,poolStamp};
    return true;
}

// Only after exact coordinator release. Never clear a token while an
// original operation could still own its lane.
bool WorldSession::ReleaseManagedRepairProducerSignal(Player* player,uint64 operation,uint64 generation)
{
    if (!player || GetPlayer()!=player || !_repairProducerSignal ||
        !_repairProducerSignal->Matches(operation,generation) ||
        !_repairRequestInterlock.Matches(operation,generation) ||
        !player->_repairProducerActivity.UnbindMandatoryInterruption(_repairProducerSignal))
        return false;
    _repairProducerSignal.reset();
    return _repairRequestInterlock.Release(operation,generation);
}

bool WorldSession::ConfirmUnpublishedRepairCancellationFixture(bool exclusiveWritersStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto const observation=_unpublishedRepairCancellation;
    if (!observation.quote) return false;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const& quote=*observation.quote;
    auto plan=quote.preimage;
    plan.attempt=observation.operation;
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player)) return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesUnpublishedFrozenRepairCancellationReady(quote,observation.operation,attachment))
        return false;
    bool changed=false;
    auto gate=CharacterDatabase.TryAcquireRepairReleasePoolGate(observation.poolStamp,changed);
    if (!gate.owns_lock() && !changed) return false; // proof task may still be draining
    _unpublishedRepairCancellation={};
    // Hold the existing submission gate only across local observation
    // and release, never across SQL or hooks. No re-arm/reset of stamps.
    bool const exact=gate.owns_lock() && !changed && exclusiveWritersStillVerified &&
        _repairRequestInterlock.Matches(observation.operation,attachment.generation) &&
        _repairProducerSignal && _repairProducerSignal->Matches(observation.operation,attachment.generation) &&
        player->_repairProducerActivity.MatchesMandatoryInterruption(_repairProducerSignal) &&
        observation.generation==attachment.generation &&
        player->_repairProducerActivity.Unchanged(observation.playerStamp) &&
        player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability) &&
        player->_repairProducerActivity.Unchanged(observation.playerStamp);
    if (!coordinator->ConfirmUnpublishedFrozenRepairCancellationFixture(quote,observation.operation,attachment,exact))
        return false;
    return ReleaseManagedRepairProducerSignal(player,observation.operation,attachment.generation);
}

bool WorldSession::DecideFrozenRepairQuoteFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersAndQuoteStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,quote.preimage.fence,GetPlayer()))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    auto id=coordinator->ReadFrozenRepairAttemptHeld(quote,operation,attachment);
    if (!id || *id!=attempt) return false;
    // Exactly two routed publications are expected: original reservation
    // transaction and independent generated-attempt readback. No re-arming
    // across an intervening observed producer. Busy only defers observation.
    auto const observation=_repairLifecycleObservation;
    bool const localValid=exclusiveWritersAndQuoteStillVerified && !_repairOfferStageInterrupted &&
        std::chrono::steady_clock::now()<observation.confirmationExpires &&
        observation.operation==operation && observation.generation==attachment.generation &&
        observation.phase==RepairObservedPhase::Reservation && !observation.attempt &&
        observation.poolStamp && observation.poolStamp<std::numeric_limits<uint64>::max()-10 &&
        GetPlayer()->_repairProducerActivity.Unchanged(observation.playerStamp) &&
        MatchesFrozenRepairQuoteLocalContext(quote,attempt);
    if (!localValid)
    {
        // Retain the original observation for an explicit unchanged-image
        // no-debit continuation. A refused quote is not permission to cancel.
        return coordinator->DecideFrozenRepairFixture(quote,operation,attempt,attachment,false);
    }
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp) return false;
    auto* const player=GetPlayer();
    // Revalidate server-side price before the first debit, not after it.
    // Existing observation must survive; the atomic publication below
    // also rejects any routed SQL issued by the pricing hooks.
    bool const valid=*poolStamp==observation.poolStamp+2 &&
        player->_repairProducerActivity.Unchanged(observation.playerStamp) &&
        MatchesFrozenRepairQuotePrice(quote,attempt) && GetPlayer()==player &&
        !_repairOfferStageInterrupted &&
        player->_repairProducerActivity.Unchanged(observation.playerStamp) &&
        std::chrono::steady_clock::now()<observation.confirmationExpires;
    // Refused validation retains the reservation observation, never
    // infers a no-debit result. An attempted effect remains uncertain.
    if (!valid)
        return coordinator->DecideFrozenRepairFixture(quote,operation,attempt,attachment,false);
    _repairLifecycleObservation={};
    // The pool atomically checks this same stamp at effect publication.
    // A refusal leaves the original operation held; no legacy fallback.
    if (!coordinator->DecideFrozenRepairFixture(quote,operation,attempt,attachment,true,poolStamp))
        return false;
    _repairLifecycleObservation={operation,attachment.generation,observation.playerStamp,*poolStamp,attempt,RepairObservedPhase::Effect};
    return true;
}

// Native owner adapter for the existing disposable no-debit phases.
// Only an unchanged, still-attached Player is eligible. No inference of
// writer exclusion, death reconciliation or authority from these reads.
// The caller must independently verify continuous writer/hook coverage;
// no packet handler or active poller can currently supply that proof.
bool WorldSession::AdvanceFrozenRepairNoDebitFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    using State=W::ManagedCharacterCoordinator::State;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto const observation=_repairLifecycleObservation;
    auto const& original=quote.preimage.fence;
    if (!exclusiveWritersStillVerified || !coordinator || !IsAltProgressionOwnerCallback(player) ||
        !_managedSessionToken || IsLoggingOut() || HasControlledRelogSavePending() ||
        !operation || !attempt || observation.operation!=operation ||
        observation.generation!=_altOwnerAttachmentGeneration ||
        quote.attachmentGeneration!=observation.generation ||
        !observation.poolStamp || observation.poolStamp>=std::numeric_limits<uint64>::max()-10 ||
        (observation.attempt && observation.attempt!=attempt) ||
        original.key.guid!=player->GetGUID().GetCounter() || original.key.account!=GetAccountId() ||
        !_repairProducerSignal || !_repairProducerSignal->Matches(operation,observation.generation) ||
        !_repairRequestInterlock.Matches(operation,observation.generation) ||
        !player->_repairProducerActivity.MatchesMandatoryInterruption(_repairProducerSignal) ||
        !player->_repairProducerActivity.Unchanged(observation.playerStamp))
        return false;

    W::ManagedSessionAttachment const attachment{_managedSessionToken,observation.generation};
    auto state=coordinator->Status(original.key.guid);
    if (!state || original.revision==std::numeric_limits<uint64>::max()) return false;
    auto plan=quote.preimage;
    plan.attempt=attempt;
    // Check actual unchanged money, ownership, equipped slot, durability
    // and both item dirty-queue representations. Never restore values.
    if (!player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability))
        return false;
    auto const* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,plan.slot);
    if (!item || !player->_repairProducerActivity.Unchanged(observation.playerStamp)) return false;
    W::RepairProducerPreimageSql::Image local{original,
        static_cast<uint32>(item->GetGUID().GetCounter()),item->GetEntry(),
        static_cast<uint16>(item->GetUInt32Value(ITEM_FIELD_DURABILITY)),item->GetSlot()};
    auto const money=player->GetMoney();
    auto const idle=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!idle || !player->_repairProducerActivity.Unchanged(observation.playerStamp)) return false;
    auto advanced=[&](RepairObservedPhase phase)
    {
        _repairLifecycleObservation={operation,attachment.generation,observation.playerStamp,*idle,attempt,phase};
        return true;
    };

    switch (observation.phase)
    {
        case RepairObservedPhase::Reservation:
        {
            if (*idle!=observation.poolStamp+2) return false;
            // Historical ID is diagnostic only; the coordinator still
            // requires exact acknowledgement and interruption boundary.
            auto id=*state==State::FrozenRepairReservedHeld?
                coordinator->ReadFrozenRepairAttemptHeld(quote,operation,attachment):
                coordinator->ReadObservedBlockedFrozenRepairAttemptFixture(quote,operation,attachment);
            if (!id || *id!=attempt) return false;
            if (!coordinator->SubmitRepairNoDebitFenceFixture(quote,operation,attempt,attachment,true,idle))
                return false;
            return advanced(RepairObservedPhase::NoDebitFence);
        }
        case RepairObservedPhase::NoDebitFence:
            if (*state!=State::RepairNoDebitFenceHeld || *idle!=observation.poolStamp+2 ||
                !coordinator->BeginRepairNoDebitReconciliationFixture(quote,operation,attempt,attachment,idle))
                return false;
            return advanced(RepairObservedPhase::NoDebitReconciliation);
        case RepairObservedPhase::NoDebitReconciliation:
            if (*state!=State::RepairNoDebitReconciliationReady || *idle!=observation.poolStamp+1 ||
                !coordinator->ConfirmRepairNoDebitReconciliationFixture(quote,operation,attempt,attachment,local,money,true))
                return false;
            return advanced(RepairObservedPhase::NoDebitReconciled);
        case RepairObservedPhase::NoDebitReconciled:
        {
            ++local.owner.revision;
            auto const now=GameTime::GetGameTime().count();
            if (*state!=State::RepairNoDebitReconciledHeld || *idle!=observation.poolStamp ||
                !MatchesManagedCharacterAttachment(*coordinator,local.owner,player) || now<=0 ||
                static_cast<uint64>(now)<plan.prepared ||
                !coordinator->SubmitRepairNoDebitTerminalFixture(quote,operation,attempt,attachment,
                    static_cast<uint64>(now),local,money,true,idle))
                return false;
            return advanced(RepairObservedPhase::NoDebitTerminal);
        }
        case RepairObservedPhase::NoDebitTerminal:
            ++local.owner.revision;
            if (*state!=State::RepairNoDebitTerminalHeld || *idle!=observation.poolStamp+2 ||
                !MatchesManagedCharacterAttachment(*coordinator,local.owner,player) ||
                !coordinator->BeginRepairNoDebitReleaseFixture(quote,operation,attempt,attachment,idle))
                return false;
            return advanced(RepairObservedPhase::NoDebitRelease);
        case RepairObservedPhase::NoDebitRelease:
            ++local.owner.revision;
            if (*state!=State::RepairNoDebitReleaseReady || *idle!=observation.poolStamp+1 ||
                !MatchesManagedCharacterAttachment(*coordinator,local.owner,player) ||
                !coordinator->ConfirmRepairNoDebitReleaseFixture(quote,operation,attempt,attachment,local,money,true))
                return false;
            _repairLifecycleObservation={};
            return ReleaseManagedRepairProducerSignal(player,operation,attachment.generation);
        default:
            return false;
    }
}

bool WorldSession::ReconcileFrozenRepairFixtureHeld(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,
    bool exclusiveWritersAndHooksVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto plan=quote.preimage;
    plan.attempt=attempt;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesFrozenRepairEffectHeld(quote,operation,attempt,attachment)) return false;
    auto const observation=_repairLifecycleObservation;
    auto block=[&]()
    {
        _repairLifecycleObservation={};
        coordinator->BlockFrozenRepairEffectHeld(quote,operation,attempt,attachment);
        return false;
    };
    if (!exclusiveWritersAndHooksVerified || observation.operation!=operation ||
        observation.attempt!=attempt || observation.generation!=attachment.generation ||
        observation.phase!=RepairObservedPhase::Effect || !observation.poolStamp ||
        observation.poolStamp>=std::numeric_limits<uint64>::max()-3 ||
        observation.playerStamp>=std::numeric_limits<uint64>::max()-1 ||
        !player->_repairProducerActivity.Unchanged(observation.playerStamp) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney,plan.durability))
        return block();
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp) return false; // wait only for the existing proof/task to drain
    if (*poolStamp!=observation.poolStamp+2 ||
        !player->_repairProducerActivity.Unchanged(observation.playerStamp)) return block();
    if (!coordinator->ClaimFrozenRepairReconciliation(quote,operation,attempt,attachment)) return false;
    _repairLifecycleObservation={};

    // Permission is now consumed, even on exception or partial local
    // mutation. The committed DB transaction is never retried/refunded.
    auto stillOwned=[&]()
    {
        return MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) &&
            coordinator->MatchesFrozenRepairReconciliation(quote,operation,attempt,attachment);
    };
    auto fail=[&]()
    {
        coordinator->FinishFrozenRepairReconciliationHeld(quote,operation,attempt,attachment,false);
        return false;
    };
    try
    {
        uint32 const afterMoney=plan.beforeMoney-plan.cost;
        // Apply the exact already-committed amount, not ModifyMoney,
        // whose mutable pricing hook could charge a second time/change
        // the confirmed amount. MoneyChanged/achievement effects remain
        // native; coverage of those hooks is required before binding.
        player->SetMoney(afterMoney);
        // SetMoney itself records exactly one selected producer operation.
        // Additional observed hook/producer activity is not exempt.
        if (!stillOwned() || !player->_repairProducerActivity.Unchanged(observation.playerStamp+1) ||
            !player->MatchesManagedRepairFixtureLocalImage(plan,afterMoney,plan.durability))
            return fail();

        Item* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,plan.slot);
        if (!item) return fail();
        item->SetUInt32Value(ITEM_FIELD_DURABILITY,plan.maximum);
        // Stock repair restores item contributions only on a broken
        // (zero durability) to repaired transition. Do not call the
        // charging repair routine, and do not clear/consume dirty state.
        if (!plan.durability)
            player->_ApplyItemMods(item,plan.slot,true);

        if (!stillOwned() || !player->_repairProducerActivity.Unchanged(observation.playerStamp+1) ||
            !player->MatchesManagedRepairFixtureLocalImage(plan,afterMoney,plan.maximum))
            return fail();
        // Local comparison is NOT proof of all secondary quest/stat/aura
        // effects. Keep the lane and original Challenge hold even here.
        if (!coordinator->FinishFrozenRepairReconciliationHeld(quote,operation,attempt,attachment,true))
            return false;
        _repairLifecycleObservation={operation,attachment.generation,observation.playerStamp+1,*poolStamp,attempt,RepairObservedPhase::Reconciled};
        return true;
    }
    catch (...)
    {
        return fail();
    }
}

// Owner-context continuation only. No opcode or poller invokes this.
// Reconciliation is single-use; evidence submission never releases the lane.
bool WorldSession::ReconcileFrozenRepairAndSubmitEvidenceFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersAndHooksVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    if (!ReconcileFrozenRepairFixtureHeld(quote,operation,attempt,exclusiveWritersAndHooksVerified))
        return false;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto plan=quote.preimage;
    plan.attempt=attempt;
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesFrozenRepairReconciledHeld(quote,operation,attempt,attachment)) return false;
    auto const observation=_repairLifecycleObservation;
    _repairLifecycleObservation={};
    if (observation.operation!=operation || observation.attempt!=attempt ||
        observation.generation!=attachment.generation || observation.phase!=RepairObservedPhase::Reconciled ||
        !observation.poolStamp || !player->_repairProducerActivity.Unchanged(observation.playerStamp) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney-plan.cost,plan.maximum))
    {
        coordinator->BlockFrozenRepairReconciledHeld(quote,operation,attempt,attachment);
        return false;
    }
    // Same pre-reconciliation pool stamp; no new idle observation can
    // hide SQL or hook publications made during the local effect.
    if (!coordinator->SubmitRepairEvidenceFixture(quote,operation,attempt,attachment,observation.poolStamp))
        return false;
    _repairLifecycleObservation={operation,attachment.generation,observation.playerStamp,observation.poolStamp,attempt,RepairObservedPhase::Evidence};
    return true;
}

// Private owner continuation after the evidence phase. An NPC may have
// disappeared since payment; never re-run price/interaction or repair hooks.
// This only settles the original committed effect under its retained hold.
bool WorldSession::SubmitFrozenRepairTerminalFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersAndHooksStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,quote.preimage.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesRepairEvidenceHeld(quote,operation,attempt,attachment))
        return false;
    auto plan=quote.preimage;
    plan.attempt=attempt;
    auto const now=GameTime::GetGameTime().count();
    auto const observation=_repairLifecycleObservation;
    if (!exclusiveWritersAndHooksStillVerified || observation.operation!=operation ||
        observation.attempt!=attempt || observation.generation!=attachment.generation ||
        observation.phase!=RepairObservedPhase::Evidence || !observation.poolStamp ||
        observation.poolStamp>=std::numeric_limits<uint64>::max()-3 ||
        !player->_repairProducerActivity.Unchanged(observation.playerStamp) ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney-plan.cost,plan.maximum) ||
        now<=0 || static_cast<uint64>(now)<plan.prepared)
    {
        _repairLifecycleObservation={};
        coordinator->BlockRepairEvidenceHeld(quote,operation,attempt,attachment);
        return false;
    }
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp) return false;
    _repairLifecycleObservation={};
    if (*poolStamp!=observation.poolStamp+2 ||
        !player->_repairProducerActivity.Unchanged(observation.playerStamp))
    {
        coordinator->BlockRepairEvidenceHeld(quote,operation,attempt,attachment);
        return false;
    }
    // Use server time, not a client or module supplied settlement timestamp.
    // A successful submission is not a verified outcome or permission to release.
    if (!coordinator->SubmitRepairTerminalFixture(quote,operation,attempt,attachment,static_cast<uint64>(now),poolStamp))
        return false;
    _repairLifecycleObservation={operation,attachment.generation,observation.playerStamp,*poolStamp,attempt,RepairObservedPhase::Terminal};
    return true;
}

// Dormant private owner continuation. Recheck the real attached Player
// before requesting fresh terminal proof. The caller must independently
// establish writer exclusion across both callbacks, including map and
// script producers. A local-image match alone cannot establish coverage.
bool WorldSession::BeginFrozenRepairTerminalReleaseFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersAndHooksStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto plan=quote.preimage;
    plan.attempt=attempt;
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->ReadRepairTerminalHeld(quote,operation,attempt,attachment))
        return false;
    auto const observation=_repairLifecycleObservation;
    auto const stamp=observation.playerStamp;
    if (!exclusiveWritersAndHooksStillVerified || observation.operation!=operation ||
        observation.attempt!=attempt || observation.generation!=attachment.generation ||
        observation.phase!=RepairObservedPhase::Terminal || !observation.poolStamp ||
        observation.poolStamp>=std::numeric_limits<uint64>::max()-3 ||
        !player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney-plan.cost,plan.maximum) ||
        !player->_repairProducerActivity.Unchanged(stamp))
    {
        _repairLifecycleObservation={};
        coordinator->BlockRepairTerminalReleaseHeld(quote,operation,attempt,attachment);
        return false;
    }
    auto const poolStamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
    if (!poolStamp) return false; // previous routed operations have not drained
    _repairLifecycleObservation={};
    if (*poolStamp!=observation.poolStamp+2 || !player->_repairProducerActivity.Unchanged(stamp))
    {
        coordinator->BlockRepairTerminalReleaseHeld(quote,operation,attempt,attachment);
        return false;
    }
    if (!coordinator->BeginRepairTerminalReleaseFixture(quote,operation,attempt,attachment))
        return false;
    _repairTerminalObservation={operation,attempt,attachment.generation,stamp,*poolStamp};
    return true;
}

// No stock repair, money mutation, item-mod application or dirty-state
// clearing here. This final owner callback only observes and releases
// an already reconciled and independently verified transaction.
bool WorldSession::ConfirmFrozenRepairTerminalReleaseFixture(Acore::CharacterWriteOrdering::FrozenRepairQuoteFixture const& quote,
    uint64 operation,uint64 attempt,bool exclusiveWritersAndHooksStillVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    auto plan=quote.preimage;
    plan.attempt=attempt;
    if (!coordinator || !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};

    if (!coordinator->MatchesRepairTerminalReleaseReady(quote,operation,attempt,attachment))
        return false;
    auto const observation=_repairTerminalObservation;
    bool publicationChanged=false;
    auto publicationGate=CharacterDatabase.TryAcquireRepairReleasePoolGate(observation.poolStamp,publicationChanged);
    if (!publicationGate.owns_lock() && !publicationChanged)
        return false; // only retry observation; never resubmit the proof
    _repairTerminalObservation={};
    bool const activityUnchanged=observation.operation==operation && observation.attempt==attempt &&
        observation.generation==attachment.generation &&
        player->_repairProducerActivity.Unchanged(observation.stamp);

    // Validate before constructing the observed image. On mismatch use
    // an explicit negative attestation; the coordinator may quarantine
    // only its exact release-ready operation. No synthetic positive
    // postimage, even when a caller supplies a true coverage flag.
    W::RepairProducerPreimageSql::Image local{plan.fence,0,0,0,0};
    // Gate remains owned through local-only lease/delivery completion.
    // No database calls or gameplay hooks may run under it.
    bool exact=publicationGate.owns_lock() && !publicationChanged &&
        exclusiveWritersAndHooksStillVerified && activityUnchanged &&
        _repairRequestInterlock.Matches(operation,attachment.generation) &&
        _repairProducerSignal && _repairProducerSignal->Matches(operation,attachment.generation) &&
        player->_repairProducerActivity.MatchesMandatoryInterruption(_repairProducerSignal) &&
        player->MatchesManagedRepairFixtureLocalImage(plan,plan.beforeMoney-plan.cost,plan.maximum);
    if (exact)
    {
        Item const* item=player->GetItemByPos(INVENTORY_SLOT_BAG_0,plan.slot);
        if (!item)
            return coordinator->ConfirmRepairTerminalReleaseFixture(quote,operation,attempt,attachment,local,player->GetMoney(),false);
        local.item=item->GetGUID().GetCounter();
        local.entry=item->GetEntry();
        local.slot=item->GetSlot();
        local.durability=static_cast<uint16>(item->GetUInt32Value(ITEM_FIELD_DURABILITY));
    }
    auto const money=player->GetMoney();
    exact=exact && player->_repairProducerActivity.Unchanged(observation.stamp);
    if (!coordinator->ConfirmRepairTerminalReleaseFixture(quote,operation,attempt,attachment,local,money,exact))
        return false;
    return ReleaseManagedRepairProducerSignal(player,operation,attachment.generation);
}

bool WorldSession::SubmitManagedMoneySave(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,uint32 expectedPersistedMoney,bool exclusiveWriterAndMoneyHoldVerified)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveWriterAndMoneyHoldVerified || !coordinator || !saveId ||
        !MatchesManagedCharacterAttachment(*coordinator,fence,player) ||
        !coordinator->MatchesAttachedFence(fence)) return false;
    auto reserved=coordinator->BeginMoneySave(fence.key,saveId);
    if (!reserved) return false;
    W::ManagedMoneySave captured{};
    // After reservation, a failed capture/submission retains the lane.
    // False is never permission to retry through the ordinary save path.
    if (!player->CaptureManagedMoneySave(*coordinator,*reserved,saveId,expectedPersistedMoney,captured))
        return false;
    return coordinator->SubmitMoneySave(std::move(captured));
}

bool WorldSession::CompleteManagedMoneySave(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,bool exclusiveWriterAndMoneyHoldVerified)
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveWriterAndMoneyHoldVerified || !coordinator ||
        !MatchesManagedCharacterAttachment(*coordinator,fence,player) ||
        !coordinator->MatchesMoneySaveDelivery(fence,saveId,player->GetMoney())) return false;
    // Only exact proven SQL commit and matching live balance permit release.
    // No dirty flag is cleared, and changed money remains held for recovery.
    return coordinator->ConfirmMoneySave(fence.key,true);
}

bool WorldSession::SubmitManagedFullSave(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,uint32 expectedPersistedMoney,bool allWritersAndOwnerStateHeld)
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    // Pet saves are independent transactions. This candidate does not claim
    // their coverage, and must not be used as a general or final save yet.
    if (!allWritersAndOwnerStateHeld || !coordinator || !saveId ||
        !MatchesManagedCharacterAttachment(*coordinator,fence,player) ||
        !coordinator->MatchesAttachedFence(fence) || player->GetPet()) return false;
    auto reserved=coordinator->BeginFullSave(fence.key,saveId);
    if (!reserved) return false;
    Acore::CharacterWriteOrdering::ManagedFullSave captured{*reserved,saveId,expectedPersistedMoney,player->GetMoney()};
    // A malformed or foreign-account record stays untouched. No evidence
    // is claimed for it; unrelated character state can still be saved.
    (void)player->CaptureAltProgressionObservations(captured.bossObservation,captured.questObservation);
    return coordinator->SubmitFullSave(std::move(captured),[player,saveId](CharacterDatabaseTransaction const& tx)
    {
        return player->PrepareFullSaveTransactionInternal(tx,false,false,Player::QuestSaveDirtyHandling::RetainPending,
            nullptr,ObjectGuid::Empty,nullptr,saveId)
            ==Player::FullSavePreparation::CharacterTransactionPrepared;
    });
}

// Native serializer connection, not a commissioned autosave route.
bool WorldSession::SubmitManagedFullSaveWithCurrentPet(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,uint32 expectedPersistedMoney,bool allWritersAndOwnerStateHeld)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!allWritersAndOwnerStateHeld || !coordinator || !saveId ||
        IsLoggingOut() || HasControlledRelogSavePending() ||
        !MatchesManagedCharacterAttachment(*coordinator,fence,player) ||
        !coordinator->MatchesAttachedFence(fence)) return false;
    auto* pet=player->GetPet();
    if (!pet || pet->GetOwner()!=player || pet->GetOwnerGUID()!=player->GetGUID() ||
        !pet->GetCharmInfo() || !pet->isControlled() || pet->isBeingLoaded() ||
        pet->isTemporarySummoned() || pet->m_removed) return false;
    W::ManagedCurrentPetSaveIdentity const original{fence.key.guid,
        pet->GetCharmInfo()->GetPetNumber(),pet->GetEntry(),uint32(pet->getPetType())};
    auto const originalGuid=pet->GetGUID();
    if (!original.Valid() || !originalGuid) return false;
    auto reserved=coordinator->BeginFullSave(fence.key,saveId);
    if (!reserved) return false;
    W::ManagedFullSave captured{*reserved,saveId,expectedPersistedMoney,player->GetMoney()};
    captured.currentPet=original;
    captured.currentPetNativeGuid=originalGuid.GetRawValue();
    (void)player->CaptureAltProgressionObservations(captured.bossObservation,captured.questObservation);
    return coordinator->SubmitFullSaveWithCurrentPet(std::move(captured),
        [this,player,original,originalGuid,saveId](CharacterDatabaseTransaction const& tx,W::ManagedCurrentPetSaveImage& image)
    {
        if (GetPlayer()!=player) return false;
        auto const result=player->PrepareFullSaveTransactionInternal(tx,false,false,
            Player::QuestSaveDirtyHandling::RetainPending,&original,originalGuid,&image,saveId);
        return GetPlayer()==player && result==Player::FullSavePreparation::CharacterTransactionPrepared;
    });
}

// The independently held owner must reconcile against the actual
// retained save image, not a fresh guess from advancing pet timers.
// Dirty pet spell/cooldown state remains conservative: future saves rewrite
// the full spellbook and cooldown table. Do not erase unsaved changes.
bool WorldSession::CompleteManagedFullSaveWithCurrentPet(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,bool allOwnerStateAndIndependentWritersRecovered,bool disconnected)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!allOwnerStateAndIndependentWritersRecovered || !coordinator ||
        !MatchesManagedAutosaveReconciliation(*coordinator,fence,saveId,player,disconnected)) return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!player->GetAchievementMgr()->MatchesManagedSave() || !player->MatchesManagedInventorySave() ||
        !player->GetReputationMgr().MatchesManagedSave() || !player->MatchesManagedQuestSave() ||
        !player->MatchesManagedTrainingSave() || !player->MatchesManagedTimedSave() ||
        !player->MatchesManagedSettingsSave() || !player->MatchesManagedMailSave() ||
        !MatchesManagedTutorialSave()) return false;
    if (!coordinator->ConfirmFullSaveWithCurrentPet(fence,saveId,attachment,player->GetMoney(),
        [this,player](uint64 originalGuid,W::ManagedCurrentPetSaveImage const& image)
    {
        if (GetPlayer()!=player || image.owner!=player->GetGUID().GetCounter()) return false;
        auto* pet=player->GetPet();
        auto* stable=player->GetPetStable();
        if (!pet || pet->GetGUID().GetRawValue()!=originalGuid || pet->GetOwner()!=player ||
            pet->GetOwnerGUID()!=player->GetGUID() || !pet->GetCharmInfo() ||
            !pet->isControlled() || pet->isBeingLoaded() || pet->m_removed || pet->isTemporarySummoned() ||
            !stable || !stable->CurrentPet || stable->CurrentPet->PetNumber!=image.id ||
            (player->GetTemporaryUnsummonedPetNumber() &&
             player->GetTemporaryUnsummonedPetNumber()!=image.id) ||
            (image.type==uint32(HUNTER_PET) && !stable->UnslottedPets.empty())) return false;
        for (auto const& slot:stable->StabledPets)
            if (slot && slot->PetNumber==image.id) return false;
        for (auto const& slot:stable->UnslottedPets)
            if (slot.PetNumber==image.id) return false;

        PetStable::PetInfo current;
        pet->FillPetInfo(&current);
        if (current.PetNumber!=image.id || current.CreatureId!=image.entry ||
            current.DisplayId!=image.model || current.Level!=image.level || current.Experience!=image.experience ||
            uint32(current.ReactState)!=image.react || current.Name!=image.name ||
            current.WasRenamed!=bool(image.renamed) || current.Health!=image.health ||
            current.Mana!=image.mana || current.Happiness!=image.happiness ||
            current.ActionBar!=image.actionBar || current.CreatedBySpellId!=image.createdBySpell ||
            uint32(current.Type)!=image.type) return false;
        // Publish the original committed timestamp, never the observation time.
        current.LastSaveTime=image.savedAt;
        stable->CurrentPet.value()=std::move(current);
        return true;
    })) return false;

    ClearManagedFullSavePendingQuests(*player);
    return true;
}

// Native final-save preparation. The manager must own the exact logout
// boundary and keep the Player alive, quiescent and recoverable through
// the positive proof; this does not detach or retire the character.
bool WorldSession::SubmitManagedNativeFinalLogout(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,uint32 expectedPersistedMoney,bool allProducersHeld)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!allProducersHeld || !coordinator || !saveId || !player ||
        _managedFinalLogout.phase!=ManagedFinalLogoutPhase::None ||
        _altOwnerAttachmentGeneration>=std::numeric_limits<uint64>::max()-1 ||
        !PlayerLogout() || !m_playerSave || PlayerLoading() || IsHeadless() ||
        HasControlledRelogSavePending() || !_managedSessionToken ||
        !W::OwnerCallbackContext::Matches(this,player,_altOwnerAttachmentGeneration) ||
        player->GetSession()!=this || player->GetGUID().GetCounter()!=fence.key.guid ||
        GetAccountId()!=fence.key.account || player->IsBeingTeleportedFar() ||
        player->IsBeingTeleportedNear() || !coordinator->MatchesAttachedFence(fence))
        return false;
    W::ManagedSessionAttachment const attachment{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->MatchesSessionAttachment(fence,attachment) ||
        !coordinator->MatchesNativeLoadLease(fence.key,player->_characterWriteLease)) return false;

    std::optional<W::ManagedCurrentPetSaveIdentity> originalPet;
    ObjectGuid originalGuid=ObjectGuid::Empty;
    if (auto* pet=player->GetPet())
    {
        if (pet->GetOwner()!=player || pet->GetOwnerGUID()!=player->GetGUID() ||
            !pet->GetCharmInfo() || !pet->isControlled() || pet->isBeingLoaded() ||
            pet->isTemporarySummoned() || pet->m_removed) return false;
        originalPet=W::ManagedCurrentPetSaveIdentity{fence.key.guid,
            pet->GetCharmInfo()->GetPetNumber(),pet->GetEntry(),uint32(pet->getPetType())};
        originalGuid=pet->GetGUID();
        if (!originalPet->Valid() || !originalGuid) return false;
    }
    // Allocate retained identity before reserving the final lane.
    auto originalFence=std::make_shared<W::DurableCharacterFence const>(fence);
    auto reserved=coordinator->BeginFinalFullSave(fence,saveId,attachment,true);
    if (!reserved) return false;
    _managedFinalLogout.fence=std::move(originalFence);
    _managedFinalLogout.saveId=saveId;
    _managedFinalLogout.generation=_altOwnerAttachmentGeneration;
    // Any failure or exception after reservation must retain the original
    // operation. Never run ordinary LogoutPlayer as a fallback.
    _managedFinalLogout.phase=ManagedFinalLogoutPhase::Blocked;
    W::ManagedFullSave captured{*reserved,saveId,expectedPersistedMoney,player->GetMoney()};
    captured.currentPet=originalPet;
    captured.currentPetNativeGuid=originalGuid.GetRawValue();
    (void)player->CaptureAltProgressionObservations(captured.bossObservation,captured.questObservation);
    // Capture before reserving the exact journal image; if native hooks
    // alter it, refuse rather than persisting stale evidence or balance.
    auto prepare=[this,player,originalPet,originalGuid,saveId,money=captured.requested,
        boss=captured.bossObservation,quest=captured.questObservation]
        (CharacterDatabaseTransaction const& tx,W::ManagedCurrentPetSaveImage* image)
    {
        if (GetPlayer()!=player ||
            !PrepareNativePlayerLogout(false,tx,originalPet?&*originalPet:nullptr,originalGuid,image) ||
            GetPlayer()!=player || player->GetPet()) return false;
        ClearNativeLogoutBuyback(*player);
        auto const result=player->PrepareFullSaveTransactionInternal(tx,false,true,
            Player::QuestSaveDirtyHandling::RetainPending,nullptr,ObjectGuid::Empty,nullptr,saveId);
        if (GetPlayer()!=player || player->GetPet() ||
            result!=Player::FullSavePreparation::CharacterTransactionPrepared ||
            player->GetMoney()!=money || !PlayerLogout()) return false;
        std::string nowBoss,nowQuest;
        (void)player->CaptureAltProgressionObservations(nowBoss,nowQuest);
        return nowBoss==boss && nowQuest==quest;
    };
    bool const submitted=originalPet?
        coordinator->SubmitFinalFullSaveWithCurrentPet(std::move(captured),
            [&](CharacterDatabaseTransaction const& tx,W::ManagedCurrentPetSaveImage& image)
            { return prepare(tx,&image); }):
        coordinator->SubmitFullSave(std::move(captured),
            [&](CharacterDatabaseTransaction const& tx){ return prepare(tx,nullptr); });
    if (submitted) _managedFinalLogout.phase=ManagedFinalLogoutPhase::WaitingProof;
    return submitted;
}

// The manager must retain the actual world/map owner hold while calling
// this; SQL proof alone cannot authorize native cleanup or hook delivery.
bool WorldSession::DetachManagedNativeFinalLogout(bool finalStateAndProducersHeld)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto& request=_managedFinalLogout;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!finalStateAndProducersHeld || !coordinator || !request.fence ||
        request.phase!=ManagedFinalLogoutPhase::WaitingProof || !player ||
        !PlayerLogout() || !m_playerSave || player->GetPet() ||
        request.generation!=_altOwnerAttachmentGeneration ||
        !W::OwnerCallbackContext::Matches(this,player,_altOwnerAttachmentGeneration) ||
        player->GetSession()!=this || player->GetGUID().GetCounter()!=request.fence->key.guid ||
        GetAccountId()!=request.fence->key.account || !player->FindMap() ||
        player->IsBeingTeleportedFar() || player->IsBeingTeleportedNear() ||
        HasControlledRelogSavePending())
        return false;
    W::ManagedSessionAttachment const original{_managedSessionToken,request.generation};
    if (!player->GetAchievementMgr()->MatchesManagedSave() || !player->MatchesManagedInventorySave() ||
        !player->GetReputationMgr().MatchesManagedSave() || !player->MatchesManagedQuestSave() ||
        !player->MatchesManagedTrainingSave() || !player->MatchesManagedTimedSave() ||
        !player->MatchesManagedSettingsSave() || !player->MatchesManagedMailSave() ||
        !MatchesManagedTutorialSave() ||
        !coordinator->MatchesNativeFinalSaveReady(*request.fence,request.saveId,original,player->GetMoney()))
        return false;
    player->GetAchievementMgr()->AcknowledgeManagedSave();
    player->AcknowledgeManagedInventorySave();
    player->GetReputationMgr().AcknowledgeManagedSave();
    player->AcknowledgeManagedTrainingSave();
    player->AcknowledgeManagedTimedSave();
    player->AcknowledgeManagedSettingsSave();
    player->AcknowledgeManagedMailSave();
    AcknowledgeManagedTutorialSave();
    request.phase=ManagedFinalLogoutPhase::Detaching;
    try
    {
        FinishNativePlayerLogout(false,&request.offline,&request.removedFromMap);
    }
    catch (...)
    {
        request.phase=ManagedFinalLogoutPhase::Blocked;
        throw;
    }
    request.phase=ManagedFinalLogoutPhase::Blocked;
    if (GetPlayer() || !request.removedFromMap ||
        request.generation+1!=_altOwnerAttachmentGeneration ||
        !request.offline || !request.offline->valid() ||
        ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(request.fence->key.guid)))
        return false;
    m_playerLogout=false;
    m_playerSave=false;
    m_playerRecentlyLogout=true;
    SetLogoutStartTime(0);
    // No logout-complete packet or retirement yet: later native hook
    // writes and the original offline transaction must both be drained.
    request.phase=ManagedFinalLogoutPhase::WaitingDrain;
    return true;
}

bool WorldSession::RetireManagedNativeFinalLogout(uint64 retirementId,bool allLaterWritersDrained)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto& request=_managedFinalLogout;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!allLaterWritersDrained || !retirementId || !coordinator || !request.fence ||
        request.phase!=ManagedFinalLogoutPhase::WaitingDrain || GetPlayer() ||
        !request.removedFromMap || request.generation+1!=_altOwnerAttachmentGeneration ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration) ||
        GetAccountId()!=request.fence->key.account ||
        ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(request.fence->key.guid)))
        return false;
    if (!request.offline || !request.offline->valid())
    { request.phase=ManagedFinalLogoutPhase::Blocked; return false; }
    if (request.offline->wait_for(std::chrono::seconds(0))!=std::future_status::ready)
        return false;
    bool saved=false;
    try { saved=request.offline->get(); } catch (...) { }
    request.offline.reset();
    request.phase=ManagedFinalLogoutPhase::Blocked;
    if (!saved) return false;
    W::ManagedSessionAttachment const detached{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->ConfirmFinalFullSaveDetached(*request.fence,request.saveId,detached,true))
        return false;
    auto settled=*request.fence;
    ++settled.revision;
    if (!coordinator->BeginFinalFullSaveRetirement(settled,request.saveId,retirementId,detached,true))
        return false;
    request.phase=ManagedFinalLogoutPhase::Retiring;
    return true;
}

// Exact original pending autosave only. The live owner predicate
// remains unchanged for all admission, purchase and reward paths.
// The disconnected branch is deliberately stricter about the retained
// manager entry, original attachment, local hold and operation identity.
bool WorldSession::MatchesManagedAutosaveReconciliation(
    Acore::CharacterWriteOrdering::ManagedCharacterCoordinator& coordinator,
    Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,uint64 saveId,
    Player const* player,bool disconnected) const
{
    namespace W=Acore::CharacterWriteOrdering;
    auto const& request=_managedNativeAutosave;
    auto* manager=sWorldSessionMgr;
    auto const& key=_managedNativeAdmissionKey;
    if (!HasManagedNativeLifecycle() || !HasManagedFullSaveGameplayHold() ||
        _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Attached ||
        request.phase!=ManagedNativeAutosavePhase::WaitingProof || !request.fence ||
        !key || !saveId || request.saveId!=saveId || request.generation!=_altOwnerAttachmentGeneration ||
        _altOwnerAttachmentGeneration==std::numeric_limits<uint64>::max() ||
        request.fence->epoch!=fence.epoch || request.fence->revision!=fence.revision ||
        request.fence->key.guid!=fence.key.guid || request.fence->key.account!=fence.key.account ||
        request.fence->key.token!=fence.key.token ||
        key->guid!=fence.key.guid || key->account!=fence.key.account || key->token!=fence.key.token ||
        !player || GetPlayer()!=player || !_managedSessionToken ||
        manager->GetManagedCharacterCoordinator()!=&coordinator ||
        GetAccountId()!=fence.key.account || player->GetSession()!=this ||
        player->GetGUID()!=ObjectGuid::Create<HighGuid::Player>(fence.key.guid) ||
        !player->IsInWorld() || !player->FindMap() || PlayerLoading() || PlayerLogout() ||
        IsHeadless() || player->IsBeingTeleportedNear() || player->IsBeingTeleportedFar() ||
        !W::OwnerCallbackContext::Matches(this,player,_altOwnerAttachmentGeneration))
        return false;
    auto* connected=manager->FindSession(GetAccountId());
    auto* offline=manager->FindOfflineSession(GetAccountId());
    if (!((connected==this && !offline) || (!connected && offline==this)) ||
        ObjectAccessor::FindConnectedPlayer(player->GetGUID())!=player)
        return false;
    if (!disconnected)
        return connected==this && MatchesManagedCharacterAttachment(coordinator,fence,player);
    return IsSocketClosed() &&
        coordinator.MatchesNativeLoadLease(fence.key,player->_characterWriteLease) &&
        coordinator.MatchesSessionAttachment(fence,{_managedSessionToken,_altOwnerAttachmentGeneration});
}

// Drive the actual final-save state machine from the real manager
// before ordinary socket handling or deletion. No phase manufactures
// the independently commissioned producer hold; no legacy fallback.
// Normal full-save requests are coalesced before preparation, never
// after a failed/uncertain submission. The original attempt remains
// retained until the exact existing coordinator confirms completion.
bool WorldSession::PollManagedNativeAutosave(bool offline)
{
    namespace W=Acore::CharacterWriteOrdering;
    using State=W::ManagedCharacterCoordinator::State;
    using Coverage=WorldSessionMgr::NativeAutosaveCoveragePhase;
    auto& request=_managedNativeAutosave;
    auto* manager=sWorldSessionMgr;
    auto* owner=manager->GetManagedCharacterCoordinator();
    auto coverage=manager->_nativeAutosaveCoverage;
    auto* player=GetPlayer();
    auto key=_managedNativeAdmissionKey;
    if (request.phase==ManagedNativeAutosavePhase::Blocked) return true;
    if (request.phase==ManagedNativeAutosavePhase::WaitingProof)
    {
        // The manager retains this original session even on disconnect.
        // Missing coverage or a changed attachment is NOT a new attempt.
        if (!owner || !coverage || !player || !key || !request.fence ||
            request.generation!=_altOwnerAttachmentGeneration ||
            key->guid!=request.fence->key.guid || key->account!=request.fence->key.account ||
            key->token!=request.fence->key.token)
        { request.phase=ManagedNativeAutosavePhase::Blocked; return true; }
        W::OwnerCallbackContext::Scope scope(this,player,_altOwnerAttachmentGeneration);
        auto state=owner->Status(key->guid);
        if (!state || *state==State::Blocked)
        { request.phase=ManagedNativeAutosavePhase::Blocked; return true; }
        if (*state!=State::FullSaveReady) return true;
        bool const disconnected=IsSocketClosed();
        if (offline && !disconnected)
        { request.phase=ManagedNativeAutosavePhase::Blocked; return true; }
        if (!MatchesManagedAutosaveReconciliation(*owner,*request.fence,request.saveId,player,disconnected))
        {
            // A socket closing during a live check is not new authority
            // or a failed save; re-observe only the same pending proof.
            if (!disconnected && IsSocketClosed()) return true;
            request.phase=ManagedNativeAutosavePhase::Blocked; return true;
        }
        auto const phase=disconnected?Coverage::ReconcileDisconnected:Coverage::Reconcile;
        if (!coverage(*this,*request.fence,phase) || manager->_nativeAutosaveCoverage!=coverage)
        {
            if (!disconnected && IsSocketClosed()) return true;
            request.phase=ManagedNativeAutosavePhase::Blocked; return true;
        }
        if (!disconnected && IsSocketClosed()) return true;
        try
        {
            bool complete=request.currentPet?
                CompleteManagedFullSaveWithCurrentPet(*request.fence,request.saveId,true,disconnected):
                CompleteManagedFullSaveRetained(*request.fence,request.saveId,true,disconnected);
            if (!complete)
            { request.phase=ManagedNativeAutosavePhase::Blocked; return true; }
        }
        catch (...)
        {
            request.phase=ManagedNativeAutosavePhase::Blocked;
            LOG_ERROR("server","Managed autosave reconciliation retained for account {}",GetAccountId());
            return true;
        }
        request={};
        // Never resume a disconnected owner's gameplay after the
        // original save acknowledges. Keep the hold into final logout;
        // its separate preparation/detach/drain coverage still applies.
        ObserveManagedFullSaveGameplayHold();
        if (disconnected || IsSocketClosed() || IsKicked())
        {
            AbandonDisconnectedManagedSaveIngress();
            RequestManagedNativeLogout();
            return false;
        }
        ReleaseManagedFullSaveGameplayHold();
        // Never clear a newer intent here; a request published while the
        // original attempt was pending remains for the next safe save.
        return false;
    }
    if (!_managedNativeAutosaveRequested.load() || offline || IsSocketClosed() || IsKicked() ||
        _managedNativeLogoutRequested.load() || !HasManagedNativeLifecycle() ||
        _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Attached ||
        !owner || !coverage || !player || !key || !player->IsInWorld() || PlayerLoading() || IsLoggingOut() ||
        HasControlledRelogSavePending() || HasManagedIpPurchasePending() ||
        _pendingChallengeHardcoreDeath || _pendingChallengeSemiPenalty || _pendingChallengeRewardBatch ||
        _pendingChallengeRewardMail || _pendingChallengeRewardItem || _heldChallengeRewardCreation ||
        _heldChallengeRewardCreationItem || _completedChallengeRewardMail ||
        _submittedManagedReferenceChange || _preparedManagedReferenceChange ||
        player->IsBeingTeleportedNear() || player->IsBeingTeleportedFar())
        return false;
    W::OwnerCallbackContext::Scope scope(this,player,_altOwnerAttachmentGeneration);
    auto fence=owner->ReadAttachedFence(key->guid,key->account,{_managedSessionToken,_altOwnerAttachmentGeneration});
    if (!fence || fence->key.token!=key->token || !MatchesManagedCharacterAttachment(*owner,*fence,player) ||
        !owner->MatchesAttachedFence(*fence) || !coverage(*this,*fence,Coverage::Prepare) ||
        manager->_nativeAutosaveCoverage!=coverage)
        return false;
    auto money=CharacterDatabase.Query(
        "SELECT money FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL AND {}",
        key->guid,key->account,W::ManagedCharacterAdmissionSql::Current(*fence));
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
    if (!money || money->GetRowCount()!=1 || money->GetFieldCount()!=1 || money->Fetch()[0].IsNull() ||
        !ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
        return false;
    auto saveId=ids->Fetch()[0].Get<uint64>();
    if (!saveId || !MatchesManagedCharacterAttachment(*owner,*fence,player) ||
        !owner->MatchesAttachedFence(*fence) || !coverage(*this,*fence,Coverage::Prepare) ||
        manager->_nativeAutosaveCoverage!=coverage)
        return false;
    auto original=std::make_shared<W::DurableCharacterFence const>(*fence);
    if (!_managedNativeAutosaveRequested.exchange(false)) return false;
    request.fence=std::move(original);
    request.saveId=saveId;
    request.generation=_altOwnerAttachmentGeneration;
    request.currentPet=player->GetPet()!=nullptr;
    request.phase=ManagedNativeAutosavePhase::Blocked; // conservative on any refusal/exception
    BeginManagedFullSaveGameplayHold();
    try
    {
        auto persisted=money->Fetch()[0].Get<uint32>();
        bool submitted=request.currentPet?
            SubmitManagedFullSaveWithCurrentPet(*request.fence,saveId,persisted,true):
            SubmitManagedFullSave(*request.fence,saveId,persisted,true);
        if (submitted) request.phase=ManagedNativeAutosavePhase::WaitingProof;
    }
    catch (...)
    {
        LOG_ERROR("server","Managed autosave preparation retained for account {}",GetAccountId());
    }
    return true;
}

void WorldSession::PollManagedNativeFinalLogout()
{
    namespace W=Acore::CharacterWriteOrdering;
    using State=W::ManagedCharacterCoordinator::State;
    using Coverage=WorldSessionMgr::NativeFinalCoveragePhase;
    auto* manager=sWorldSessionMgr;
    auto* owner=manager->GetManagedCharacterCoordinator();
    auto const coverage=manager->_nativeFinalCoverage;
    auto& request=_managedFinalLogout;
    auto* player=GetPlayer();
    auto key=_managedNativeAdmissionKey;
    if (!owner || !coverage || !key || !HasManagedNativeLifecycle() ||
        _managedNativeAdmissionPhase!=ManagedNativeAdmissionPhase::Attached ||
        _managedNativeAutosave.phase!=ManagedNativeAutosavePhase::None ||
        !_managedNativeLogoutRequested.load()) return;
    W::OwnerCallbackContext::Scope scope(this,player,_altOwnerAttachmentGeneration);
    if (request.phase==ManagedFinalLogoutPhase::None)
    {
        // Outstanding operation must settle or enter explicit recovery
        // first; ordinary final save cannot discharge another receipt.
        if (!player || !_managedSessionToken || HasManagedIpPurchasePending() ||
            HasControlledRelogSavePending() || _pendingChallengeHardcoreDeath ||
            _pendingChallengeSemiPenalty || _pendingChallengeRewardBatch ||
            _pendingChallengeRewardMail || _pendingChallengeRewardItem ||
            _heldChallengeRewardCreation || _heldChallengeRewardCreationItem ||
            _completedChallengeRewardMail || _submittedManagedReferenceChange ||
            _preparedManagedReferenceChange || PlayerLoading() ||
            player->IsBeingTeleportedNear() || player->IsBeingTeleportedFar()) return;
        auto fence=owner->ReadAttachedFence(key->guid,key->account,
            {_managedSessionToken,_altOwnerAttachmentGeneration});
        if (!fence || fence->key.token!=key->token || !owner->MatchesNativeLoadLease(fence->key,player->_characterWriteLease) ||
            !coverage(*this,*fence,Coverage::Prepare) || manager->_nativeFinalCoverage!=coverage)
            return;
        auto money=CharacterDatabase.Query(
            "SELECT money FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL AND {}",
            key->guid,key->account,W::ManagedCharacterAdmissionSql::Current(*fence));
        auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
        if (!money || money->GetRowCount()!=1 || money->GetFieldCount()!=1 || money->Fetch()[0].IsNull() ||
            !ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull())
            return;
        auto saveId=ids->Fetch()[0].Get<uint64>();
        if (!saveId || GetPlayer()!=player || !owner->MatchesAttachedFence(*fence) ||
            !coverage(*this,*fence,Coverage::Prepare) || manager->_nativeFinalCoverage!=coverage)
            return;
        // Original save attempt is single-use. Even refusal or exception
        // after local logout preparation retains the same owner.
        auto frozen=std::make_shared<W::DurableCharacterFence const>(*fence);
        BeginManagedFullSaveGameplayHold();
        m_playerLogout=true;
        m_playerSave=true;
        try
        {
            if (SubmitManagedNativeFinalLogout(*fence,saveId,money->Fetch()[0].Get<uint32>(),true))
                return;
        }
        catch (...)
        {
            request.fence=std::move(frozen);
            request.saveId=saveId;
            request.generation=_altOwnerAttachmentGeneration;
            request.phase=ManagedFinalLogoutPhase::Blocked;
            throw;
        }
        request.fence=std::move(frozen);
        request.saveId=saveId;
        request.generation=_altOwnerAttachmentGeneration;
        request.phase=ManagedFinalLogoutPhase::Blocked;
        return;
    }
    if (!request.fence) return;
    if (request.phase==ManagedFinalLogoutPhase::WaitingProof)
    {
        auto state=owner->Status(request.fence->key.guid);
        if (!state || *state==State::Blocked)
        { request.phase=ManagedFinalLogoutPhase::Blocked; return; }
        if (*state!=State::FullSaveReady) return;
        if (!coverage(*this,*request.fence,Coverage::Detach) || manager->_nativeFinalCoverage!=coverage)
            return;
        if (!DetachManagedNativeFinalLogout(true))
            request.phase=ManagedFinalLogoutPhase::Blocked;
        return;
    }
    if (request.phase==ManagedFinalLogoutPhase::WaitingDrain)
    {
        if (player || !request.offline || !request.offline->valid())
        { request.phase=ManagedFinalLogoutPhase::Blocked; return; }
        if (request.offline->wait_for(std::chrono::seconds(0))!=std::future_status::ready ||
            !coverage(*this,*request.fence,Coverage::Drain) || manager->_nativeFinalCoverage!=coverage)
            return;
        if (!request.retirementId)
        {
            auto ids=CharacterDatabase.Query("SELECT UUID_SHORT()");
            if (!ids || ids->GetRowCount()!=1 || ids->GetFieldCount()!=1 || ids->Fetch()[0].IsNull()) return;
            request.retirementId=ids->Fetch()[0].Get<uint64>();
        }
        if (!request.retirementId || !coverage(*this,*request.fence,Coverage::Drain) ||
            manager->_nativeFinalCoverage!=coverage) return;
        if (!RetireManagedNativeFinalLogout(request.retirementId,true))
            request.phase=ManagedFinalLogoutPhase::Blocked;
    }
}

bool WorldSession::RetainManagedFinalLogoutForManager()
{
    namespace W=Acore::CharacterWriteOrdering;
    if (_managedNativeLogoutRequested.load() && _managedFinalLogout.phase!=ManagedFinalLogoutPhase::Retiring &&
        _managedFinalLogout.phase!=ManagedFinalLogoutPhase::Blocked)
        PollManagedNativeFinalLogout();
    if (_managedFinalLogout.phase==ManagedFinalLogoutPhase::Retiring && !GetPlayer())
    {
        W::OwnerCallbackContext::Scope scope(this,nullptr,_altOwnerAttachmentGeneration);
        (void)CompleteManagedNativeFinalRetirement();
    }
    return _managedFinalLogout.phase!=ManagedFinalLogoutPhase::None;
}

bool WorldSession::CompleteManagedNativeFinalRetirement()
{
    namespace W=Acore::CharacterWriteOrdering;
    auto& request=_managedFinalLogout;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!coordinator || !request.fence || request.phase!=ManagedFinalLogoutPhase::Retiring ||
        GetPlayer() || request.generation+1!=_altOwnerAttachmentGeneration ||
        !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration) ||
        GetAccountId()!=request.fence->key.account ||
        ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(request.fence->key.guid)))
        return false;
    auto settled=*request.fence;
    ++settled.revision;
    W::ManagedSessionAttachment const detached{_managedSessionToken,_altOwnerAttachmentGeneration};
    if (!coordinator->ForgetNativeFinalRetirement(settled,request.saveId,detached))
        return false;
    request={};
    _managedNativeAdmissionKey.reset();
    _managedNativeAdmissionHolder.reset();
    _managedNativeAdmissionPhase=ManagedNativeAdmissionPhase::None;
    _managedNativeLogoutRequested=false;
    _managedNativeAutosaveRequested.store(false);
    if (IsSocketClosed() || IsKicked())
        AbandonDisconnectedManagedSaveIngress();
    ReleaseManagedFullSaveGameplayHold();
    _managedNativeLifecycleRetained.store(false);
    if (!IsSocketClosed() && !IsKicked())
    {
        SendPacket(WorldPackets::Character::LogoutComplete().Write());
        LOG_DEBUG("network","SESSION: Sent verified managed logout complete");
    }
    return true;
}

bool WorldSession::CompleteManagedFullSave(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,bool allOwnerStateAndIndependentWritersRecovered)
{
    // Existing public signature never grants disconnected authority or
    // substitutes its caller's boolean for commissioned live coverage.
    auto* manager=sWorldSessionMgr;
    auto* owner=manager->GetManagedCharacterCoordinator();
    auto coverage=manager->_nativeAutosaveCoverage;
    if (!allOwnerStateAndIndependentWritersRecovered || !owner || !coverage ||
        !MatchesManagedAutosaveReconciliation(*owner,fence,saveId,GetPlayer(),false) ||
        !coverage(*this,fence,WorldSessionMgr::NativeAutosaveCoveragePhase::Reconcile) ||
        manager->_nativeAutosaveCoverage!=coverage)
        return false;
    return CompleteManagedFullSaveRetained(fence,saveId,true,false);
}

bool WorldSession::CompleteManagedFullSaveRetained(Acore::CharacterWriteOrdering::DurableCharacterFence const& fence,
    uint64 saveId,bool allOwnerStateAndIndependentWritersRecovered,bool disconnected)
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!allOwnerStateAndIndependentWritersRecovered || !coordinator ||
        !MatchesManagedAutosaveReconciliation(*coordinator,fence,saveId,player,disconnected)) return false;
    // The real external hold must cover ALL live-state changes from
    // preparation through this acknowledgement. The coordinator checks
    // the exact save identity, attached fence, durable proof and balance.
    // A failed or uncertain save never consumes the retained quest state.
    if (!player->GetAchievementMgr()->MatchesManagedSave() || !player->MatchesManagedInventorySave() ||
        !player->GetReputationMgr().MatchesManagedSave() || !player->MatchesManagedQuestSave() ||
        !player->MatchesManagedTrainingSave() || !player->MatchesManagedTimedSave() ||
        !player->MatchesManagedSettingsSave() || !player->MatchesManagedMailSave() ||
        !MatchesManagedTutorialSave() ||
        !coordinator->ConfirmFullSave(fence,saveId,player->GetMoney(),true))
        return false;

    ClearManagedFullSavePendingQuests(*player);
    return true;
}

void WorldSession::ClearManagedFullSavePendingQuests(Player& player)
{
    player.GetAchievementMgr()->AcknowledgeManagedSave();
    player.AcknowledgeManagedInventorySave();
    player.GetReputationMgr().AcknowledgeManagedSave();
    player.AcknowledgeManagedQuestSave();
    player.AcknowledgeManagedTrainingSave();
    player.AcknowledgeManagedTimedSave();
    player.AcknowledgeManagedSettingsSave();
    player.AcknowledgeManagedMailSave();
    AcknowledgeManagedTutorialSave();
}

void WorldSession::ClearControlledRelogOffer()
{
    _controlledRelogOffer.Clear();
    _controlledOfferReview={};
    _controlledConfirmation.reset();
    _controlledQuoteIdentity.reset();
    _controlledQuoteAllocationAttempted=false;
}

uint32 WorldSession::StageControlledRelogOffer(ObjectGuid npc,uint8 service,ControlledOfferReview review)
{
    ClearControlledRelogOffer();
    auto* player=GetPlayer();
    if (!player || !review || !player->IsInWorld() || IsSocketClosed() || IsKicked() ||
        IsHeadless() || PlayerLoading() || IsLoggingOut() || HasControlledRelogSavePending() ||
        HasManagedIpPurchasePending() || _managedNativeLogoutRequested.load() ||
        !sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false))
        return 0;
    auto token=_controlledRelogOffer.Stage(_altOwnerAttachmentGeneration,
        player->GetGUID().GetCounter(),GetAccountId(),npc.GetRawValue(),service,
        std::chrono::steady_clock::now());
    if (token) _controlledOfferReview=std::move(review);
    return token;
}

bool WorldSession::ConfirmControlledRelogOffer(ObjectGuid npc,uint8 service,uint32 token)
{
    auto* player=GetPlayer();
    if (!player || !_controlledOfferReview || HasControlledRelogSavePending() || HasManagedIpPurchasePending() ||
        !_controlledRelogOffer.Confirm(token,_altOwnerAttachmentGeneration,
            player->GetGUID().GetCounter(),GetAccountId(),npc.GetRawValue(),service,
            std::chrono::steady_clock::now()))
    {
        ClearControlledRelogOffer(); return false;
    }
    return true;
}

void WorldSession::PollControlledRelogOffer()
{
    if (!_controlledRelogOffer.Confirmed()) return;
    auto* player=GetPlayer();
    auto npc=ObjectGuid(_controlledRelogOffer.Npc());
    auto review=std::move(_controlledOfferReview);
    if (!IsAltProgressionOwnerCallback(player) || HasControlledRelogSavePending() || HasManagedIpPurchasePending() ||
        !sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false) ||
        !review || !player->GetNPCIfCanInteractWith(npc,UNIT_NPC_FLAG_GOSSIP))
    {
        ClearControlledRelogOffer();
        if (player) player->SendSystemMessage("Passage offer expired or changed. No gold was charged.");
        return;
    }
    auto confirmed=_controlledRelogOffer.TakeConfirmed(_altOwnerAttachmentGeneration,
        player->GetGUID().GetCounter(),GetAccountId(),npc.GetRawValue(),std::chrono::steady_clock::now());
    ClearControlledRelogOffer();
    if (!confirmed)
    {
        player->SendSystemMessage("Passage offer expired or changed. No gold was charged.");
        return;
    }
    // Scoped to this synchronous owner callback. No raw Player pointer
    // retained, no reuse after return or exception.
    _controlledConfirmation=*confirmed;
    try { review(player); }
    catch (...)
    {
        // A managed reservation may already have been submitted. Retain
        // its original attempt and never claim a proven no-charge here.
        bool const managedPending=HasManagedIpPurchasePending();
        if (!managedPending) CancelControlledRelogSave();
        LOG_ERROR("server","Controlled relog offer callback failed for account {}",GetAccountId());
        if (GetPlayer()==player)
            player->SendSystemMessage(managedPending?
                "Purchase retained for verification. Do not repeat the purchase.":
                "Passage offer could not be processed. No gold was charged.");
    }
    ClearControlledRelogOffer();
}

std::optional<WorldSession::ControlledQuoteIdentity> WorldSession::AllocateControlledQuoteIdentity(Player* player,uint8 service)
{
    if (!_controlledConfirmation || _controlledQuoteAllocationAttempted ||
        !IsAltProgressionOwnerCallback(player) || HasControlledRelogSavePending() ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalControlledRelogPayments",false))
        return std::nullopt;
    auto const confirmed=*_controlledConfirmation;
    if (confirmed.service!=service || confirmed.generation!=_altOwnerAttachmentGeneration ||
        confirmed.guid!=player->GetGUID().GetCounter() || confirmed.account!=GetAccountId())
        return std::nullopt;
    _controlledQuoteAllocationAttempted=true;
    // UUID_SHORT gives a server-issued candidate, not a durable claim.
    // The existing immutable operation PK and reservation assertions are
    // the final uniqueness authority; restored DB/server clocks may
    // cause collisions. Refuse known collisions, never retry a payment.
    auto ids=CharacterDatabase.Query("SELECT UUID_SHORT(),UUID_SHORT()");
    if (!ids || ids->GetRowCount()!=1 || ids->Fetch()[0].IsNull() || ids->Fetch()[1].IsNull())
        return std::nullopt;
    uint64 const operation=ids->Fetch()[0].Get<uint64>();
    uint64 const epoch=_controlledQuoteEpoch?_controlledQuoteEpoch:ids->Fetch()[1].Get<uint64>();
    if (!operation || !epoch || operation==epoch) return std::nullopt;
    auto available=CharacterDatabase.Query(
        "SELECT IF(NOT EXISTS (SELECT 1 FROM ip_alt_operation WHERE operation_id={})"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_managed_assertion WHERE operation_id={}),1,0)",operation,operation);
    if (!available || available->GetRowCount()!=1 || available->Fetch()[0].IsNull() ||
        available->Fetch()[0].Get<uint32>()!=1) return std::nullopt;
    _controlledQuoteEpoch=epoch;
    _controlledQuoteIdentity=ControlledQuoteIdentity{operation,epoch,confirmed.sequence,
        confirmed.guid,confirmed.account,service};
    return _controlledQuoteIdentity;
}

bool WorldSession::ManagedIpOfferModeRequested()
{
    return !ProtectedWriteOwnershipEnabled() &&
        sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) &&
        sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalVezrathPurchases",false) &&
        sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalControlledRelogPayments",false) &&
        sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) &&
        sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false);
}

bool WorldSession::MatchesManagedIpConfirmation(Player* player,uint8 service)
{
    if (!_controlledConfirmation || !IsAltProgressionOwnerCallback(player) ||
        _controlledConfirmation->service!=service) return false;
    auto const confirmation=*_controlledConfirmation;
    if (!confirmation.MatchesBeforeDetach(_altOwnerAttachmentGeneration,
        player->GetGUID().GetCounter(),GetAccountId(),confirmation.npc,std::chrono::steady_clock::now()))
        return false;
    auto* npc=player->GetNPCIfCanInteractWith(ObjectGuid(confirmation.npc),UNIT_NPC_FLAG_GOSSIP);
    return npc && npc->GetEntry()==390011;
}

std::shared_ptr<Acore::CharacterWriteOrdering::DurableCharacterFence const>
WorldSession::ReadConfirmedManagedIpFence(Player* player,uint8 service)
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!owner || !ManagedIpOfferModeRequested() || !_commissionedIpPurchaseCoverage ||
        !_controlledConfirmation || _controlledQuoteAllocationAttempted ||
        HasManagedIpPurchasePending() || HasControlledRelogSavePending() || _managedNativeLogoutRequested.load() ||
        !_managedSessionToken || !MatchesManagedIpConfirmation(player,service)) return {};
    auto fence=owner->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),
        {_managedSessionToken,_altOwnerAttachmentGeneration});
    if (!fence || !MatchesManagedCharacterAttachment(*owner,*fence,player)) return {};
    return std::make_shared<W::DurableCharacterFence const>(*fence);
}

std::optional<WorldSession::ControlledQuoteIdentity> WorldSession::AllocateManagedIpQuoteIdentity(
    Player* player,uint8 service,Acore::CharacterWriteOrdering::DurableCharacterFence const& fence)
{
    auto current=ReadConfirmedManagedIpFence(player,service);
    if (!current || current->key.guid!=fence.key.guid || current->key.account!=fence.key.account ||
        current->key.token!=fence.key.token || current->epoch!=fence.epoch ||
        current->revision!=fence.revision) return std::nullopt;
    auto id=AllocateControlledQuoteIdentity(player,service);
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!id || !owner || id->operationId==fence.epoch ||
        !MatchesManagedIpConfirmation(player,service) ||
        !MatchesManagedCharacterAttachment(*owner,fence,player) || !owner->MatchesAttachedFence(fence))
        return std::nullopt;
    // A native quote uses the actual durable owner epoch. The original
    // confirmed offer sequence and operation ID are retained unchanged.
    id->sessionEpoch=fence.epoch;
    _controlledQuoteIdentity=*id;
    return id;
}

void WorldSession::PollManagedIpPurchase()
{
    if (!_managedIpPurchasePoll || !_pendingManagedIpPurchase || !_commissionedIpPurchaseCoverage ||
        !IsAltProgressionOwnerCallback(GetPlayer())) return;
    auto poll=_managedIpPurchasePoll;
    try { poll(*this); }
    catch (...)
    {
        _managedIpPurchasePoll=nullptr; // keep original attempt and pending flag
        LOG_ERROR("server","Managed IP purchase continuation retained for account {}",GetAccountId());
    }
}

bool WorldSession::MatchesControlledQuoteIdentity(Player const* player,ControlledQuoteIdentity const& id) const
{
    if (!_controlledConfirmation || !_controlledQuoteIdentity ||
        !IsAltProgressionOwnerCallback(player)) return false;
    auto const& expected=*_controlledQuoteIdentity;
    return _controlledConfirmation->generation==_altOwnerAttachmentGeneration &&
        expected.guid==player->GetGUID().GetCounter() && expected.account==GetAccountId() &&
        id.operationId==expected.operationId && id.sessionEpoch==expected.sessionEpoch &&
        id.stateVersion==expected.stateVersion && id.guid==expected.guid &&
        id.account==expected.account && id.service==expected.service;
}

bool WorldSession::HasControlledRelogSavePending() const
{
    return _controlledRelogSave.phase!=ControlledRelogPhase::None;
}

void WorldSession::CancelControlledRelogSave()
{
    // Do not let a generic cancellation release an unknown submission.
    if (_controlledRelogSave.phase==ControlledRelogPhase::Quarantined) return;
    // Cancellation is not cancellation of already submitted DB work.
    if (_controlledRelogSave.phase==ControlledRelogPhase::WaitingSave &&
        ((_controlledRelogSave.finalSave && _controlledRelogSave.finalSave->valid()) ||
         (_controlledRelogSave.offlineSave && _controlledRelogSave.offlineSave->valid())))
    {
        _controlledRelogSave.revalidate=nullptr;
        return;
    }
    _controlledRelogSave={};
}

namespace
{
    // Set once in World::LoadConfigSettings before sessions are admitted.
    std::optional<bool> ProtectedWriteOwnershipAtStartup;
}

void WorldSession::InitializeProtectedWriteOwnership(bool requested)
{
    if (ProtectedWriteOwnershipAtStartup.has_value())
    {
        if (*ProtectedWriteOwnershipAtStartup!=requested)
            LOG_WARN("server.loading","ExperimentalWriteOwnership is startup-only; restart required to change its value");
        return;
    }
    ProtectedWriteOwnershipAtStartup=requested;
}

bool WorldSession::ProtectedWriteOwnershipEnabled()
{
    return ProtectedWriteOwnershipAtStartup.value_or(false);
}

bool WorldSession::QueueControlledRelogSave(uint64 operationId,ControlledRelogRevalidate revalidate,
    ControlledRelogDeliver deliver)
{
    auto* player=GetPlayer();
    if (!operationId || !revalidate || !player || HasControlledRelogSavePending() || HasManagedIpPurchasePending() ||
        (deliver && (!ProtectedWriteOwnershipEnabled() ||
            !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalVezrathPurchases",false) ||
            !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalControlledRelogPayments",false) ||
            !player->_characterWriteLease ||
            player->_characterWriteLease->Token().guid!=player->GetGUID().GetCounter() ||
            !player->_characterWriteLease->Token().epoch ||
            !_controlledQuoteIdentity || _controlledQuoteIdentity->operationId!=operationId ||
            !MatchesControlledQuoteIdentity(player,*_controlledQuoteIdentity))) ||
        _exclusiveReferenceChoice.eligible || _managedReferencePreviewPending ||
        _submittedManagedReferenceChange || _preparedManagedReferenceChange ||
        CanRequestManagedReferenceChoice() ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false) ||
        !CharacterDatabase.HasSingleAsyncConnection() || sToCloud9Sidecar->ClusterModeEnabled() ||
        !player->HasPaidExpansionSnapshotLoad() || IsHeadless() || IsKicked() || IsSocketClosed() ||
        PlayerLoading() || IsLoggingOut() || GetSecurity()!=SEC_PLAYER || player->IsGameMaster() ||
        player->HasAtLoginFlag(AT_LOGIN_RENAME) || player->HasAtLoginFlag(AT_LOGIN_CUSTOMIZE) ||
        player->HasAtLoginFlag(AT_LOGIN_CHANGE_RACE) || player->HasAtLoginFlag(AT_LOGIN_CHANGE_FACTION) ||
        _altOwnerAttachmentGeneration>=std::numeric_limits<uint64>::max()-1)
        return false;
    _controlledRelogSave.phase=ControlledRelogPhase::Queued;
    _controlledRelogSave.operation=operationId;
    _controlledRelogSave.generation=_altOwnerAttachmentGeneration;
    _controlledRelogSave.guid=player->GetGUID().GetCounter();
    _controlledRelogSave.account=GetAccountId();
    _controlledRelogSave.revalidate=std::move(revalidate);
    if (deliver)
    {
        _controlledRelogSave.confirmation=_controlledConfirmation;
        _controlledRelogSave.writeToken=player->_characterWriteLease->Token();
    }
    _controlledRelogSave.deliver=std::move(deliver);
    _controlledQuoteIdentity.reset();
    return true;
}

void WorldSession::PollControlledRelogSave()
{
    namespace W=Acore::CharacterWriteOrdering;
    auto& request=_controlledRelogSave;
    if (request.phase==ControlledRelogPhase::None || request.phase==ControlledRelogPhase::Quarantined) return;
    auto refuse=[this]
    {
        if (auto* p=GetPlayer())
            p->SendSystemMessage("Controlled relog unavailable. No purchase was submitted.");
        else if (_controlledRelogSave.deliver &&
            _controlledRelogSave.generation+1==_altOwnerAttachmentGeneration &&
            GetAccountId()==_controlledRelogSave.account)
            _controlledRelogNotice.Stage(_controlledRelogSave.operation,_altOwnerAttachmentGeneration,
                _controlledRelogSave.guid,_controlledRelogSave.account,W::ControlledRelogNotice::Outcome::Refused);
        CancelControlledRelogSave();
    };
    bool allowed=!IsSocketClosed() && !IsKicked() && !IsHeadless() &&
        (!request.deliver || (ProtectedWriteOwnershipEnabled() &&
            sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalVezrathPurchases",false) &&
            sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalControlledRelogPayments",false))) &&
        sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) &&
        sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false) &&
        CharacterDatabase.HasSingleAsyncConnection() && !sToCloud9Sidecar->ClusterModeEnabled();
    if (!allowed)
    {
        if (request.phase!=ControlledRelogPhase::WaitingSave) { refuse(); return; }
        // Cancellation while waiting does not release the admission guard
        // before the ordinary save result has arrived.
        request.revalidate=nullptr;
    }
    if (request.phase==ControlledRelogPhase::Queued)
    {
        auto* player=GetPlayer();
        if (request.generation!=_altOwnerAttachmentGeneration ||
            !IsAltProgressionOwnerCallback(player) || IsLoggingOut() ||
            player->GetGUID().GetCounter()!=request.guid || GetAccountId()!=request.account ||
            !player->IsAlive() || player->IsInCombat() || player->IsInFlight() ||
            player->HasAtLoginFlag(AT_LOGIN_RENAME) || player->HasAtLoginFlag(AT_LOGIN_CUSTOMIZE) ||
            player->HasAtLoginFlag(AT_LOGIN_CHANGE_RACE) || player->HasAtLoginFlag(AT_LOGIN_CHANGE_FACTION) ||
            player->GetTradeData() || player->GetLootGUID() || player->duel ||
            player->HasAura(9454) || player->GetVehicle() || !player->FindMap() ||
            player->m_movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR) ||
            sWorldSessionMgr->FindSession(request.account)!=this ||
            sWorldSessionMgr->FindOfflineSession(request.account) ||
            sWorldSessionMgr->BlocksLegacyCharacterAdmission(request.account,request.guid) ||
            !W::MayLoadWithoutPendingPurchase(request.guid,true) ||
            !request.revalidate)
        {
            refuse(); return;
        }
        // The consumed paid offer is still bound to the exact NPC and
        // original expiry until logout begins. Non-payment save requests
        // retain their existing behavior and do not require an NPC offer.
        auto confirmedHere=[&]()
        {
            return !request.deliver || (request.confirmation && request.writeToken &&
                player->_characterWriteLease &&
                request.writeToken->guid==player->_characterWriteLease->Token().guid &&
                request.writeToken->epoch==player->_characterWriteLease->Token().epoch &&
                request.confirmation->MatchesBeforeDetach(_altOwnerAttachmentGeneration,
                    player->GetGUID().GetCounter(),GetAccountId(),request.confirmation->npc,
                    std::chrono::steady_clock::now()) &&
                player->GetNPCIfCanInteractWith(ObjectGuid(request.confirmation->npc),UNIT_NPC_FLAG_GOSSIP));
        };
        bool valid=false;
        try
        {
            valid=confirmedHere() && request.revalidate(player,request.operation) && confirmedHere();
        }
        catch (...)
        {
            LOG_ERROR("server.worldserver","Controlled relog pre-detach validation failed for operation {}",request.operation);
        }
        if (!valid)
        {
            refuse(); return;
        }
        request.phase=ControlledRelogPhase::Detaching;
        WorldPackets::Character::LogoutResponse response;
        response.LogoutResult=0;
        response.Instant=true;
        SendPacket(response.Write());
        // Use the actual normal logout, not a synthetic online flag.
        LogoutPlayer(true);
        return;
    }
    if (request.phase==ControlledRelogPhase::WaitingSave)
    {
        auto pending=[](std::optional<TransactionFuture> const& future)
        {
            return future && future->valid() &&
                future->wait_for(std::chrono::seconds(0))!=std::future_status::ready;
        };
        if (pending(request.finalSave) || pending(request.offlineSave))
            return;
        auto consume=[](std::optional<TransactionFuture>& future)
        {
            bool success=false;
            if (future && future->valid())
                try { success=future->get(); } catch (...) { success=false; }
            future.reset();
            return success;
        };
        bool saved=consume(request.finalSave);
        bool markedOffline=consume(request.offlineSave);
        if (!saved || !markedOffline || !request.revalidate || GetPlayer() || PlayerLoading() || PlayerLogout() ||
            request.generation+1!=_altOwnerAttachmentGeneration ||
            !request.removedFromMap || GetAccountId()!=request.account ||
            !W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration) ||
            sWorldSessionMgr->FindSession(request.account)!=this ||
            sWorldSessionMgr->FindOfflineSession(request.account) ||
            sWorldSessionMgr->FindOfflineSessionForCharacterGUID(request.guid) ||
            ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(request.guid)) ||
            sWorldSessionMgr->BlocksLegacyCharacterAdmission(request.account,request.guid))
        {
            refuse(); return;
        }
        // A positive UPDATE acknowledgement alone can match zero rows.
        // Require the exact nondeleted owner and persisted offline flag.
        auto offline=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL AND online=0",
            request.guid,request.account);
        if (!offline || offline->GetRowCount()!=1 || offline->Fetch()[0].IsNull() ||
            offline->Fetch()[0].Get<uint64>()!=1)
        {
            refuse(); return;
        }
        request.phase=ControlledRelogPhase::Ready;
        request.readyUntil=std::chrono::steady_clock::now()+std::chrono::seconds(15);
    }
    if (request.phase!=ControlledRelogPhase::Ready) return;
    if (std::chrono::steady_clock::now()>=request.readyUntil)
    {
        refuse(); return;
    }
    if (!request.deliver) return;
    if (!HasVerifiedControlledRelogSave(request.operation,request.guid,request.account) ||
        sWorldSessionMgr->FindSession(request.account)!=this ||
        sWorldSessionMgr->FindOfflineSession(request.account) ||
        sWorldSessionMgr->FindOfflineSessionForCharacterGUID(request.guid) ||
        ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(request.guid)) ||
        sWorldSessionMgr->BlocksLegacyCharacterAdmission(request.account,request.guid))
    {
        refuse(); return;
    }
    // One synchronous manager-owned delivery attempt. Never replay a
    // callback after submission, exception, timeout or loss of socket.
    auto deliver=std::move(request.deliver);
    auto const operation=request.operation;
    auto const guid=request.guid,account=request.account;
    auto outcome=ControlledRelogDelivery::Uncertain;
    try { outcome=deliver(*this,operation,guid,account); } catch (...) { }
    if (outcome==ControlledRelogDelivery::Uncertain)
    {
        request.phase=ControlledRelogPhase::Quarantined;
        request.revalidate=nullptr;
        LOG_ERROR("server.worldserver","Controlled relog operation {} character {}: uncertain outcome; account held for recovery",operation,guid);
        KickPlayer("Controlled relog purchase requires recovery");
        return;
    }
    if (outcome==ControlledRelogDelivery::Retained)
    {
        LOG_WARN("server.worldserver","Controlled relog operation {} character {}: durable unpaid reservation retained",operation,guid);
        KickPlayer("Controlled relog reservation requires recovery");
    }
    else if (outcome==ControlledRelogDelivery::Settled || outcome==ControlledRelogDelivery::Refused)
    {
        _controlledRelogNotice.Stage(operation,_altOwnerAttachmentGeneration,guid,account,
            outcome==ControlledRelogDelivery::Settled?W::ControlledRelogNotice::Outcome::Settled:
                W::ControlledRelogNotice::Outcome::Refused);
    }
    CancelControlledRelogSave();
}

void WorldSession::DeliverControlledRelogNotice(Player* player)
{
    namespace W=Acore::CharacterWriteOrdering;
    if (!player || player!=GetPlayer() || player->GetSession()!=this ||
        !player->IsInWorld() || PlayerLoading() || IsHeadless() || IsKicked() || IsSocketClosed())
    {
        _controlledRelogNotice.Clear();
        return;
    }
    auto notice=_controlledRelogNotice.Take(_altOwnerAttachmentGeneration,player->GetGUID().GetCounter(),GetAccountId());
    if (!notice) return;
    if (notice->outcome==W::ControlledRelogNotice::Outcome::Settled)
        player->SendSystemMessage("Your Character Services purchase was recorded successfully. Review your updated progression with Chronomancer Vezrath.");
    else
        player->SendSystemMessage("Your Character Services purchase did not complete. No purchase payment was taken. Review the offer again with Chronomancer Vezrath.");
}

bool WorldSession::HasVerifiedControlledRelogSave(uint64 operationId,uint32 guid,uint32 account) const
{
    namespace W=Acore::CharacterWriteOrdering;
    auto const& request=_controlledRelogSave;
    return request.phase==ControlledRelogPhase::Ready &&
        request.operation==operationId && request.guid==guid && request.account==account &&
        GetAccountId()==account && request.generation+1==_altOwnerAttachmentGeneration &&
        request.removedFromMap && !GetPlayer() && !PlayerLoading() && !PlayerLogout() &&
        !IsSocketClosed() && !IsKicked() && !IsHeadless() &&
        std::chrono::steady_clock::now()<request.readyUntil &&
        W::OwnerCallbackContext::MatchesEmptySession(this,_altOwnerAttachmentGeneration);
}

bool WorldSession::QueueExclusiveReferenceChoice(uint8 requestedMode,bool (*eligible)(Player*),
    uint32 requestedReference,uint64 authorizationRevision)
{
    auto* player=GetPlayer();
    // Only the thread-unsafe gossip select path queues a value request.
    // No database mutation or Player pointer is retained here.
    if (!eligible || !player || !eligible(player) ||
        !((requestedMode==1 && requestedReference && requestedReference!=player->GetGUID().GetCounter() && authorizationRevision) ||
          ((requestedMode==0 || requestedMode==2) && !requestedReference && !authorizationRevision)) ||
        HasControlledRelogSavePending() ||
        (_exclusiveReferenceChoice.eligible && !_exclusiveReferenceChoice.initializeOnly) || _managedReferencePreviewPending ||
        _submittedManagedReferenceChange || _preparedManagedReferenceChange ||
        CanRequestManagedReferenceChoice() ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) ||
        !player->HasPaidExpansionSnapshotLoad() || IsHeadless() || IsKicked() ||
        IsSocketClosed() || PlayerLoading() || PlayerLogout() ||
        GetSecurity()!=SEC_PLAYER || player->IsGameMaster())
        return false;
    _exclusiveReferenceChoice={_altOwnerAttachmentGeneration,player->GetGUID().GetCounter(),
        GetAccountId(),requestedMode,eligible,requestedReference,authorizationRevision};
    return true;
}

bool WorldSession::QueueDefaultReferenceInitialization(bool (*eligible)(Player*))
{
    if (_defaultReferenceChecked || _exclusiveReferenceChoice.eligible ||
        !QueueExclusiveReferenceChoice(0,eligible)) return false;
    _exclusiveReferenceChoice.initializeOnly=true;
    return true;
}

void WorldSession::PollExclusiveReferenceChoice()
{
    namespace W=Acore::CharacterWriteOrdering;
    namespace R=W::ExclusiveReferencePreference;
    auto const request=_exclusiveReferenceChoice;
    _exclusiveReferenceChoice={};
    auto* current=GetPlayer();
    if (!request.eligible || request.generation!=_altOwnerAttachmentGeneration ||
        !IsAltProgressionOwnerCallback(current) ||
        current->GetGUID().GetCounter()!=request.guid || GetAccountId()!=request.account ||
        !request.eligible(current) || CanRequestManagedReferenceChoice() ||
        _managedReferencePreviewPending || _submittedManagedReferenceChange || _preparedManagedReferenceChange ||
        !sConfigMgr->GetOption<bool>("CosmicAltProgression.ExperimentalLoginSnapshot",false) ||
        sWorldSessionMgr->BlocksLegacyCharacterAdmission(request.account,request.guid))
        return;
    auto unavailable=[current,&request] {
        if (!request.initializeOnly)
            current->SendSystemMessage("Reference change unavailable or stale. No gold was charged.");
    };
    if (!W::MayLoadWithoutPendingPurchase(request.guid,true)) { unavailable(); return; }
    auto schema=CharacterDatabase.Query(
        "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
        " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB'"
        " AND BINARY TABLE_NAME IN ('ip_alt_reference','ip_alt_active_operation','cosmic_character_owner_active')");
    if (!schema || schema->GetRowCount()!=1 || schema->Fetch()[0].IsNull() ||
        schema->Fetch()[0].Get<uint64>()!=3) { unavailable(); return; }
    if (request.mode==1)
    {
        auto legacy=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
            " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME='ip_alt_legacy_authorization'");
        if (!legacy || legacy->GetRowCount()!=1 || legacy->Fetch()[0].IsNull() ||
            legacy->Fetch()[0].Get<uint64>()!=1) { unavailable(); return; }
    }
    auto plan=R::Decode(request.guid,request.account,request.mode,
        CharacterDatabase.Query(R::ReadSql(request.guid,request.account)),
        request.requestedReference,request.authorizationRevision);
    if (!plan) { unavailable(); return; }
    if (request.initializeOnly)
    {
        // Read and CAS on the manager owner tick. A saved choice is
        // already authoritative, including explicit unlink. No update.
        if (plan->priorRevision) { _defaultReferenceChecked=true; return; }
        auto result=R::InitializeDefault(*plan);
        if (result==R::Result::VerifiedCommit)
            _defaultReferenceChecked=true;
        else if (result==R::Result::Uncertain)
        {
            _defaultReferenceChecked=true;
            current->SendSystemMessage("Automatic reference preference could not be confirmed. Review your preference or relog before retrying. No gold was charged.");
        }
        // Definite busy/refusal can be re-read on another NPC visit.
        return;
    }
    auto result=R::Submit(*plan);
    if (result==R::Result::VerifiedCommit)
        current->SendSystemMessage(request.mode==0
            ? "Automatic reference preference saved. Eligible characters must still be verified."
            : request.mode==1 ? "Your chosen reference has been saved. Your progression has not changed."
            : "Reference unlinked. Your progression has not changed.");
    else if (result==R::Result::Uncertain)
        current->SendSystemMessage("Reference change could not be confirmed. Review your saved preference before making another choice. No gold was charged.");
    else
        unavailable();
}

bool WorldSession::QueueManagedReferencePreview(uint8 requestedMode)
{
    return QueueManagedReferenceRequest(requestedMode,nullptr);
}

bool WorldSession::QueueManagedReferenceChoice(uint8 requestedMode,bool (*eligible)(Player*))
{
    if (!eligible || !CanRequestManagedReferenceChoice() || !GetPlayer() || !eligible(GetPlayer()))
        return false;
    return QueueManagedReferenceRequest(requestedMode,eligible);
}

bool WorldSession::QueueManagedReferenceRequest(uint8 requestedMode,bool (*eligible)(Player*))
{
    namespace W=Acore::CharacterWriteOrdering;
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!coordinator || !player || !_managedSessionToken || _managedReferencePreviewPending ||
        _submittedManagedReferenceChange ||
        (requestedMode!=0 && requestedMode!=2) || !player->IsInWorld() ||
        !player->HasPaidExpansionSnapshotLoad() || GetSecurity()!=SEC_PLAYER || player->IsGameMaster() ||
        IsHeadless() || IsKicked() || IsSocketClosed() || PlayerLoading() || PlayerLogout() ||
        player->IsBeingTeleportedNear() || player->IsBeingTeleportedFar() ||
        !sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false)) return false;
    auto fence=coordinator->ReadAttachedFence(player->GetGUID().GetCounter(),GetAccountId(),
        {_managedSessionToken,_altOwnerAttachmentGeneration});
    if (!fence) return false;
    auto op=W::ManagedReferenceChangeSql::ReferenceOperation(*fence);
    if (!op) return false;
    auto const generation=_altOwnerAttachmentGeneration;
    auto query=CharacterDatabase.AsyncQuery(Acore::StringFormat(
        "SELECT r.mode,r.reference_guid,r.revision FROM characters c"
        " LEFT JOIN ip_alt_reference r ON r.buyer_guid=c.guid"
        " WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL AND {}"
        " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=c.guid)",
        fence->key.guid,fence->key.account,W::ManagedCharacterAdmissionSql::Current(*fence)));
    _preparedManagedReferenceChange.reset();
    _managedReferencePreviewPending=true;
    _queryProcessor.AddCallback(query.WithCallback([this,generation,fence=*fence,operation=*op,requestedMode,eligible](QueryResult row)
    {
        if (generation!=_altOwnerAttachmentGeneration) return;
        _managedReferencePreviewPending=false;
        auto* current=GetPlayer();
        auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
        if (!owner || !MatchesManagedCharacterAttachment(*owner,fence,current) ||
            !owner->MatchesAttachedFence(fence) ||
            !sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) ||
            !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false)) return;
        if (!row || row->GetRowCount()!=1)
        {
            current->SendSystemMessage("Reference preference is unavailable. No change was saved.");
            return;
        }
        auto* f=row->Fetch();
        bool absent=f[0].IsNull() && f[1].IsNull() && f[2].IsNull();
        if (!absent && (f[0].IsNull() || f[2].IsNull() ||
            (f[0].Get<uint8>()==1 ? f[1].IsNull() : !f[1].IsNull())))
        {
            current->SendSystemMessage("Reference preference is invalid. No change was saved.");
            return;
        }
        W::ManagedReferenceChange plan{fence,operation,absent?0:f[2].Get<uint64>(),
            absent?uint8(0):f[0].Get<uint8>(),f[1].IsNull()?0:f[1].Get<uint32>(),requestedMode};
        if (!W::ManagedReferenceChangeSql::Valid(plan) || (!absent && !plan.priorPreferenceRevision))
        {
            current->SendSystemMessage("Reference preference is invalid. No change was saved.");
            return;
        }
        _preparedManagedReferenceChange=std::make_shared<W::ManagedReferenceChange const>(std::move(plan));
        if (!eligible)
        {
            current->SendSystemMessage("Reference preference checked. No gold was charged and no change was saved.");
            return;
        }
        // A real confirmed NPC choice is distinct from a read-only preview.
        // Keep the explicit writer boundary: no synthesized proof flag.
        if (!CanRequestManagedReferenceChoice() || !eligible(current))
        {
            _preparedManagedReferenceChange.reset();
            current->SendSystemMessage("Reference change is unavailable. No gold was charged.");
            return;
        }
        auto submitted=_preparedManagedReferenceChange;
        if (!SubmitManagedReferenceChange(*submitted,CanRequestManagedReferenceChoice()))
        {
            _preparedManagedReferenceChange.reset();
            current->SendSystemMessage("Reference change could not be submitted or verified. No gold was charged.");
            return;
        }
        _submittedManagedReferenceChange=std::move(submitted);
        _managedReferenceBlockedReported=false;
        current->SendSystemMessage("Reference change submitted; confirming the saved preference. No gold was charged.");
    }));
    return true;
}

std::shared_ptr<Acore::CharacterWriteOrdering::ManagedReferenceChange const> WorldSession::ReadPreparedManagedReferenceChange()
{
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!owner || !_preparedManagedReferenceChange ||
        !MatchesManagedCharacterAttachment(*owner,_preparedManagedReferenceChange->fence,GetPlayer()) ||
        !owner->MatchesAttachedFence(_preparedManagedReferenceChange->fence)) return {};
    return _preparedManagedReferenceChange;
}

bool WorldSession::SubmitManagedReferenceChange(Acore::CharacterWriteOrdering::ManagedReferenceChange const& plan,
    bool exclusiveReferenceWritersVerified)
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    if (!exclusiveReferenceWritersVerified || !coordinator ||
        !sConfigMgr->GetOption<bool>("CharacterServices.Enable",false) ||
        !sConfigMgr->GetOption<bool>("CharacterServices.AltProgression.Enable",false) ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        !player->HasPaidExpansionSnapshotLoad() ||
        GetSecurity()!=SEC_PLAYER || player->IsGameMaster() ||
        plan.fence.key.guid!=player->GetGUID().GetCounter() ||
        plan.fence.key.account!=GetAccountId() ||
        !coordinator->MatchesAttachedFence(plan.fence)) return false;
    auto prepared=ReadPreparedManagedReferenceChange();
    if (!prepared || !Acore::CharacterWriteOrdering::ManagedReferenceChangeSql::Same(*prepared,plan)) return false;
    // Consume the exact preview once. No fallback or retry on failure.
    _preparedManagedReferenceChange.reset();
    // No money or live progression changes. No success message on submission.
    return coordinator->SubmitReferenceChange(plan);
}

bool WorldSession::CompleteManagedReferenceChange(Acore::CharacterWriteOrdering::ManagedReferenceChange const& plan,
    bool ownerAndQuoteStateRecovered)
{
    auto* coordinator=sWorldSessionMgr->GetManagedCharacterCoordinator();
    auto* player=GetPlayer();
    // Settlement must remain possible if the feature is disabled after
    // submission. Owner/quote recovery is still an external obligation.
    if (!ownerAndQuoteStateRecovered || !coordinator ||
        !MatchesManagedCharacterAttachment(*coordinator,plan.fence,player) ||
        plan.fence.key.guid!=player->GetGUID().GetCounter() ||
        plan.fence.key.account!=GetAccountId() ||
        !coordinator->MatchesReferenceChangeDelivery(plan)) return false;
    return coordinator->ConfirmReferenceChange(plan.fence,plan.operation,true);
}

void WorldSession::PollManagedReferenceChoice()
{
    namespace W=Acore::CharacterWriteOrdering;
    auto const plan=_submittedManagedReferenceChange;
    auto* player=GetPlayer();
    auto* owner=sWorldSessionMgr->GetManagedCharacterCoordinator();
    if (!plan || !owner || !player || !IsAltProgressionOwnerCallback(player))
        return;
    if (owner->Status(plan->fence.key.guid)==W::ManagedCharacterCoordinator::State::Blocked)
    {
        if (!_managedReferenceBlockedReported)
        {
            _managedReferenceBlockedReported=true;
            player->SendSystemMessage("Reference change needs recovery. No gold was charged; do not repeat the request.");
        }
        return;
    }
    if (!owner->MatchesReferenceChangeDelivery(*plan)) return;
    // The coordinator's positive readback includes exact committed
    // preference and next fence. No live money/quest effect to apply.
    // This route has consumed its only retained preview, and all future
    // quotes must revalidate the owner and preference revision.
    if (!CanRequestManagedReferenceChoice() || _preparedManagedReferenceChange ||
        _managedReferencePreviewPending ||
        !CompleteManagedReferenceChange(*plan,CanRequestManagedReferenceChoice()))
        return;
    _submittedManagedReferenceChange.reset();
    player->SendSystemMessage(plan->requestedMode==0
        ? "Automatic reference preference saved. Eligibility must still be verified before any catch-up purchase."
        : "Reference unlinked. Your progression has not changed.");
}

void WorldSession::ProcessQueryCallbacks()
{
    ProcessQueryCallbacksInternal(false);
}

void WorldSession::ProcessQueryCallbacksInternal(bool fromWorldManager)
{
    // Direct callers must not bypass the retained full-save hold.
    // Managed save proofs use the coordinator, not these callback queues.
    if (HasManagedFullSaveGameplayHold()) return;
    // Direct module and map callbacks retain their existing behavior but
    // cannot inherit the world manager's context even if nested.
    Acore::CharacterWriteOrdering::OwnerCallbackContext::Scope scope(
        fromWorldManager ? this : nullptr, fromWorldManager ? GetPlayer() : nullptr,
        fromWorldManager ? _altOwnerAttachmentGeneration : 0);
    _queryProcessor.ProcessReadyCallbacks();
    _transactionCallbacks.ProcessReadyCallbacks();
    _queryHolderProcessor.ProcessReadyCallbacks();
    if (fromWorldManager)
    {
        PollManagedNativeAdmission();
        PollManagedChallengeRewardMail();
        PollManagedReferenceChoice();
        PollExclusiveReferenceChoice();
        PollControlledRelogOffer();
        PollManagedIpPurchase();
        PollControlledRelogSave();
    }
}

TransactionCallback& WorldSession::AddTransactionCallback(TransactionCallback&& callback)
{
    return _transactionCallbacks.AddCallback(std::move(callback));
}

SQLQueryHolderCallback& WorldSession::AddQueryHolderCallback(SQLQueryHolderCallback&& callback)
{
    return _queryHolderProcessor.AddCallback(std::move(callback));
}

void WorldSession::InitWarden(SessionKey const& k, std::string const& os)
{
    if (os == "Win")
    {
        _warden = std::make_unique<WardenWin>();
        _warden->Init(this, k);
    }
    else if (os == "OSX")
    {
        // Disabled as it is causing the client to crash
        // _warden = new WardenMac();
        // _warden->Init(this, k);
    }
}

Warden* WorldSession::GetWarden()
{
    return &(*_warden);
}

WorldSession::DosProtection::Policy WorldSession::DosProtection::EvaluateOpcode(WorldPacket const& p, time_t const time) const
{
    AntiDosOpcodePolicy const* policy = sWorldGlobals->GetAntiDosPolicyForOpcode(p.GetOpcode());
    if (!policy)
        return WorldSession::DosProtection::Policy::Process; // Return true if there is no policy for the opcode

    uint32 const maxPacketCounterAllowed = policy->MaxAllowedCount;
    if (!maxPacketCounterAllowed)
        return WorldSession::DosProtection::Policy::Process; // Return true if there no limit for the opcode

    // packetCounter is opcodes handled in the same world second, so MaxAllowedCount is per second
    PacketCounter& packetCounter = _PacketThrottlingMap[p.GetOpcode()];
    if (packetCounter.lastReceiveTime != time)
    {
        packetCounter.lastReceiveTime = time;
        packetCounter.amountCounter = 0;
    }

    // Check if player is flooding some packets
    if (++packetCounter.amountCounter <= maxPacketCounterAllowed)
        return WorldSession::DosProtection::Policy::Process;

    if (WorldSession::DosProtection::Policy(policy->Policy) != WorldSession::DosProtection::Policy::BlockingThrottle)
    {
        LOG_WARN("network", "AntiDOS: Account {}, IP: {}, Ping: {}, Character: {}, flooding packet (opc: {} (0x{:X}), count: {})",
            Session->GetAccountId(), Session->GetRemoteAddress(), Session->GetLatency(), Session->GetPlayerName(),
            opcodeTable[static_cast<OpcodeClient>(p.GetOpcode())]->Name, p.GetOpcode(), packetCounter.amountCounter);
    }

    switch (WorldSession::DosProtection::Policy(policy->Policy))
    {
        case WorldSession::DosProtection::Policy::Kick:
        {
            LOG_INFO("network", "AntiDOS: Player {} kicked!", Session->GetPlayerName());
            Session->KickPlayer();
            break;
        }
        case WorldSession::DosProtection::Policy::Ban:
        {
            uint32 bm = sWorld->getIntConfig(CONFIG_PACKET_SPOOF_BANMODE);
            uint32 duration = sWorld->getIntConfig(CONFIG_PACKET_SPOOF_BANDURATION); // in seconds
            std::string nameOrIp = "";
            switch (bm)
            {
                case 0: // Ban account
                    (void)AccountMgr::GetName(Session->GetAccountId(), nameOrIp);
                    sBan->BanAccount(nameOrIp, std::to_string(duration), "DOS (Packet Flooding/Spoofing", "Server: AutoDOS");
                    break;
                case 1: // Ban ip
                    nameOrIp = Session->GetRemoteAddress();
                    sBan->BanIP(nameOrIp, std::to_string(duration), "DOS (Packet Flooding/Spoofing", "Server: AutoDOS");
                    break;
            }

            LOG_INFO("network", "AntiDOS: Player automatically banned for {} seconds.", duration);
            break;
        }
        case WorldSession::DosProtection::Policy::DropPacket:
        {
            LOG_INFO("network", "AntiDOS: Opcode packet {} from player {} will be dropped.", p.GetOpcode(), Session->GetPlayerName());
            break;
        }
        default: // invalid policy
            break;
    }

    return WorldSession::DosProtection::Policy(policy->Policy);
}

WorldSession::DosProtection::DosProtection(WorldSession* s) :
    Session(s) { }

void WorldSession::ResetTimeSync()
{
    _timeSyncNextCounter = 0;
    _pendingTimeSyncRequests.clear();
}

void WorldSession::SendTimeSync()
{
    WorldPacket data(SMSG_TIME_SYNC_REQ, 4);
    data << uint32(_timeSyncNextCounter);
    SendPacket(&data);

    _pendingTimeSyncRequests[_timeSyncNextCounter] = getMSTime();

    // Schedule next sync in 10 sec (except for the 2 first packets, which are spaced by only 5s)
    _timeSyncTimer = _timeSyncNextCounter == 0 ? 5000 : 10000;
    _timeSyncNextCounter++;
}

class AccountInfoQueryHolderPerRealm : public CharacterDatabaseQueryHolder
{
public:
    enum
    {
        GLOBAL_ACCOUNT_DATA = 0,
        TUTORIALS,

        MAX_QUERIES
    };

    AccountInfoQueryHolderPerRealm() { SetSize(MAX_QUERIES); }

    bool Initialize(uint32 accountId)
    {
        bool ok = true;

        CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_ACCOUNT_DATA);
        stmt->SetData(0, accountId);
        ok = SetPreparedQuery(GLOBAL_ACCOUNT_DATA, stmt) && ok;

        stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_TUTORIALS);
        stmt->SetData(0, accountId);
        ok = SetPreparedQuery(TUTORIALS, stmt) && ok;

        return ok;
    }
};

void WorldSession::InitializeSession()
{
    uint32 cacheVersion = sWorld->getIntConfig(CONFIG_CLIENTCACHE_VERSION);
    sScriptMgr->OnBeforeFinalizePlayerWorldSession(cacheVersion);

    std::shared_ptr<AccountInfoQueryHolderPerRealm> realmHolder = std::make_shared<AccountInfoQueryHolderPerRealm>();
    if (!realmHolder->Initialize(GetAccountId()))
    {
        SendAuthResponse(AUTH_SYSTEM_ERROR, false);
        return;
    }

    AddQueryHolderCallback(CharacterDatabase.DelayQueryHolder(realmHolder)).AfterComplete([this, cacheVersion](SQLQueryHolderBase const& holder)
    {
        InitializeSessionCallback(static_cast<AccountInfoQueryHolderPerRealm const&>(holder), cacheVersion);
    });
}

void WorldSession::InitializeSessionCallback(CharacterDatabaseQueryHolder const& realmHolder, uint32 clientCacheVersion)
{
    LoadAccountData(realmHolder.GetPreparedResult(AccountInfoQueryHolderPerRealm::GLOBAL_ACCOUNT_DATA), GLOBAL_CACHE_MASK);
    LoadTutorialsData(realmHolder.GetPreparedResult(AccountInfoQueryHolderPerRealm::TUTORIALS));

    if (!sToCloud9Sidecar->ClusterModeEnabled())
    {
        if (!m_inQueue)
        {
            SendAuthResponse(AUTH_OK, true);
        }
        else
        {
            SendAuthWaitQueue(0);
        }
    }

    SetInQueue(false);
    ResetTimeOutTime(false);

    if (!sToCloud9Sidecar->ClusterModeEnabled())
    {
        SendAddonsInfo();
        SendClientCacheVersion(clientCacheVersion);
        SendTutorialsData();
    }
}

void WorldSession::HandleTC9PrepareForRedirect(WorldPacket& /*recvData*/)
{
    if (!sToCloud9Sidecar->ClusterModeEnabled())
        return;

    Player* player = this->GetPlayer();
    if (player == nullptr)
    {
        WorldPacket data(TC9_SMSG_READY_FOR_REDIRECT, 1);
        data << uint8(1); // 1 - Failed.
        SendPacket(&data);
        return;
    }

    LOG_DEBUG("network", "Starting saving, AccountId = {}", GetAccountId());

    CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
    player->SaveToDB(trans, false, true);
    AddTransactionCallback(CharacterDatabase.AsyncCommitTransaction(trans)).AfterComplete([this](bool success)
    {
        WorldPacket data(TC9_SMSG_READY_FOR_REDIRECT, 1);
        data << uint8(!success); // 0 - Success, 1 - Failed.
        SendPacket(&data);

        if (!success)
        {
            LOG_ERROR("network", "Failed to save player, AccountId = {}", GetAccountId());
            return;
        }

        LOG_DEBUG("network", "Saved, AccountId = {}", GetAccountId());

        Player* player = GetPlayer();
        if (!player)
            return;

        player->m_Events.AddEventAtOffset([this](){
            KickPlayer("HandlePrepareForRedirect client redirected");
        }, 100ms);
    });
}

void WorldSession::SetPacketLogging(bool state)
{
    if (m_Socket)
        m_Socket->SetPacketLogging(state);
}

std::unique_ptr<WorldPacket> WorldSession::NextQueuedPacket()
{
    // Direct packet consumers must respect the same ingress/hold
    // boundary. No packet is removed from a retained or abandoned stream.
    std::lock_guard<std::mutex> lock(_managedSaveIngressMutex);
    if (HasManagedFullSaveGameplayHold() || _managedSaveIngressClosed ||
        _managedSaveIngressRejected.load())
        return nullptr;

    WorldPacket* packet = nullptr;
    if (!_recvQueue.next(packet))
        return nullptr;

    return std::unique_ptr<WorldPacket>(packet);
}

void WorldSession::LoadPermissions()
{
    uint32 id = GetAccountId();
    uint8 secLevel = GetSecurity();

    LOG_DEBUG("rbac", "WorldSession::LoadPermissions [AccountId: {}, Name: {}, realmId: {}, secLevel: {}]",
        id, _accountName, realm.Id.Realm, secLevel);

    _RBACData = new rbac::RBACData(id, _accountName, realm.Id.Realm, secLevel);
    _RBACData->LoadFromDB();
}

QueryCallback WorldSession::LoadPermissionsAsync()
{
    uint32 id = GetAccountId();
    uint8 secLevel = GetSecurity();

    LOG_DEBUG("rbac", "WorldSession::LoadPermissions [AccountId: {}, Name: {}, realmId: {}, secLevel: {}]",
        id, _accountName, realm.Id.Realm, secLevel);

    _RBACData = new rbac::RBACData(id, _accountName, realm.Id.Realm, secLevel);
    return _RBACData->LoadFromDBAsync();
}

bool WorldSession::HasPermission(uint32 permission)
{
    if (!_RBACData)
        LoadPermissions();

    bool hasPermission = _RBACData->HasPermission(permission);
    LOG_DEBUG("rbac", "WorldSession::HasPermission [AccountId: {}, Name: {}, realmId: {}]",
                   _RBACData->GetId(), _RBACData->GetName(), realm.Id.Realm);

    return hasPermission;
}

void WorldSession::InvalidateRBACData()
{
    LOG_DEBUG("rbac", "WorldSession::InvalidateRBACData [AccountId: {}, Name: {}, realmId: {}]",
                   _RBACData->GetId(), _RBACData->GetName(), realm.Id.Realm);
    delete _RBACData;
    _RBACData = nullptr;
}

void WorldSession::InitRBACDataForTest()
{
    delete _RBACData;
    _RBACData = new rbac::RBACData(_accountId, _accountName, realm.Id.Realm, _security);
    _RBACData->LoadFromDBCallback(nullptr);
}
