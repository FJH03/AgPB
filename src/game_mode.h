/**
 * AgPB - 运行期玩法模式。目标引擎仍由 game_target.h 在编译期选择。
 */

#ifndef _INCLUDE_AGPB_GAME_MODE_H_
#define _INCLUDE_AGPB_GAME_MODE_H_

enum AgPBGameMode
{
	AgPB_MODE_NORMAL = 0,
	AgPB_MODE_ZM,
	AgPB_MODE_ZE,
};

enum class AgPBZRRole
{
	Unknown,
	Human,
	Zombie,
};

// Native Counter-Strike team numbers (cs_shareddefs.h).
#define AgPB_TEAM_SPECTATOR 1
#define AgPB_TEAM_T         2
#define AgPB_TEAM_CT        3

constexpr bool AgPB_IsInfectionMode( AgPBGameMode mode )
{
	return mode == AgPB_MODE_ZM || mode == AgPB_MODE_ZE;
}

constexpr bool AgPB_IsPlayingTeam( int team )
{
	return team == AgPB_TEAM_T || team == AgPB_TEAM_CT;
}

constexpr bool AgPB_TeamChangeResetsTasks( AgPBGameMode mode, int previous, int current )
{
	return previous != current &&
		( !AgPB_IsInfectionMode( mode ) || !AgPB_IsPlayingTeam( previous ) || !AgPB_IsPlayingTeam( current ) );
}

constexpr int AgPB_WaypointTeam( AgPBGameMode mode, int engineTeam, AgPBZRRole role )
{
	if ( !AgPB_IsInfectionMode( mode ) ) return engineTeam;
	if ( role == AgPBZRRole::Human ) return AgPB_TEAM_CT;
	if ( role == AgPBZRRole::Zombie ) return AgPB_TEAM_T;
	// A nonzero value other than T/CT allows only unrestricted waypoints.
	return AgPB_TEAM_SPECTATOR;
}

/** Returns the latest live ZR role for this server userid, or Unknown. */
AgPBZRRole AgPB_ZRRoleForUserId( int userId );
void AgPB_ZRRoundStart();
/** Requires a fresh ZR roster from this round before the first confirmed infection. */
bool AgPB_ZRIsBeforeFirstInfection();

/** 刷新当前地图与 ZR 状态，返回是否需要清空正在执行的任务。 */
bool AgPB_UpdateGameMode();
void AgPB_ResetGameMode();

AgPBGameMode AgPB_GameMode();
AgPBGameMode AgPB_MapInfectionMode();
const char *AgPB_RequestedGameMode();
bool AgPB_IsZRAvailable();

/** 模式名（给日志用）："normal" / "zm" / "ze"。 */
const char *AgPB_GameModeName( AgPBGameMode eMode );

#endif // _INCLUDE_AGPB_GAME_MODE_H_
