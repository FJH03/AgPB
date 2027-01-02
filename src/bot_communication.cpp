/*
 * Radio communication adapted from SyPB 4c364fb,
 * Project SyPB/SyPB_BOT/source/{interface,basecode,combat}.cpp.
 * Copyright (c) 2003-2023 HsK-Dev Blog.
 * Copyright (c) 2003-2009 Yet Another POD-Bot Development Team.
 * SyPB permission notice: tasks.cpp. AgPB adaptation: MITNC-1.0-only.
 * CS-EBOT 2333562 was compared for fake-client command transport.
 */
#include <tier1/strtools.h>
#include <tier1/utlvector.h>
#include <irecipientfilter.h>
#include <shareddefs.h>
#include <vstdlib/random.h>
#include "plugin.h"
#include "bot.h"
#include "game_mode.h"

extern IVEngineServer *engine;
extern IPlayerInfoManager *playerinfomanager;
extern CGlobalVars *gpGlobals;
extern bool AgPB_IsRoundFrozen();
extern bool AgPB_IsEnabled();

#if !defined( AGPB_GAME_CSGO )
bool g_AgPBNativeRadioAudienceReady = false;
#endif

namespace
{
ConVar agpb_radio( "agpb_radio", "1", FCVAR_GAMEDLL, "Enable ZE radio calls and team status reports." );

struct RadioCooldown
{
	float next = 0.0f;
	float repeat[static_cast<int>( AgPBRadio::InPosition ) + 1] = {};
};
RadioCooldown g_RadioCooldown[2]; // Human and zombie audiences.
int g_RadioIgnoredBy[256] = {};

IPlayerInfo *ClientInfo( edict_t *client )
{
	if ( client == NULL || client->IsFree() || playerinfomanager == NULL ) return NULL;
	IPlayerInfo *info = playerinfomanager->GetPlayerInfo( client );
	return info != NULL && info->IsConnected() && info->IsPlayer() &&
		!info->IsHLTV() && !info->IsReplay() ? info : NULL;
}

bool LivingPlayer( edict_t *client, IPlayerInfo *info )
{
	return info != NULL && AgPB_IsPlayingTeam( info->GetTeamIndex() ) && !info->IsObserver() &&
		AgPB_ReadNetVarInt( client, "m_lifeState", LIFE_DEAD ) == LIFE_ALIVE;
}

bool HasZRRole( edict_t *client, IPlayerInfo *info, AgPBZRRole role )
{
	return role != AgPBZRRole::Unknown && LivingPlayer( client, info ) &&
		AgPB_ZRRoleForUserId( info->GetUserID() ) == role;
}

edict_t *FindPlayer( int userId )
{
	if ( userId <= 0 || gpGlobals == NULL || engine == NULL || playerinfomanager == NULL ) return NULL;
	for ( int slot = 1; slot <= gpGlobals->maxClients; ++slot )
	{
		edict_t *client = engine->PEntityOfEntIndex( slot );
		IPlayerInfo *info = ClientInfo( client );
		if ( info != NULL && info->GetUserID() == userId ) return client;
	}
	return NULL;
}

#if !defined( AGPB_GAME_CSGO )
// The game chooses the speaker's audio for each radio alias.
const char *NativeRadioCommand( AgPBRadio call )
{
	switch ( call )
	{
		case AgPBRadio::FallBack: return "fallback";
		case AgPBRadio::ReportTeam: return "report";
		case AgPBRadio::EnemySpotted: return "enemyspot";
		case AgPBRadio::NeedBackup: return "needbackup";
		case AgPBRadio::SectorClear: return "sectorclear";
		case AgPBRadio::InPosition: return "inposition";
	}
	return NULL;
}

class CommunicationRecipients : public IRecipientFilter
{
public:
	bool IsReliable() const override { return true; }
	bool IsInitMessage() const override { return false; }
	int GetRecipientCount() const override { return slots.Count(); }
	int GetRecipientIndex( int i ) const override { return slots[i]; }
	CUtlVector<int> slots;
};

struct NativeRadioDispatch
{
	edict_t *speaker;
	IRecipientFilter *recipients;
	int radioText, sendAudio;
	bool iconPending;
};
NativeRadioDispatch *g_NativeRadioDispatch = NULL;
#endif
}

void AgPB_ToggleIgnoreRadio( edict_t *client )
{
	IPlayerInfo *info = ClientInfo( client );
	if ( info == NULL || info->IsFakeClient() || engine == NULL ) return;
	const int slot = engine->IndexOfEdict( client );
	if ( slot <= 0 || slot >= ARRAYSIZE( g_RadioIgnoredBy ) ) return;
	const int userId = info->GetUserID();
	g_RadioIgnoredBy[slot] = g_RadioIgnoredBy[slot] == userId ? 0 : userId;
}

#if !defined( AGPB_GAME_CSGO )
IRecipientFilter *AgPB_NativeRadioMessageFilter( int message )
{
	if ( g_NativeRadioDispatch == NULL || g_NativeRadioDispatch->recipients == NULL ) return NULL;
	if ( message == g_NativeRadioDispatch->radioText ) g_NativeRadioDispatch->radioText = -1;
	else if ( message == g_NativeRadioDispatch->sendAudio ) g_NativeRadioDispatch->sendAudio = -1;
	else return NULL;
	return g_NativeRadioDispatch->recipients;
}

IRecipientFilter *AgPB_NativeRadioIconFilter()
{
	if ( g_NativeRadioDispatch == NULL || !g_NativeRadioDispatch->iconPending ) return NULL;
	g_NativeRadioDispatch->iconPending = false;
	return g_NativeRadioDispatch->recipients;
}
#endif

void AgPB_ResetCommunications()
{
	for ( RadioCooldown &cooldown : g_RadioCooldown ) cooldown = {};
	V_memset( g_RadioIgnoredBy, 0, sizeof( g_RadioIgnoredBy ) );
}

void AgPB_OnCommunicationEvent( IGameEvent *event )
{
	if ( gpGlobals == NULL || !AgPB_IsEnabled() || !agpb_radio.GetBool() || AgPB_IsRoundFrozen() ||
	     V_strcmp( event->GetName(), "player_radio" ) != 0 ) return;
	const AgPBRadio call = static_cast<AgPBRadio>( event->GetInt( "slot" ) );
	if ( call != AgPBRadio::ReportTeam ) return;

	edict_t *issuer = FindPlayer( event->GetInt( "userid" ) );
#if !defined( AGPB_GAME_CSGO )
	if ( g_NativeRadioDispatch != NULL && g_NativeRadioDispatch->speaker == issuer ) return;
#endif
	if ( issuer == NULL ) return;
	CAgPBManager &bots = AgPB_Bots();
	for ( int i = 0; i < bots.Count(); ++i )
		if ( bots.Get( i )->QueueRadioOrder( call, issuer, gpGlobals->curtime ) ) break;
}

void CAgPB::SendRadio( AgPBRadio call, float now )
{
	if ( !AgPB_IsEnabled() || !agpb_radio.GetBool() || !m_bAutonomous || !IsAlive() ||
	     AgPB_IsRoundFrozen() || gpGlobals == NULL || now < m_flNextRadio ) return;
	const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
	if ( role == AgPBZRRole::Unknown ) return;
	RadioCooldown &cooldown = g_RadioCooldown[role == AgPBZRRole::Human ? 0 : 1];
	const int slot = static_cast<int>( call );
	if ( slot <= 0 || slot >= ARRAYSIZE( cooldown.repeat ) || now < cooldown.next || now < cooldown.repeat[slot] ) return;
	m_flNextRadio = now + 4.0f;
	cooldown.next = now + 2.0f;
	cooldown.repeat[slot] = now + 7.0f;

#if !defined( AGPB_GAME_CSGO )
	const char *command = NativeRadioCommand( call );
	if ( command == NULL || m_Ctx.pHelpers == NULL || g_NativeRadioDispatch != NULL ||
	     !g_AgPBNativeRadioAudienceReady || m_Ctx.pEngine == NULL ) return;
	CommunicationRecipients recipients;
	NativeRadioDispatch dispatch = { m_pEdict, &recipients,
		g_SMAPI->FindUserMessage( "RadioText", NULL ), g_SMAPI->FindUserMessage( "SendAudio", NULL ), true };
	if ( dispatch.radioText < 0 || dispatch.sendAudio < 0 ) return;
	for ( int i = 1; i <= gpGlobals->maxClients && i < ARRAYSIZE( g_RadioIgnoredBy ); ++i )
	{
		edict_t *client = m_Ctx.pEngine->PEntityOfEntIndex( i );
		IPlayerInfo *info = ClientInfo( client );
		if ( HasZRRole( client, info, role ) && !info->IsFakeClient() &&
		     g_RadioIgnoredBy[i] != info->GetUserID() ) recipients.slots.AddToTail( i );
	}
	if ( recipients.GetRecipientCount() == 0 ) return;
	// The public helper executes on the server, including for fake clients.
	g_NativeRadioDispatch = &dispatch;
	m_Ctx.pHelpers->ClientCommand( m_pEdict, command );
	g_NativeRadioDispatch = NULL;
#endif
}

bool CAgPB::QueueRadioOrder( AgPBRadio call, edict_t *issuer, float now )
{
	if ( call != AgPBRadio::ReportTeam || issuer == m_pEdict || !m_bAutonomous ||
	     !IsAlive() || now < m_flNextRadio ) return false;
	const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
	IPlayerInfo *source = ClientInfo( issuer );
	if ( !HasZRRole( issuer, source, role ) ) return false;
	const uintp handle = AgPB_RefEHandle( issuer );
	if ( !NetVar_HandleIsValid( handle ) ) return false;
	m_PendingRadio = { { role, handle, source->GetUserID() }, now + 2.0f };
	return true;
}

IPlayerInfo *CAgPB::RadioIssuerInfo( edict_t *issuer, const AgPBRadioIssuer &context ) const
{
	if ( !AgPB_IsEnabled() || !agpb_radio.GetBool() || !m_bAutonomous || !IsAlive() ||
	     AgPB_IsRoundFrozen() || ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) != 0 ) return NULL;
	IPlayerInfo *source = ClientInfo( issuer );
	if ( source == NULL || source->GetUserID() != context.userId ) return NULL;
	return HasZRRole( m_pEdict, m_pInfo, context.role ) && HasZRRole( issuer, source, context.role ) ? source : NULL;
}

AgPBRadio CAgPB::RadioStatus() const
{
	return NetVar_HandleIsValid( m_uCombatEnemy ) ? AgPBRadio::EnemySpotted :
		IsZEHoldingPosition() ? AgPBRadio::InPosition : AgPBRadio::SectorClear;
}

void CAgPB::UpdateCommunication( CGlobalVars *globals )
{
	const float now = globals->curtime;
	if ( m_RadioReply.issuer.userId != 0 )
	{
		const AgPBRadioIssuer &issuer = m_RadioReply.issuer;
		if ( RadioIssuerInfo( HandleToEdict( issuer.handle ), issuer ) == NULL )
			m_RadioReply = {};
		else if ( now >= m_RadioReply.readyAt )
		{
			m_RadioReply = {};
			SendRadio( RadioStatus(), now );
		}
	}

	if ( m_PendingRadio.issuer.userId == 0 ) return;
	const AgPBRadioOrder order = m_PendingRadio;
	m_PendingRadio = {};
	if ( now >= order.expiresAt ) return;
	IPlayerInfo *source = RadioIssuerInfo( HandleToEdict( order.issuer.handle ), order.issuer );
	if ( source == NULL ) return;
	if ( source->IsFakeClient() )
		SendRadio( RadioStatus(), now );
	else
		// Let the human's call finish before reporting back.
		m_RadioReply = { order.issuer, now + RandomFloat( 2.0f, 3.0f ) };
}
