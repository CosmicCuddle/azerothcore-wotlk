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

#include "GroupReference.h"
#include "Group.h"
#include "GroupReferenceSnapshot.h"
#include "Player.h"

namespace
{
    GroupReferenceSnapshot& ConnectedMembership()
    {
        // One process-lifetime index, including late reference destruction.
        // Never dereferences a retained native reference or group identity.
        static auto* const index = new GroupReferenceSnapshot;
        return *index;
    }
}

void GroupReference::targetObjectBuildLink()
{
    // called from link()
    getTarget()->LinkMember(this);
    ConnectedMembership().Publish(this, getTarget(), GetSource()->GetGUID().GetRawValue());
}

void GroupReference::targetObjectDestroyLink()
{
    // called from unlink(), including already-unlinked references
    ConnectedMembership().Withdraw(this);
}

void GroupReference::sourceObjectDestroyLink()
{
    // called from invalidate() while the target identity is still valid
    ConnectedMembership().Withdraw(this);
}

std::optional<std::vector<std::uint64_t>> GroupReference::SnapshotConnectedMemberGuids() const
{
    return ConnectedMembership().Capture(this);
}
