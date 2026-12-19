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

#include "ObjectMgr.h"
#include "Player.h"
#include "StringConvert.h"
#include "Tokenize.h"

void PlayerTaxi::InitTaxiNodesForLevel(uint32 race, uint32 chrClass, uint8 level)
{
    // class specific initial known nodes
    switch (chrClass)
    {
        case CLASS_DEATH_KNIGHT:
        {
            for (uint8 i = 0; i < TaxiMaskSize; ++i)
                m_taximask[i] |= sOldContinentsNodesMask[i];
            break;
        }
    }

    // race specific initial known nodes: capital and taxi hub masks
    switch (race)
    {
        case RACE_HUMAN:
            SetTaximaskNode(2);
            break;     // Human
        case RACE_ORC:
            SetTaximaskNode(23);
            break;     // Orc
        case RACE_DWARF:
            SetTaximaskNode(6);
            break;     // Dwarf
        case RACE_NIGHTELF:
            SetTaximaskNode(26);
            SetTaximaskNode(27);
            break;     // Night Elf
        case RACE_UNDEAD_PLAYER:
            SetTaximaskNode(11);
            break;// Undead
        case RACE_TAUREN:
            SetTaximaskNode(22);
            break;     // Tauren
        case RACE_GNOME:
            SetTaximaskNode(6);
            break;     // Gnome
        case RACE_TROLL:
            SetTaximaskNode(23);
            break;     // Troll
        case RACE_BLOODELF:
            SetTaximaskNode(82);
            break;     // Blood Elf
        case RACE_DRAENEI:
            SetTaximaskNode(94);
            break;     // Draenei
    }

    // new continent starting masks (It will be accessible only at new map)
    switch (Player::TeamIdForRace(race))
    {
        case TEAM_ALLIANCE:
            SetTaximaskNode(100);
            break;
        case TEAM_HORDE:
            SetTaximaskNode(99);
            break;
        default:
            break;
    }
    // level dependent taxi hubs
    if (level >= 68)
        SetTaximaskNode(213);                               //Shattered Sun Staging Area
}

bool PlayerTaxi::LoadTaxiMask(std::string_view data)
{
    bool warn = false;
    std::vector<std::string_view> tokens = Acore::Tokenize(data, ' ', false);

    for (uint8 index = 0; (index < TaxiMaskSize) && (index < tokens.size()); ++index)
    {
        if (Optional<uint32> mask = Acore::StringTo<uint32>(tokens[index]))
        {
            // load and set bits only for existing taxi nodes
            m_taximask[index] = sTaxiNodesMask[index] & *mask;

            if (m_taximask[index] != *mask)
            {
                warn = true;
            }
        }
        else
        {
            m_taximask[index] = 0;
            warn = true;
        }
    }

    return !warn;
}

void PlayerTaxi::AppendTaximaskTo(ByteBuffer& data, bool all)
{
    if (all)
    {
        for (uint8 i = 0; i < TaxiMaskSize; i++)
            data << uint32(sTaxiNodesMask[i]);              // all existed nodes
    }
    else
    {
        for (uint8 i = 0; i < TaxiMaskSize; i++)
            data << uint32(m_taximask[i]);                  // known nodes
    }
}

bool PlayerTaxi::SetQuotedFares(std::vector<uint32> const& fares, bool prepaid)
{
    if (m_TaxiDestinations.size() < 2 || fares.size() != m_TaxiDestinations.size() - 1)
        return false;
    uint64 total = 0;
    for (uint32 fare : fares)
    {
        total += fare;
        if (total > MAX_MONEY_AMOUNT)
            return false;
    }
    m_quotedFares.assign(fares.begin(), fares.end());
    m_prepaidFares = prepaid;
    return true;
}

bool PlayerTaxi::LoadTaxiDestinationsFromString(std::string const& values, TeamId teamId)
{
    ClearTaxiDestinations();

    std::vector<std::string_view> tokens = Acore::Tokenize(values, ' ', false);
    if (tokens.empty())
        return false;

    bool const prepaid = tokens.front() == "naxx-fare-v2-paid";
    if (tokens.front() == "naxx-fare-v1" || prepaid)
    {
        // Format: marker, faction, node count, nodes, remaining leg fares.
        // v1: current leg paid; v2: entire remaining route already paid.
        if (tokens.size() < 6)
            return false;
        auto const faction = Acore::StringTo<uint32>(tokens[1]);
        auto const count = Acore::StringTo<uint32>(tokens[2]);
        if (!faction || !count || *count < 2 || (tokens.size() - 2) % 2 ||
            *count != (tokens.size() - 2) / 2)
            return false;
        m_flightMasterFactionId = *faction;
        for (std::size_t i = 0; i < *count; ++i)
        {
            auto const node = Acore::StringTo<uint32>(tokens[3 + i]);
            if (!node || !*node)
                return false;
            AddTaxiDestination(*node);
        }
        std::vector<uint32> fares;
        for (std::size_t i = 3 + *count; i < tokens.size(); ++i)
        {
            auto const fare = Acore::StringTo<uint32>(tokens[i]);
            if (!fare)
                return false;
            fares.push_back(*fare);
        }
        if (!SetQuotedFares(fares, prepaid))
            return false;
    }
    else
    {
        // Legacy faction-plus-node list remains unchanged.
        auto const faction = Acore::StringTo<uint32>(tokens.front());
        if (!faction)
            return false;
        m_flightMasterFactionId = *faction;
        for (std::size_t i = 1; i < tokens.size(); ++i)
        {
            auto const node = Acore::StringTo<uint32>(tokens[i]);
            if (!node)
                return false;
            AddTaxiDestination(*node);
        }
    }

    if (m_TaxiDestinations.empty())
    {
        return true;
    }

    // Check integrity
    if (m_TaxiDestinations.size() < 2)
    {
        return false;
    }

    for (std::size_t i = 1; i < m_TaxiDestinations.size(); ++i)
    {
        uint32 cost;
        uint32 path;
        sObjectMgr->GetTaxiPath(m_TaxiDestinations[i - 1], m_TaxiDestinations[i], path, cost);
        if (!path)
        {
            return false;
        }
    }

    // can't load taxi path without mount set (quest taxi path?)
    if (!sObjectMgr->GetTaxiMountDisplayId(GetTaxiSource(), teamId, true))
    {
        return false;
    }

    return true;
}

std::string PlayerTaxi::SaveTaxiDestinationsToString()
{
    if (m_TaxiDestinations.empty())
    {
        return "";
    }

    ASSERT(m_TaxiDestinations.size() >= 2);

    std::ostringstream ss;
    if (!m_quotedFares.empty())
    {
        ASSERT(m_quotedFares.size() + 1 == m_TaxiDestinations.size());
        ss << (m_prepaidFares ? "naxx-fare-v2-paid " : "naxx-fare-v1 ") << m_flightMasterFactionId << ' ' << m_TaxiDestinations.size() << ' ';
        for (uint32 node : m_TaxiDestinations)
            ss << node << ' ';
        for (uint32 fare : m_quotedFares)
            ss << fare << ' ';
        return ss.str();
    }

    ss << m_flightMasterFactionId << ' ';

    for (std::size_t i = 0; i < m_TaxiDestinations.size(); ++i)
    {
        ss << m_TaxiDestinations[i] << ' ';
    }

    return ss.str();
}

uint32 PlayerTaxi::GetCurrentTaxiPath() const
{
    if (m_TaxiDestinations.size() < 2)
    {
        return 0;
    }

    uint32 path;
    uint32 cost;

    sObjectMgr->GetTaxiPath(m_TaxiDestinations[0], m_TaxiDestinations[1], path, cost);

    return path;
}

std::ostringstream& operator<< (std::ostringstream& ss, PlayerTaxi const& taxi)
{
    for (uint8 i = 0; i < TaxiMaskSize; ++i)
        ss << taxi.m_taximask[i] << ' ';
    return ss;
}

FactionTemplateEntry const* PlayerTaxi::GetFlightMasterFactionTemplate() const
{
    return sFactionTemplateStore.LookupEntry(m_flightMasterFactionId);
}
