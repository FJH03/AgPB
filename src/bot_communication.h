#ifndef _INCLUDE_AGPB_BOT_COMMUNICATION_H_
#define _INCLUDE_AGPB_BOT_COMMUNICATION_H_

#include <cstdint>
#include "game_mode.h"

class IGameEvent;
class IRecipientFilter;
struct edict_t;

// Source player_radio event slots used by ZE.
enum class AgPBRadio
{
	FallBack = 10,
	ReportTeam = 14,
	EnemySpotted = 17,
	NeedBackup = 18,
	SectorClear = 19,
	InPosition = 20,
};

struct AgPBRadioIssuer
{
	AgPBZRRole role = AgPBZRRole::Unknown;
	std::uintptr_t handle = 0;
	int userId = 0;
};

struct AgPBRadioOrder
{
	AgPBRadioIssuer issuer;
	float expiresAt = 0.0f;
};

struct AgPBRadioReply
{
	AgPBRadioIssuer issuer;
	float readyAt = 0.0f;
};

void AgPB_OnCommunicationEvent( IGameEvent *event );
void AgPB_ToggleIgnoreRadio( edict_t *client );
void AgPB_ResetCommunications();

#if !defined( AGPB_GAME_CSGO )
extern bool g_AgPBNativeRadioAudienceReady;
IRecipientFilter *AgPB_NativeRadioMessageFilter( int message );
IRecipientFilter *AgPB_NativeRadioIconFilter();
#endif

#endif
