// SPDX-License-Identifier: MITNC-1.0-only
#include <iservernetworkable.h>
#include <ihandleentity.h>
#include <engine/ICollideable.h>
#include "plugin.h"
#include "bot.h"
#include "obstacle.h"
#include "game_mode.h"

IPlayerInfo *CAgPB::PlayerAvoidanceAlly( edict_t *other, int expectedUserId ) const
{
	if ( other == NULL || other->IsFree() || m_pInfo == NULL || m_Ctx.pPlayerInfoManager == NULL ||
	     m_Ctx.pTrace == NULL ) return NULL;

	IPlayerInfo *info = ZEPlayer( other, AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ), expectedUserId );
	if ( info == NULL ) return NULL;

	IServerNetworkable *network = other->GetNetworkable();
	IHandleEntity *handle = network != NULL ? network->GetEntityHandle() : NULL;
	return handle != NULL && AgPB_BlocksWalkHull( m_Ctx.pTrace->GetCollideable( handle ) ) ? info : NULL;
}
