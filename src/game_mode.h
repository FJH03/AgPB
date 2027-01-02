/**
 * AgPB - Zombie Escape 游戏规则与队伍。
 */

#ifndef _INCLUDE_AGPB_GAME_MODE_H_
#define _INCLUDE_AGPB_GAME_MODE_H_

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

constexpr bool AgPB_IsPlayingTeam( int team )
{
	return team == AgPB_TEAM_T || team == AgPB_TEAM_CT;
}

constexpr bool AgPB_TeamChangeResetsTasks( int previous, int current )
{
	// ZE handles infection during a crossing without abandoning the ride.
	return previous != current && ( !AgPB_IsPlayingTeam( previous ) || !AgPB_IsPlayingTeam( current ) );
}

constexpr int AgPB_WaypointTeam( AgPBZRRole role )
{
	if ( role == AgPBZRRole::Human ) return AgPB_TEAM_CT;
	if ( role == AgPBZRRole::Zombie ) return AgPB_TEAM_T;
	return AgPB_TEAM_SPECTATOR;
}

// Only the ZR bridge identifies players, independently of their engine team.
AgPBZRRole AgPB_ZRRoleForUserId( int userId );
bool AgPB_IsZRAvailable();
void AgPB_ZRRoundStart();
bool AgPB_ZRIsBeforeFirstInfection();

// A change in bridge availability resets active tasks. The mode stays ZE.
bool AgPB_UpdateGameMode();
void AgPB_ResetGameMode();

#endif // _INCLUDE_AGPB_GAME_MODE_H_
