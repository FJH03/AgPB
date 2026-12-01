/**
 * AgPB - bot 生命周期、队伍切换与底层命令注入。
 */

#include <cstdio>
#include <tier1/KeyValues.h>
#include <tier1/strtools.h>

#include <filesystem.h>
#include <iclient.h>
#include <iserver.h>
#include <iserverunknown.h>
#include <ihandleentity.h>
#include <in_buttons.h>
#include <const.h>
#include <mathlib/mathlib.h>
#include <gametrace.h>
#include <engine/ICollideable.h>
#include <toolframework/itoolentity.h>

#include <ISmmPlugin.h>

#include "plugin.h"
#include "bot.h"
#include "waypoint.h"
#include "obstacle.h"
#include "objectives.h"
#include "route_control.h"
#include "movement_control.h"
#include "transport.h"
#include "game_mode.h"

#include <vstdlib/random.h>

extern ConVar agpb_weapons_debug;

extern IFileSystem *filesystem;
extern IServerGameClients *gameclients;
extern CGlobalVars *gpGlobals;
extern bool AgPB_IsRoundFrozen();

// 蹲守时长（秒，随机区间）；EBot/SyPB 是 35~60 秒，这里默认短一点方便测试
ConVar agpb_camp_min( "agpb_camp_min", "8", FCVAR_GAMEDLL,
                      "Min seconds a bot camps at a CAMP waypoint." );
ConVar agpb_camp_max( "agpb_camp_max", "20", FCVAR_GAMEDLL,
                      "Max seconds a bot camps at a CAMP waypoint." );

static ConVar agpb_obstacle_debug( "agpb_obstacle_debug", "0", FCVAR_GAMEDLL,
                                  "Log path obstacle changes using Source ZBot-style volume probes." );
static ConVar agpb_nametag( "agpb_nametag", "1", FCVAR_GAMEDLL,
	"Show the difficulty as the clan tag of newly created bots." );

// ---------------------------------------------------------------------------
// 最小导航的参数
// ---------------------------------------------------------------------------

// USP 跑速上限（实测：forwardmove=400 时 m_vecVelocity[1] 顶到 250，见 PROGRESS.md 问题 6）
#define AgPB_WALK_SPEED      250.0f

// Route progress must reduce the current hop distance, not just move vertically.
#define AgPB_STUCK_WINDOW    2.0f
#define AgPB_STUCK_MOVE      24.0f
#define AgPB_STUCK_RECOVERY  2.0f

// 找起点时允许的最大吸附距离
#define AgPB_ROUTE_PICK      512.0f
static constexpr float AgPB_ROUTE_ENTRY_TOLERANCE = AgPBTerminal::AnchorTolerance;
// WaterMove sinks with zero input. A wish of 0.1 suppresses that drift but
// is below the engine's acceleration threshold after its 0.8 speed scale.
static constexpr float AgPB_SWIM_NEUTRAL = 0.1f;
static constexpr float AgPB_BREAK_PROGRESS_TIMEOUT = 10.0f;
static constexpr float AgPB_ZE_BRUSH_TIMEOUT = 45.0f;

// 随机漫游（agpb_bot_roam）：优先挑直线距离 ≥ 300 的点；挑不到可达点就 1 秒后再试
#define AgPB_ROAM_MIN_DIST   300.0f
#define AgPB_ROAM_RETRY      1.0f
#define AgPB_ROAM_TRIES      16
// 漫游选点避开别的 bot（站着的 / 正走向的），太挤就换一个点
#define AgPB_ROAM_SPREAD     400.0f

/**
 * 在"服务端本地"执行一条客户端命令。
 *
 * 绝对不要用 IVEngineServer::ClientCommand()：它的实现是 stuffcmd
 * （engine/vengineserver_impl.cpp:1006），通过 NET_StringCmd + SendNetMsg
 * 把命令发给客户端控制台，假客户端没有 netchannel，命令会石沉大海。
 *
 * IServerPluginHelpers::ClientCommand 走的是
 *   CServerPlugin::ClientCommand -> CBaseClient::ExecuteStringCommand
 * 完全在服务端本地执行，假客户端也有效。
 */
static void RunClientCommand( IServerPluginHelpers *pHelpers, edict_t *pEdict, const char *pszCmd )
{
	if ( pHelpers == NULL || pEdict == NULL || pszCmd == NULL )
		return;

	pHelpers->ClientCommand( pEdict, pszCmd );
}

CAgPB::CAgPB()
{
	m_Name[0] = '\0';
	m_pEdict = NULL;
	m_pController = NULL;
	m_pInfo = NULL;
	m_iIndex = 0;
	m_iTeam = 0;
	m_iCommandNumber = 0;
	m_uSubmittedAttackCommands = 0;
	m_iLastSubmittedAttackTick = -1;
	m_iObservedTeam = 0;
	m_uTaskResetCount = 0;
	m_pszTaskResetReason = "created";
	m_bClassRequested = false;
	m_flNextJoinAttempt = 0.0f;
	m_flJoinDeadline = -1.0f;
	m_vVelOverride = Vector( 0.0f, 0.0f, 0.0f );
	m_bHasVelOverride = false;
	m_iRouteIndex = 0;
	m_iGoalWaypoint = -1;
	m_flRouteProgressDistance = -1.0f;
	m_flStuckCheckTime = 0.0f;
	m_flStuckRecoveryUntil = 0.0f;
	m_bRouteArrived = false;
	m_flRouteSettleSince = -1.0f;
	m_bRouteLegAirborne = false;
	m_flNextObstacleCheck = 0.0f;
	m_uLastObstacleHandle = (uintp)INVALID_EHANDLE_INDEX;
	m_bLastObstacleFound = false;
	m_uBreakTaskToken = 0;
	m_bCombatEnabled = true;
	InitializeCombatSkill();
	m_uCombatAttackCommands = m_uCombatConfirmedShots = 0;
	ClearCombat( "created" );
	m_bAutonomous = true;
	m_bWasAlive = false;
	m_uObservedTaskToken = m_uRouteTaskToken = 0;
	m_flNextTaskPlan = m_flTaskActionStarted = m_flNextTaskUse = 0.0f;
	m_uLastTaskUseHandle = m_uDeclinedObjectiveHandle = (uintp)INVALID_EHANDLE_INDEX;
	m_flObjectiveRetryAfter = 0.0f;
	ResetBombEscape();
	ClearBreakable();
	m_bRoam = false;
	m_flNextRoamTime = 0.0f;
	m_iLastRoamGoal = -1;

}

bool CAgPB::Create( const BotEngineContext &ctx,
						const char *name,
						int team,
						char *error,
						size_t maxlen,
						const AgPBBotAddOptions &options )
{
	if ( !ctx.IsReady() )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "IBotManager / IVEngineServer / IPlayerInfoManager unavailable" );
		return false;
	}

	if ( ( options.skill != -1 && ( options.skill < 1 || options.skill > 100 ) ) ||
	     options.personality < -1 || options.personality > 2 ||
	     options.appearance < 0 || options.appearance > AgPB_TEAM_APPEARANCE_COUNT )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "Invalid bot skill, personality, or appearance" );
		return false;
	}
	if ( options.appearance != 0 &&
	     ( ctx.pHelpers == NULL || ( team != AgPB_TEAM_T && team != AgPB_TEAM_CT ) ) )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "A specified appearance requires a playing team and client commands" );
		return false;
	}

	// server.dll 的实现（CPluginBotManager::CreateBot）会：
	//   1. engine->CreateFakeClient(name)
	//   2. 打上 FL_CLIENT | FL_FAKECLIENT
	//   3. ChangeTeam(TEAM_UNASSIGNED) + RemoveAllItems(true) + Spawn()
	// 全程不创建 CCSBot，因此引擎自带的 bot AI 不会介入。
	edict_t *pEdict = ctx.pBotManager->CreateBot( name );
	if ( pEdict == NULL )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "CreateBot() failed: no free client slot" );
		return false;
	}

	m_Ctx = ctx;
	m_pEdict = pEdict;
	m_iIndex = ctx.pEngine->IndexOfEdict( pEdict );

	Q_strncpy( m_Name, name, sizeof( m_Name ) - 1 );
	m_Name[sizeof( m_Name ) - 1] = '\0';

	m_pController = ctx.pBotManager->GetBotController( pEdict );
	if ( m_pController == NULL )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "GetBotController() returned NULL (fake client not recognised as a bot?)" );
		Destroy();
		return false;
	}

	m_pInfo = ctx.pPlayerInfoManager->GetPlayerInfo( pEdict );
	if ( m_pInfo == NULL )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "GetPlayerInfo() returned NULL for the fake client" );
		Destroy();
		return false;
	}

	if ( options.skill != -1 )
		InitializeCombatSkill( options.skill );
	if ( options.personality != -1 )
	{
		AgPB_LocalInitializePersonality( m_Autonomy,
			static_cast<AgPBLocalPersonality>( options.personality ),
			static_cast<std::uint32_t>( RandomInt( 1, 0x7fffffff ) ) );
	}
	// ZBot rolls one silencer preference per profile, shared by USP and M4A1.
	m_bPrefersSilencer = RandomInt( 1, 10 ) >= 4;

	// 非法队伍值等于"不主动入队"，交给 SetTeam 校验。
	m_iTeam = 0;
	SetTeam( team );
	m_iAppearance = options.appearance;

	// Publish the final difficulty before the bot's first team join.
	m_bShowDifficultyTag = agpb_nametag.GetBool();
	UpdateDifficultyClanTag();

	return true;
}

void CAgPB::UpdateDifficultyClanTag()
{
	static const char *const tags[] = { "[Easy]", "[Normal]", "[Hard]", "[Expert]", "[Godlike]" };
	if ( !m_bShowDifficultyTag || gameclients == NULL )
		return;

	KeyValues::AutoDelete command( new KeyValues( "ClanTagChanged", "tag", tags[Difficulty()] ) );
	gameclients->ClientCommandKeyValues( m_pEdict, command );
}

void CAgPB::Destroy()
{
	ResetTaskSystem( "destroy" );
	if ( m_Ctx.pEngine != NULL && m_pEdict != NULL )
	{
		// Kick the fake client so the engine recycles the slot.
		// IVEngineServer::ServerCommand() 不是变参函数，必须先格式化。
		char szCmd[64];
		Q_snprintf( szCmd, (int)sizeof( szCmd ), "kickid %d\n", m_Ctx.pEngine->GetPlayerUserId( m_pEdict ) );
		m_Ctx.pEngine->ServerCommand( szCmd );
	}

	m_pEdict = NULL;
	m_pController = NULL;
	m_pInfo = NULL;
}

bool CAgPB::SetTeam( int team )
{
	switch ( team )
	{
		case AgPB_TEAM_SPECTATOR:
		case AgPB_TEAM_T:
		case AgPB_TEAM_CT:
			break;

		default:
			return false;
	}

	if ( m_iTeam != team )
		m_iAppearance = 0;
	m_iTeam = team;
	ResetTaskSystem( "team-request" );
	m_bRoam = false;

	// 重新开始一轮切换流程。
	m_bClassRequested = false;
	m_flJoinDeadline = -1.0f;
	m_flNextJoinAttempt = 0.0f;

	return true;
}

void CAgPB::TryJoinTeam( float flCurTime )
{
	if ( m_pInfo == NULL || m_iTeam <= 0 )
		return;

	const int iCurTeam = m_pInfo->GetTeamIndex();
	const AgPBGameMode mode = AgPB_GameMode();
	// Once initial team/class selection is complete, ZR owns infection team changes.
	// An explicit AgPB team request clears m_bClassRequested before retrying.
	if ( m_bClassRequested && AgPB_IsPlayingTeam( iCurTeam ) && AgPB_IsInfectionMode( mode ) )
		return;

	if ( iCurTeam == m_iTeam )
	{
		// 已经在目标队伍。
		// T / CT 还需要补一次"选模型"：CCSPlayer::ChangeTeam() 的
		// active-player 分支只把玩家停在 STATE_PICKINGCLASS，而
		// CCSGameRules::FPlayerCanRespawn() 要求
		// GetClass() != CS_CLASS_NONE，不发这一步不会出生。
		// 观察者不需要。
		if ( ( m_iTeam == AgPB_TEAM_T || m_iTeam == AgPB_TEAM_CT ) && !m_bClassRequested )
		{
			m_bClassRequested = true;
			// [game-diff] The native class list places CT immediately after all T appearances.
			const int classId = m_iAppearance > 0 && m_iTeam == AgPB_TEAM_CT
				? m_iAppearance + AgPB_TEAM_APPEARANCE_COUNT : m_iAppearance;
			char command[32];
			Q_snprintf( command, (int)sizeof( command ), "joinclass %d", classId );
			RunClientCommand( m_Ctx.pHelpers, m_pEdict, command );
		}

		return;
	}

	if ( m_flJoinDeadline < 0.0f )
		m_flJoinDeadline = flCurTime + 15.0f;

	if ( flCurTime >= m_flJoinDeadline || flCurTime < m_flNextJoinAttempt )
		return;

	// 首选：直通 CCSPlayer::ChangeTeam()，不经命令通道，没有限流。
	m_pInfo->ChangeTeam( m_iTeam );

	// 兜底：若该队伍编号没有对应的 CTeam 对象，
	// CCSPlayer::ChangeTeam() 会打印 "invalid team index" 并直接返回。
	// 这种情况改走客户端命令通道（HandleCommand_JoinTeam 的检查更宽松）。
	if ( m_pInfo->GetTeamIndex() != m_iTeam )
	{
		if ( m_iTeam == AgPB_TEAM_SPECTATOR )
		{
			RunClientCommand( m_Ctx.pHelpers, m_pEdict, "spectate" );
		}
		else
		{
			char szCmd[32];
			Q_snprintf( szCmd, (int)sizeof( szCmd ), "jointeam %d", m_iTeam );
			RunClientCommand( m_Ctx.pHelpers, m_pEdict, szCmd );
		}
	}

	m_flNextJoinAttempt = flCurTime + 0.5f;
}

void CAgPB::Think( CGlobalVars *pGlobals )
{
	if ( !IsValid() || pGlobals == NULL )
		return;

	// Observe joining and spectating before our requested-team retry. ZR owns
	// faction transitions between active teams, including aboard a carrier.
	const AgPBGameMode mode = AgPB_GameMode();
	const int previousTeam = m_pInfo != NULL ? m_pInfo->GetTeamIndex() : 0;
	if ( AgPB_TeamChangeResetsTasks( mode, m_iObservedTeam, previousTeam ) ) ResetTaskSystem( "team-change" );
	TryJoinTeam( pGlobals->curtime );
	m_iObservedTeam = m_pInfo != NULL ? m_pInfo->GetTeamIndex() : 0;
	if ( AgPB_TeamChangeResetsTasks( mode, previousTeam, m_iObservedTeam ) ) ResetTaskSystem( "team-change" );

	// 即使 bot 处于死亡/未出生状态，也必须每 tick 调用一次
	// RunPlayerMove()：武器逻辑、动画与 PostThink 都挂在
	// CPlayerMove::RunCommand 的调用链上。
	//
	// Navigation and obstacle firing fill the same public command chain.
	CBotCmd cmd;
	cmd.Reset();
	// Releasing movement/attack must not snap an idle bot back to world yaw 0.
	cmd.viewangles.x = GetNetVarFloat( "m_angEyeAngles[0]", 0.0f );
	cmd.viewangles.y = GetNetVarFloat( "m_angEyeAngles[1]", 0.0f );
	const bool alive = IsAlive();
	UpdateCommunication( pGlobals );
	if ( !alive )
	{
		if ( m_bWasAlive ) ResetTaskSystem( "dead" );
		m_bWasAlive = false;
	}
	else
	{
		if ( !m_bWasAlive || m_uKnifeSpawnRound != AgPB_PurchaseRound().epoch )
			BeginKnifeSpawn( pGlobals->curtime );
		if ( !m_bWasAlive && AgPB_IsInfectionMode( mode ) ) m_Purchases = AgPBPurchaseState();
		m_bWasAlive = true;
		if ( m_bAutonomous && mode == AgPB_MODE_NORMAL ) UpdateAutonomyEmotions( pGlobals->curtime );
		UpdatePurchases( pGlobals );
		const bool frozen = AgPB_IsRoundFrozen() || ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) != 0;
		if ( m_Transport.waypoint >= 0 && m_Transport.deadline > 0.0f && frozen )
			m_Transport.deadline += pGlobals->interval_per_tick;
		if ( m_Ladder.Active() && frozen )
		{
			// UpdateTasks returns before UpdateRoute during freeze. Preserve the
			// authored dismount owner while suspending its movement deadlines.
			m_Ladder.started = m_Ladder.progressAt = pGlobals->curtime;
			m_Ladder.bestDistance = -1.0f;
		}
		UpdateAgentIntent( pGlobals );
		Vector blockedWish( 0, 0, 0 );
		const bool hadRoute = HasRoute();
		const bool throwingGrenade = UpdateGrenadeThrow( pGlobals, cmd );
		if ( throwingGrenade )
		{
			PauseCombatOwner( pGlobals );
			ResetPropAvoidance();
		}
		else if ( m_bAutonomous && AgPB_IsInfectionMode( mode ) )
		{
			m_vBlockedRouteWish.Init();
			UpdateZombieMode( pGlobals, cmd );
			UpdateIdleWeaponZoom( pGlobals, cmd );
			blockedWish = m_vBlockedRouteWish;
		}
		else if ( m_Ladder.Active() || !UpdateCombat( pGlobals, cmd, blockedWish ) )
		{
			m_vBlockedRouteWish.Init();
			UpdateTasks( pGlobals, cmd );
			blockedWish = m_vBlockedRouteWish;
			if ( HasRoute() && !m_Ladder.Active() && m_Tasks.Current().id != AgPBTaskId::SeekCover )
				UpdateWeaponSelection( pGlobals, cmd, NULL, 0.0f, true );
			UpdateIdleWeaponZoom( pGlobals, cmd );
		}
		else ResetPropAvoidance();
		// Combat may own the aim and attack without replacing carrier movement.
		if ( !DrivesTransportCommand( pGlobals->tickcount ) && !frozen &&
		     m_uRouteTaskToken == m_Tasks.Current().token && m_uBreakTaskToken == 0 )
			UpdateTransportRoute( pGlobals, cmd );
		// Task posture survives every command owner, including the released
		// target-loss frame, weapon selection and a route already cleared at camp.
		ApplyTaskPosture( cmd );
		if ( throwingGrenade || DrivesTransportCommand( pGlobals->tickcount ) || m_Ladder.Active() ||
		     RecoverLadderAttachment( cmd, hadRoute, pGlobals->curtime ) )
			ResetPlayerAvoidance();
		else UpdatePlayerAvoidance( pGlobals, cmd, blockedWish );

		const AgPBTaskId idleTask = m_Tasks.Current().id;
		if ( ( idleTask == AgPBTaskId::Normal || idleTask == AgPBTaskId::Pause ) &&
		     !HasRoute() && !m_Ladder.Active() && !throwingGrenade && !m_bHasVelOverride &&
		     cmd.buttons == 0 && cmd.weaponselect == 0 &&
		     cmd.forwardmove == 0.0f && cmd.sidemove == 0.0f && cmd.upmove == 0.0f &&
		     !AgPB_IsRoundFrozen() && ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) == 0 &&
		     GetNetVarInt( "movetype" ) == MOVETYPE_WALK )
		{
			const int water = GetNetVarInt( "m_nWaterLevel" );
			if ( water >= 2 )
				cmd.upmove = water >= 3 ? 60.0f : AgPB_SWIM_NEUTRAL;
		}
	}

	// 【弹道跳/调试】把本 tick 的速度覆盖值写进引擎（真成员地址），
	// 时序：这里 -> RunPlayerMove -> 引擎的 GroundMove/AirMove 在这个速度上继续算
	// （摩擦、重力，以及 CheckJumpButton 里那个 `+=` 冲量都会叠加在它之上）。
	if ( m_bHasVelOverride )
	{
		SetNetVarVector( "m_vecVelocity", m_vVelOverride );
		m_bHasVelOverride = false;
	}

	cmd.command_number = ++m_iCommandNumber;
	cmd.tick_count = pGlobals->tickcount;
	// 线性同余凑一个每帧不同的种子（武器散布随机流用），省掉 <stdlib.h> 的 rand()
	cmd.random_seed = (int)( (unsigned int)pGlobals->tickcount * 1103515245u + 12345u );
	float jumpPreviousMax = 0.0f;
	const bool injectedJump = ApplyJumpLaunch( pGlobals, cmd, jumpPreviousMax );
	if ( alive ) UpdateSilencer( pGlobals, cmd );
	if ( alive ) UpdateRequestedWeaponDrop( pGlobals, cmd );
	constexpr int weaponButtons = IN_ATTACK | IN_ATTACK2 | IN_RELOAD;
	if ( alive && AgPBWeaponSelect::KnifeOnly() && ( cmd.buttons & weaponButtons ) != 0 )
	{
		uintp active;
		edict_t *weapon = GetNetVarHandleValue( "m_hActiveWeapon", &active ) ? HandleToEdict( active ) : NULL;
		const bool planting = m_Tasks.Current().id == AgPBTaskId::PlantBomb &&
			weapon != NULL && V_stricmp( weapon->GetClassName(), "weapon_c4" ) == 0;
		if ( !planting && ClassifyWeapon( weapon ) != AgPBWeaponSelect::Weapon::Knife )
			cmd.buttons &= ~weaponButtons;
	}

	m_LastSubmittedCmd = cmd;
	if ( ( cmd.buttons & IN_ATTACK ) != 0 )
	{
		++m_uSubmittedAttackCommands;
		m_iLastSubmittedAttackTick = cmd.tick_count;
	}
	const bool logStrafe = alive && CombatStrafeLogEnabled();
	const Vector strafeStart = logStrafe ? m_pInfo->GetAbsOrigin() : vec3_origin;
	m_pController->RunPlayerMove( &cmd );
	if ( logStrafe ) ReportCombatStrafe( pGlobals, m_LastSubmittedCmd, strafeStart );
	if ( agpb_weapons_debug.GetBool() && ( cmd.weaponselect != 0 || ( cmd.buttons & ( IN_ATTACK2 | IN_RELOAD ) ) != 0 ) )
	{
		uintp held = (uintp)INVALID_EHANDLE_INDEX;
		GetNetVarHandleValue( "m_hActiveWeapon", &held );
		edict_t *weapon = HandleToEdict( held );
		RouteReport( "weapon command v=1 tick=%d select=%d buttons=0x%X move=(%.3f,%.3f,%.3f) active=0x%llX class=%s task=%s token=%llu",
			cmd.tick_count, cmd.weaponselect, cmd.buttons, cmd.forwardmove, cmd.sidemove, cmd.upmove,
			(unsigned long long)held, weapon != NULL ? weapon->GetClassName() : "none",
			AgPBTaskName( m_Tasks.Current().id ), (unsigned long long)m_Tasks.Current().token );
	}
	if ( injectedJump )
	{
		// Only this player's launch command bypasses the bunny cap. Restore
		// immediately, including a rejected takeoff; no global cvar is changed.
		SetNetVarFloat( "m_flMaxspeed", jumpPreviousMax );
		RouteReport( "jump launch v=1 count=%u tick=%d owner=%llu edge=%d->%d requested=(%.6f,%.6f,%.6f) after=(%.6f,%.6f,%.6f) flags=0x%X max-before=%.6f max-after=%.6f view=(%.6f,%.6f)",
			m_uJumpLaunchCount, pGlobals->tickcount, (unsigned long long)m_uJumpLaunchOwner,
			m_JumpLaunch.from, m_JumpLaunch.to, m_vJumpLaunchVelocity.x, m_vJumpLaunchVelocity.y, m_vJumpLaunchVelocity.z,
			GetNetVarFloat( "m_vecVelocity[0]" ), GetNetVarFloat( "m_vecVelocity[1]" ), GetNetVarFloat( "m_vecVelocity[2]" ),
			GetNetVarInt( "m_fFlags" ), jumpPreviousMax, GetNetVarFloat( "m_flMaxspeed" ), cmd.viewangles.x, cmd.viewangles.y );
	}
}

bool CAgPB::IsAlive() const
{
	if ( !IsValid() || m_pInfo == NULL || m_pInfo->IsObserver() ) return false;
	const int team = m_pInfo->GetTeamIndex();
	if ( !AgPB_IsPlayingTeam( team ) ) return false;
	// IPlayerInfo::IsDead() only matches LIFE_DEAD. LIFE_DYING and other
	// non-alive states must also release route/action state immediately.
	const BotNetVar *life = FindNetVar( "m_lifeState" );
	void *base = NetVarBase();
	return life != NULL && life->type == DPT_Int && base != NULL &&
		NetVar_GetInt( base, *life ) == LIFE_ALIVE;
}

// ---------------------------------------------------------------------------
// 最小导航（验证用）
// ---------------------------------------------------------------------------

int CAgPB::RouteNode( int i ) const
{
	if ( i < 0 || i >= m_vecRoute.Count() )
		return -1;

	return m_vecRoute[i];
}

void CAgPB::RouteReport( const char *pszFormat, ... ) const
{
	char szText[512];
	va_list args;

	va_start( args, pszFormat );
	V_vsnprintf( szText, sizeof( szText ), pszFormat, args );
	va_end( args );

	META_CONPRINTF( "[AgPB] %s: %s\n", m_Name, szText );
}

void CAgPB::ClearRoute()
{
	ResetPropAvoidance();
	ResetPlayerAvoidance();
	m_vBlockedRouteWish.Init();
	ClearBreakable();
	m_vecRoute.RemoveAll();
	m_iRouteIndex = 0;
	m_iGoalWaypoint = -1;
	m_iRouteAllowedTransport = AgPB_AnyTransport;
	m_flNextObstacleCheck = 0.0f;
	m_flNextExplosiveProbe = 0.0f;
	m_uLastObstacleHandle = (uintp)INVALID_EHANDLE_INDEX;
	m_bLastObstacleFound = false;
	m_uRouteDoor = (uintp)INVALID_EHANDLE_INDEX;
	m_flRouteDoorCheckAt = m_flRouteDoorPauseUntil = m_flRouteDoorReachUntil = 0.0f;
	m_bRouteArrived = false;
	m_flRouteSettleSince = -1.0f;
	m_bRouteLegAirborne = false;
	m_iFallCheckBlockedTick = -1;
	AgPBJump::Reset( m_JumpLaunch );
	AgPBLadder::Reset( m_Ladder );
	m_Transport = TransportRoute();
	m_bPendingJumpLaunch = false;
	m_uJumpLaunchOwner = 0;
	m_uRouteTaskToken = 0;
	ResetRouteProgress( 0.0f );
}

void CAgPB::ResetRouteProgress( float now )
{
	m_flRouteProgressDistance = -1.0f;
	m_flStuckCheckTime = now + AgPB_STUCK_WINDOW;
	m_flStuckRecoveryUntil = 0.0f;
}

void CAgPB::ClearBreakable()
{
	if ( m_uBreakTaskToken != 0 ) m_Tasks.RemoveToken( m_uBreakTaskToken );
	m_uBreakTaskToken = 0;
	m_uBreakHandle = (uintp)INVALID_EHANDLE_INDEX;
	m_uBreakWeapon = (uintp)INVALID_EHANDLE_INDEX;
	m_vBreakHit.Init();
	m_flBreakStarted = -1.0f;
	m_flBreakDeadline = m_flBreakNextAttack = 0.0f;
	m_iBreakBestHealth = m_iBreakClip = -1;
	m_iBreakShots = m_iBreakNoDamageShots = 0;
	m_bBreakCrouch = m_bBreakRelease = false;
	m_bBreakNear = false;
	m_bBreakExplosive = false;
	m_bBreakDurableBrush = false;
	m_bBreakZombie = false;
	m_bBreakKnifePending = false;
	m_flBreakWeaponAttack = 0.0f;
}

int CAgPB::BreakableBrushHealthLimit() const
{
	const AgPBGameMode mode = AgPB_GameMode();
	if ( !m_bAutonomous || ( mode != AgPB_MODE_ZM && mode != AgPB_MODE_ZE ) ||
	     m_ZM.task == 0 || m_uRouteTaskToken != m_ZM.task || !HasRoute() ) return 0;
	const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
	// CS-EBOT CheckTouchEntity uses the exclusive 3000 HP limit.
	if ( role == AgPBZRRole::Zombie ) return 3000;
	return mode == AgPB_MODE_ZE && role == AgPBZRRole::Human && m_ZM.escaping ? 2001 : 0;
}

bool CAgPB::BeginBreakable( const AgPBObstacle &obstacle, float now, bool crouch, bool explosive )
{
	const bool durable = !explosive && !obstacle.breakableCandidate && obstacle.durableBrush && BreakableBrushHealthLimit();
	const bool shootable = explosive ? obstacle.explosiveCandidate : obstacle.breakableCandidate || durable;
	const bool zombie = AgPB_IsInfectionMode( AgPB_GameMode() ) &&
		AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) == AgPBZRRole::Zombie;
	if ( !obstacle.found || !shootable || !obstacle.visible ||
	     HandleToEdict( obstacle.handle ) == NULL ||
	     ( zombie && obstacle.handle == m_ZM.ignoredBreakHandle ) ) return false;
	if ( explosive || ( !zombie && !obstacle.nearProbe ) )
	{
		CBotCmd selection;
		selection.Reset();
		// ZBot keeps approaching far props if only a knife is available.
		if ( SelectBreakableWeapon( selection, false, explosive ) == NULL && selection.weaponselect == 0 ) return false;
	}
	const AgPBTask parent = m_Tasks.Current();
	ClearBreakable();
	AgPBTask task;
	task.id = AgPBTaskId::DestroyBreakable;
	task.desire = AgPBTaskPriority::DestroyBreakable;
	task.entityHandle = obstacle.handle;
	task.parentToken = m_uRouteTaskToken;
	task.hasEntity = true;
	task.canResume = false;
	m_uBreakTaskToken = m_Tasks.Push( task );
	if ( m_Tasks.State( m_uBreakTaskToken ) != AgPBTaskState::Active )
	{
		ClearBreakable();
		return false;
	}
	m_uBreakHandle = obstacle.handle;
	m_vBreakHit = obstacle.aimPosition;
	m_flBreakStarted = now;
	m_flBreakDeadline = now + ( zombie ? 60.0f : AgPB_BREAK_PROGRESS_TIMEOUT );
	if ( zombie && parent.token == m_uRouteTaskToken && parent.deadline > 0.0f )
		m_Tasks.RenewDeadline( parent.token, parent.deadline + 60.0f );
	m_iBreakBestHealth = obstacle.healthKnown ? obstacle.health : -1;
	m_bBreakCrouch = crouch;
	m_bBreakNear = !explosive && obstacle.nearProbe;
	m_bBreakExplosive = explosive;
	m_bBreakDurableBrush = durable;
	m_bBreakZombie = zombie;
	ReportObstacle( obstacle );
	if ( explosive )
		RouteReport( "preclearing explosive obstacle ent=%d radius=%.1f path-distance=%.1f",
			NetVar_HandleEntry( m_uBreakHandle ), obstacle.blastRadius, obstacle.pathDistance );
	RouteReport( "breaking obstacle ent=%d; preserving hop %d and goal #%d",
	             NetVar_HandleEntry( m_uBreakHandle ), m_iRouteIndex, m_iGoalWaypoint );
	return true;
}

void CAgPB::FailBreakable( const char *reason )
{
	RouteReport( "obstacle break failed: %s (ent=%d, shots=%d, goal=#%d) - stopped",
	             reason, NetVar_HandleEntry( m_uBreakHandle ), m_iBreakShots, m_iGoalWaypoint );
	const bool agentOwned = m_AgentIntent.token != 0 && m_uRouteTaskToken == m_AgentIntent.token;
	ClearRoute();
	m_bRoam = false;
	if ( agentOwned ) ClearAgentIntent( "route-failed" );
	else CompleteCurrentTask( reason, true );
}

// SyPB pauses navigation while destroying a breakable; CS-EBOT is the
// implementation cross-check. Damage is produced by native weapon commands.
static int ReadWeaponClip( edict_t *weapon )
{
	const BotNetVar *field = AgPB_FindEntityNetVar( weapon, "m_iClip1" );
	if ( field == NULL || field->type != DPT_Int ) return -1;
	// DT_LocalWeaponData uses SendPropIntWithMinusOneFlag: its public send
	// proxy returns the stored int plus one. Decode it for gameplay decisions;
	// otherwise an empty magazine (0) looks like one remaining round.
	return AgPB_ReadNetVarInt( weapon, "m_iClip1" ) - 1;
}

static bool IsObstacleKnife( edict_t *weapon )
{
	const char *name = weapon != NULL && !weapon->IsFree() ? weapon->GetClassName() : NULL;
	return name != NULL && Q_stricmp( name, "weapon_knife" ) == 0;
}

bool CAgPB::TestWeapon( const char *name, bool only )
{
	if ( !IsAlive() || HasRoute() ) return false;
	// Explicit console fixture only: public bot interface creates/equips items.
	// Autonomous selection, reload, firing and melee remain CUserCmd-only.
	if ( only ) m_pController->RemoveAllItems( false );
	m_pController->SetActiveWeapon( name );
	return true;
}

edict_t *CAgPB::SelectBreakableWeapon( CBotCmd &cmd, bool allowKnife, bool longRange ) const
{
	uintp handle;
	edict_t *active = GetNetVarHandleValue( "m_hActiveWeapon", &handle ) ? HandleToEdict( handle ) : NULL;
	const BotNetVar *weapons = FindNetVar( "m_hMyWeapons" );
	void *base = NetVarBase();
	const bool knifeOnly = AgPBWeaponSelect::KnifeOnly() || ( AgPB_IsInfectionMode( AgPB_GameMode() ) &&
		AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) == AgPBZRRole::Zombie );
	if ( allowKnife && IsObstacleKnife( active ) ) return active;
	const auto suitable = [longRange, knifeOnly]( edict_t *weapon )
	{
		if ( knifeOnly ) return false;
		if ( !longRange ) return true;
		const AgPBWeaponSelect::Weapon type = ClassifyWeapon( weapon );
		return AgPBWeaponSelect::Firearm( type ) && !AgPBWeaponSelect::Shotgun( type );
	};
	// A reflected clip identifies a firearm; knives/grenades have no positive clip.
	if ( active != NULL && suitable( active ) && AgPB_FindEntityNetVar( active, "m_iClip1" ) != NULL )
	{
		const int clip = ReadWeaponClip( active );
		const int ammo = AgPB_ReadNetVarInt( active, "m_iPrimaryAmmoType", -1 );
		if ( clip > 0 || ( clip == 0 && ammo >= 0 && GetNetVarArrayInt( "m_iAmmo", ammo ) > 0 ) )
			return active;
	}
	if ( base != NULL && weapons != NULL && weapons->type == DPT_Array &&
	     weapons->elementType == DPT_Int && weapons->stride == sizeof( uintp ) )
	{
		for ( int i = 0; i < weapons->elements; ++i )
		{
			edict_t *weapon = HandleToEdict( NetVar_GetArrayHandle( base, *weapons, i ) );
			if ( weapon == NULL || !suitable( weapon ) ) continue;
			const int clip = ReadWeaponClip( weapon );
			const int ammo = AgPB_ReadNetVarInt( weapon, "m_iPrimaryAmmoType", -1 );
			if ( clip > 0 || ( clip == 0 && ammo >= 0 && GetNetVarArrayInt( "m_iAmmo", ammo ) > 0 ) )
			{
				cmd.weaponselect = NetVar_HandleEntry( AgPB_RefEHandle( weapon ) );
				return NULL; // Wait for engine switch before attacking.
			}
		}
		if ( allowKnife )
		{
			for ( int i = 0; i < weapons->elements; ++i )
			{
				edict_t *weapon = HandleToEdict( NetVar_GetArrayHandle( base, *weapons, i ) );
				if ( IsObstacleKnife( weapon ) )
				{
					cmd.weaponselect = NetVar_HandleEntry( AgPB_RefEHandle( weapon ) );
					return NULL;
				}
			}
		}
	}
	return NULL;
}

bool CAgPB::UpdateBreakable( CGlobalVars *globals, CBotCmd &cmd )
{
	if ( !NetVar_HandleIsValid( m_uBreakHandle ) ) return false;
	cmd.forwardmove = cmd.sidemove = cmd.upmove = 0.0f;
	cmd.buttons &= ~( IN_ATTACK | IN_ATTACK2 | IN_JUMP );
	if ( m_bBreakCrouch ) cmd.buttons |= IN_DUCK;
	const float now = globals->curtime;
	if ( m_bBreakZombie )
	{
		const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
		if ( role == AgPBZRRole::Unknown ) return true;
		if ( role != AgPBZRRole::Zombie )
		{
			ClearBreakable();
			ResetRouteProgress( now );
			return true;
		}
	}
	if ( m_bBreakDurableBrush && !BreakableBrushHealthLimit() )
	{
		ClearBreakable();
		ResetRouteProgress( now );
		return true;
	}
	edict_t *target = HandleToEdict( m_uBreakHandle );
	AgPBObstacle current;
	AgPB_ClassifyObstacle( m_Ctx, target, current, m_bBreakDurableBrush ? BreakableBrushHealthLimit() : 0 );
	// Account for the last shot before testing for target removal: a single
	// pistol bullet can destroy the radio during the preceding RunPlayerMove.
	uintp observedHandle;
	edict_t *observed = GetNetVarHandleValue( "m_hActiveWeapon", &observedHandle ) ? HandleToEdict( observedHandle ) : NULL;
	if ( observed != NULL && observedHandle == m_uBreakWeapon )
	{
		if ( IsObstacleKnife( observed ) && m_bBreakKnifePending &&
		     AgPB_ReadNetVarFloat( observed, "m_flNextPrimaryAttack" ) > m_flBreakWeaponAttack + 0.01f )
		{
			++m_iBreakShots;
			++m_iBreakNoDamageShots;
			m_bBreakKnifePending = false;
			RouteReport( "obstacle swing confirmed: ent=%d health=%d",
			             NetVar_HandleEntry( m_uBreakHandle ), current.healthKnown ? current.health : -1 );
		}
		const int observedClip = ReadWeaponClip( observed );
		if ( observedClip >= 0 && m_iBreakClip >= 0 && observedClip < m_iBreakClip )
		{
			m_iBreakShots += m_iBreakClip - observedClip;
			m_iBreakNoDamageShots += m_iBreakClip - observedClip;
			RouteReport( "obstacle shot confirmed: ent=%d ammo=%d->%d health=%d",
			             NetVar_HandleEntry( m_uBreakHandle ), m_iBreakClip, observedClip,
			             current.healthKnown ? current.health : -1 );
		}
		m_iBreakClip = observedClip;
	}
	AgPBObstacle path;
	// Check this target's geometry, not the nearest entity: a player crossing
	// in front must pause firing rather than be mistaken for prop displacement.
	if ( m_bBreakExplosive )
	{
		if ( ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ||
		     GetNetVarInt( "movetype" ) != MOVETYPE_WALK || GetNetVarInt( "m_nWaterLevel" ) >= 2 ||
		     m_Ladder.Active() ||
		     !InspectObstacle( path, -1, false, m_uBreakHandle, false, true ) )
		{
			RouteReport( "explosive obstacle ent=%d %s; releasing attack and retaining goal #%d",
				NetVar_HandleEntry( m_uBreakHandle ), target == NULL ? "removed" : "no longer safe or visible",
				m_iGoalWaypoint );
			ClearBreakable();
			ResetRouteProgress( now );
			return true;
		}
	}
	else InspectObstacle( path, -1, true, m_uBreakHandle );
	if ( target == NULL || current.broken ||
	     ( !m_bBreakZombie && ( !path.found || path.handle != m_uBreakHandle ) ) )
	{
		const bool destroyed = target == NULL || current.broken;
		RouteReport( "obstacle %s ent=%d after %d confirmed attacks; resuming goal #%d at hop %d",
		             destroyed ? "destroyed/removed" : "moved out of path",
	             NetVar_HandleEntry( m_uBreakHandle ), m_iBreakShots, m_iGoalWaypoint, m_iRouteIndex );
		ClearBreakable();
		ResetRouteProgress( now );
		return true; // One tick with attack released before resuming locomotion.
	}
	const bool stillCandidate = m_bBreakExplosive ? current.explosiveCandidate :
		( m_bBreakDurableBrush ? current.durableBrush : current.breakableCandidate );
	if ( !stillCandidate && Q_stricmp( current.kind, "physics-prop" ) == 0 )
	{
		// Zero/unknown physics health does not prove disappearance. Release the
		// shot task; actual collision can now select bounded local navigation.
		RouteReport( "physics obstacle is not confirmed destructible; releasing attack and retaining goal #%d", m_iGoalWaypoint );
		ClearBreakable(); ResetRouteProgress( now );
		return true;
	}
	if ( !stillCandidate )
	{
		if ( m_bBreakZombie )
		{
			m_ZM.ignoredBreakHandle = m_uBreakHandle;
			ClearBreakable();
			ResetRouteProgress( now );
			return true;
		}
		FailBreakable( "target no longer a shootable candidate" );
		return true;
	}
	if ( current.healthKnown && ( m_iBreakBestHealth < 0 || current.health < m_iBreakBestHealth ) )
	{
		m_iBreakBestHealth = current.health;
		m_iBreakNoDamageShots = 0;
		if ( m_bBreakZombie )
		{
			// Source map brushes can take many native knife hits. Reuse the
			// health-progress renewal while keeping EBot's no-progress lease.
			m_flBreakDeadline = now + 60.0f;
			const AgPBTask *parent = m_Tasks.Find( AgPBTaskId::MoveToPosition );
			if ( parent != NULL && parent->token == m_uRouteTaskToken && parent->deadline > 0.0f )
				m_Tasks.RenewDeadline( parent->token, MAX( parent->deadline, m_flBreakDeadline ) );
		}
		if ( m_bBreakDurableBrush && !m_bBreakZombie )
			m_flBreakDeadline = MIN( now + AgPB_BREAK_PROGRESS_TIMEOUT, m_flBreakStarted + AgPB_ZE_BRUSH_TIMEOUT );
	}
	if ( now >= m_flBreakDeadline )
	{
		if ( m_bBreakZombie )
		{
			RouteReport( "zombie break timed out: ent=%d health=%d; retaining goal #%d",
				NetVar_HandleEntry( m_uBreakHandle ), current.health, m_iGoalWaypoint );
			m_ZM.ignoredBreakHandle = m_uBreakHandle;
			ClearBreakable();
			ResetRouteProgress( now );
			return true;
		}
		FailBreakable( m_bBreakDurableBrush ? "ZE brush progress or total timeout" : "10 second timeout" );
		return true;
	}
	// Acquisition determines near/far weapon policy. The expanded active-target
	// geometry recheck must not relabel a far prop as near and cancel switching.
	edict_t *weapon = SelectBreakableWeapon( cmd, m_bBreakNear || m_bBreakZombie, m_bBreakExplosive );
	if ( weapon == NULL )
	{
		if ( cmd.weaponselect == 0 ) FailBreakable( "no usable firearm or nearby knife" );
		return true;
	}
	const uintp weaponHandle = AgPB_RefEHandle( weapon );
	bool melee = IsObstacleKnife( weapon );
	if ( m_uBreakWeapon != weaponHandle )
	{
		m_bBreakKnifePending = false;
		RouteReport( "obstacle weapon: %s (%s)", AgPB_EntityClassName( weapon ), melee ? "melee" : "firearm" );
	}
	const int clip = ReadWeaponClip( weapon );
	m_uBreakWeapon = weaponHandle;
	m_iBreakClip = clip;
	if ( !m_bBreakZombie && m_iBreakNoDamageShots >= 6 && now >= m_flBreakNextAttack )
	{
		FailBreakable( "six attacks without confirmed damage/destruction" );
		return true;
	}
	Vector offset = GetNetVarVector( "m_vecViewOffset" );
	if ( offset.z <= 0.0f && FindNetVar( "m_vecViewOffset[2]" ) != NULL )
		offset.Init( GetNetVarFloat( "m_vecViewOffset[0]" ), GetNetVarFloat( "m_vecViewOffset[1]" ),
		             GetNetVarFloat( "m_vecViewOffset[2]" ) );
	if ( offset.z <= 0.0f ) offset.z = ( m_bBreakCrouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) - 4.0f;
	const Vector eye = m_pInfo->GetAbsOrigin() + offset;
	Vector aim = current.center;
	if ( m_bBreakExplosive ) aim = path.aimPosition;
	if ( !m_bBreakZombie && melee && !AgPB_ObstacleMeleeClear( m_Ctx, m_pEdict, target, eye, aim ) &&
	     !AgPB_ObstacleMeleeClear( m_Ctx, m_pEdict, target, eye, m_vBreakHit ) )
	{
		// A near path hit may still be outside knife reach vertically. Prefer a
		// firearm if owned; never slash through a player to reach the prop.
		weapon = SelectBreakableWeapon( cmd, false );
		if ( weapon == NULL ) return true;
		melee = false;
	}
	if ( melee && !AgPB_ObstacleMeleeClear( m_Ctx, m_pEdict, target, eye, aim ) ) aim = m_vBreakHit;
	if ( !melee && !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, target, eye, aim ) )
	{
		aim = m_vBreakHit;
		if ( !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, target, eye, aim ) ) return true;
	}
	QAngle angles;
	VectorAngles( aim - eye, angles );
	angles.x = AngleNormalize( angles.x );
	angles.x = clamp( angles.x, -89.0f, 89.0f );
	angles.y = AngleNormalize( angles.y );
	angles.z = 0.0f;
	// Source CS firearms shoot along EyeAngles + 2 * PunchAngle
	// (weapon_csbasegun.cpp). Compensate using the reflected current punch.
	const Vector punch = melee ? Vector( 0, 0, 0 ) : GetNetVarVector( "m_vecPunchAngle" );
	angles.x = clamp( AngleNormalize( angles.x - 2.0f * punch.x ), -89.0f, 89.0f );
	angles.y = AngleNormalize( angles.y - 2.0f * punch.y );
	cmd.viewangles = angles;
	if ( m_bBreakZombie )
	{
		// CS-EBOT 2333562 DestroyBreakableUpdate: MoveTo, face the brush,
		// hold the primary knife button and let the native weapon own damage.
		const Vector here = m_pInfo->GetAbsOrigin();
		if ( here.z > current.center.z || !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, target, eye, current.center ) )
			cmd.buttons |= IN_DUCK;
		Vector delta = current.center - here;
		delta.z = 0.0f;
		const Vector velocity = GetNetVarVector( "m_vecVelocity" );
		if ( velocity.IsValid() )
		{
			const Vector corrected = delta - Vector( velocity.x, velocity.y, 0.0f ) * ( 2.0f * globals->interval_per_tick );
			if ( DotProduct( corrected, delta ) > 0.0f ) delta = corrected;
		}
		const float distance = VectorNormalize( delta );
		if ( distance > 0.01f )
		{
			const bool crouch = ( cmd.buttons & IN_DUCK ) != 0 || ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
			if ( AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, here + delta * MIN( distance, AgPB_HULL_RADIUS ),
			     crouch, GetNetVarFloat( "m_flStepSize", 18.0f ) ) )
			{
				const float speed = GetNetVarFloat( "m_flMaxspeed", AgPB_WALK_SPEED );
				const AgPBMovement::LocalWish wish = AgPBMovement::WorldToLocal( delta.x * speed, delta.y * speed, angles.y );
				cmd.forwardmove = wish.forward;
				cmd.sidemove = wish.side;
			}
		}
		cmd.buttons |= IN_ATTACK;
		m_flBreakWeaponAttack = AgPB_ReadNetVarFloat( weapon, "m_flNextPrimaryAttack" );
		m_bBreakKnifePending = true;
		return true;
	}
	if ( m_bBreakRelease )
	{
		m_bBreakRelease = false;
		return true;
	}
	if ( !melee && clip == 0 )
	{
		cmd.buttons |= IN_RELOAD;
		return true;
	}
	// ZBot waits until facing its look-at spot and checks for friends in fire.
	// Our strict MASK_SHOT trace includes all players, not only friends.
	if ( now < m_flBreakNextAttack ||
	     now < GetNetVarFloat( "m_flNextAttack" ) ||
	     now < AgPB_ReadNetVarFloat( weapon, "m_flNextPrimaryAttack" ) ||
	     fabsf( AngleDiff( GetNetVarFloat( "m_angEyeAngles[0]" ), angles.x ) ) > 1.0f ||
	     fabsf( AngleDiff( GetNetVarFloat( "m_angEyeAngles[1]" ), angles.y ) ) > 1.0f ) return true;
	cmd.buttons |= IN_ATTACK;
	if ( melee )
	{
		m_flBreakWeaponAttack = AgPB_ReadNetVarFloat( weapon, "m_flNextPrimaryAttack" );
		m_bBreakKnifePending = true;
	}
	m_bBreakRelease = true;
	m_flBreakNextAttack = now + 0.2f;
	return true;
}

bool CAgPB::InspectObstacle( AgPBObstacle &result, int iWaypoint, bool bStuck, uintp onlyHandle,
                            bool breakableOnly, bool explosiveOnly ) const
{
	result = AgPBObstacle();
	if ( !IsAlive() )
		return false;

	Vector points[32];
	int ids[32];
	int count = 0;
	CAgPBWaypoints &wp = BotWaypoints();
	if ( iWaypoint >= 0 )
	{
		const AgPBPath *node = wp.Get( iWaypoint );
		if ( node == NULL || ( node->flags & AgPB_WP_TRANSPORT ) != 0 )
			return false;
		points[count] = node->origin;
		ids[count++] = iWaypoint;
	}
	else
	{
		for ( int i = m_iRouteIndex; i < m_vecRoute.Count() && count < 32; ++i )
		{
			const AgPBPath *node = wp.Get( m_vecRoute[i] );
			if ( node == NULL || ( node->flags & AgPB_WP_TRANSPORT ) != 0 )
				break;
			points[count] = node->origin;
			ids[count++] = m_vecRoute[i];
			// As in ZBot, do not inspect the other end of a ladder from below it.
			if ( ( node->flags & ( explosiveOnly ? AgPB_WP_LADDER | AgPB_WP_LIFT : AgPB_WP_LADDER ) ) != 0 )
				break;
		}
	}
	if ( count == 0 )
		return false;

	const Vector origin = m_pInfo->GetAbsOrigin();
	Vector viewOffset = GetNetVarVector( "m_vecViewOffset" );
	// SENDINFO_VECTORELEM exposes three floats, not a whole-vector property.
	if ( viewOffset.z <= 0.0f && FindNetVar( "m_vecViewOffset[2]" ) != NULL )
		viewOffset.Init( GetNetVarFloat( "m_vecViewOffset[0]" ), GetNetVarFloat( "m_vecViewOffset[1]" ),
		                 GetNetVarFloat( "m_vecViewOffset[2]" ) );
	const bool crouched = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	if ( viewOffset.z <= 0.0f )
		viewOffset.z = ( crouched ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) - 4.0f;
	if ( explosiveOnly )
		return AgPB_FindPathExplosive( m_Ctx, m_pEdict, origin, origin + viewOffset,
			points, ids, count, crouched, result, onlyHandle );
	if ( breakableOnly )
		return AgPB_FindPathBreakable( m_Ctx, m_pEdict, origin, origin + viewOffset,
		                               points, ids, count, crouched, bStuck, result,
		                               iWaypoint < 0 ? BreakableBrushHealthLimit() : 0 );
	return AgPB_FindPathObstacle( m_Ctx, m_pEdict, origin, origin + viewOffset,
	                             points, ids, count, crouched, bStuck, result, onlyHandle );
}

void CAgPB::ReportObstacle( const AgPBObstacle &result ) const
{
	if ( !result.found )
	{
		RouteReport( "obstacle: none in the path probe (near 20 / far 300)" );
		return;
	}
	const char *classname = result.entity != NULL && !result.entity->IsFree()
		? result.entity->GetClassName() : "world-or-static";
	char health[32], damage[32];
	Q_strncpy( health, "unknown", sizeof( health ) );
	Q_strncpy( damage, "unknown", sizeof( damage ) );
	if ( result.healthKnown )
		Q_snprintf( health, sizeof( health ), "%d", result.health );
	if ( result.damageKnown )
		Q_snprintf( damage, sizeof( damage ), "%d", result.damage );
	RouteReport( "obstacle: kind=%s ent=%d class=%s serverclass=%s group=%d wp=%d path-dist=%.1f probe=%s%s hit=(%.1f %.1f %.1f) center=(%.1f %.1f %.1f) visible=%s breakable-candidate=%s health=%s damage=%s",
	             result.kind, result.entity != NULL ? NetVar_HandleEntry( result.handle ) : -1,
	             classname != NULL ? classname : "unknown",
	             result.entity != NULL ? AgPB_EntityClassName( result.entity ) : "none",
	             result.collisionGroup, result.waypoint, result.pathDistance,
	             result.nearProbe ? "near" : "far", result.expanded ? "/expanded" : "",
	             result.hitPosition.x, result.hitPosition.y, result.hitPosition.z,
	             result.center.x, result.center.y, result.center.z,
	             result.visible ? "yes" : "no", ( result.breakableCandidate || result.durableBrush ) ? "yes" : "no",
	             health, damage );
}

struct AgPBRouteEntryCandidate
{
	int index;
	float distance;
};

static int CompareRouteEntries( const AgPBRouteEntryCandidate *a, const AgPBRouteEntryCandidate *b )
{
	if ( a->distance < b->distance ) return -1;
	if ( a->distance > b->distance ) return 1;
	return a->index - b->index;
}

class CAgPBRouteEntryFilter : public CTraceFilter
{
public:
	CAgPBRouteEntryFilter( IEngineTrace *trace, IHandleEntity *ignore, IHandleEntity *exitContact = NULL )
		: m_Trace( trace ), m_Ignore( ignore ), m_ExitContact( exitContact ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int contentsMask )
	{
		if ( entity == m_Ignore || entity == m_ExitContact ) return false;
		ICollideable *collide = m_Trace->GetCollideable( entity );
		return collide == NULL || AgPB_BlocksWalkHull( collide );
	}
private:
	IEngineTrace *m_Trace;
	IHandleEntity *m_Ignore;
	IHandleEntity *m_ExitContact;
};

// SyPB/CS-EBOT choose a nearby reachable node before graph navigation. In Source
// the approach must fit the player hull and retain ground support. This is a
// read-only entry check, not an inferred graph edge or an automatic jump.
// Step-up / forward / step-down and the floor normal follow Source StepMove.
static bool CanWalkToRouteStart( IEngineTrace *trace, IHandleEntity *self,
                                const Vector &from, const Vector &to,
                                bool crouch, float stepSize, bool requireTargetHeight = true,
                                IHandleEntity *exitContact = NULL )
{
	if ( trace == NULL || !from.IsValid() || !to.IsValid() ||
	     !IsFinite( stepSize ) || stepSize <= 0.0f )
		return false;
	const Vector mins( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0.0f );
	const Vector maxs( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS,
	                  crouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() );
	CAgPBRouteEntryFilter filter( trace, self, exitContact );
	const float epsilon = 0.1f;
	Vector current = from + Vector( 0, 0, epsilon );
	const Vector delta = to - from;
	const int steps = MAX( 1, (int)ceilf( delta.Length2D() / AgPB_HULL_RADIUS ) );
	Ray_t ray;
	trace_t hit;
	// Do not accept an airborne start, a ledge, or a position inside solid.
	ray.Init( current, from - Vector( 0, 0, stepSize ), mins, maxs );
	trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
	if ( hit.startsolid || hit.allsolid || hit.fraction >= 1.0f || hit.plane.normal.z < 0.7f )
		return false;
	current = hit.endpos + Vector( 0, 0, epsilon );
	for ( int i = 1; i <= steps; ++i )
	{
		Vector next = from + delta * ( (float)i / steps );
		next.z = current.z;
		ray.Init( current, next, mins, maxs );
		trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
		if ( hit.startsolid || hit.allsolid )
			return false;
		if ( hit.fraction < 1.0f )
		{
			// A walkable step can obstruct the flat sweep. Never ignore the hit
			// entity (in particular a closed door) or raise by a jump height.
			ray.Init( current, current + Vector( 0, 0, stepSize ), mins, maxs );
			trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
			if ( hit.startsolid || hit.allsolid )
				return false;
			const Vector raised = hit.endpos;
			next.z = raised.z;
			ray.Init( raised, next, mins, maxs );
			trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
			if ( hit.startsolid || hit.allsolid || hit.fraction < 1.0f )
				return false;
		}
		// Probe slightly beyond the legal drop so an exact-height step still
		// produces a hit before fraction 1; the height check below limits it.
		ray.Init( next, next - Vector( 0, 0, stepSize + 2.0f * epsilon ), mins, maxs );
		trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
		if ( hit.startsolid || hit.allsolid || hit.fraction >= 1.0f || hit.plane.normal.z < 0.7f )
			return false;
		if ( fabsf( hit.endpos.z + epsilon - current.z ) > stepSize + epsilon )
			return false;
		current = hit.endpos + Vector( 0, 0, epsilon );
	}
	// A clear path on a different floor is not an approach to this waypoint.
	return !requireTargetHeight || fabsf( current.z - epsilon - to.z ) < AgPB_ROUTE_ENTRY_TOLERANCE;
}

static bool RoutePositionIsSwimmable( IEngineTrace *trace, const Vector &position, bool crouch )
{
	if ( trace == NULL || !position.IsValid() ) return false;
	const float height = crouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight();
	const Vector waist = position + Vector( 0, 0, height * 0.5f );
	return ( trace->GetPointContents( waist ) & ( CONTENTS_WATER | CONTENTS_SLIME ) ) != 0;
}

static bool CanSwimToRouteStart( IEngineTrace *trace, IHandleEntity *self,
                                const Vector &from, const Vector &to, bool crouch )
{
	if ( !RoutePositionIsSwimmable( trace, to, crouch ) ||
	     !RoutePositionIsSwimmable( trace, ( from + to ) * 0.5f, crouch ) )
		return false;
	const Vector mins( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0 );
	const Vector maxs( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS,
	                  crouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() );
	CAgPBRouteEntryFilter filter( trace, self );
	Ray_t ray;
	trace_t hit;
	const Vector lift( 0, 0, 0.1f );
	ray.Init( from + lift, to + lift, mins, maxs );
	trace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
	return !hit.startsolid && !hit.allsolid && hit.fraction >= 1.0f;
}

// SyPB/CS-EBOT account for motion when approaching precise waypoints. Limit
// prediction to one command interval: looking 0.1-0.3 seconds ahead consumes
// corners and takeoff points before the bot has physically reached them.
static bool ReadRouteVelocity( const CAgPB &bot, Vector &velocity )
{
	const void *base = bot.NetVarBase();
	if ( base == NULL ) return false;
	const BotNetVar *field = bot.FindNetVar( "m_vecVelocity" );
	if ( field != NULL )
	{
		if ( field->type != DPT_Vector ) return false;
		velocity = NetVar_GetVector( base, *field );
		return velocity.IsValid();
	}
	const char *names[] = { "m_vecVelocity[0]", "m_vecVelocity[1]", "m_vecVelocity[2]" };
	for ( int i = 0; i < 3; ++i )
	{
		field = bot.FindNetVar( names[i] );
		if ( field == NULL || field->type != DPT_Float ) return false;
		velocity[i] = NetVar_GetFloat( base, *field );
	}
	return velocity.IsValid();
}

static bool HasStationaryBreakableSupport( const BotEngineContext &ctx, edict_t *ground, const Vector &feet )
{
	if ( ground == NULL || ctx.pServerTools == NULL || ctx.pTrace == NULL || !feet.IsValid() ) return false;
	const char *classname = ground->GetClassName();
	ICollideable *collision = ground->GetCollideable();
	if ( classname == NULL || V_strcmp( classname, "func_breakable" ) != 0 ||
	     !AgPB_BlocksWalkHull( collision ) || collision->GetSolid() != SOLID_BSP ||
	     ( collision->GetSolidFlags() & FSOLID_TRIGGER ) != 0 ||
	     AgPB_ReadNetVarInt( ground, "movetype", -1 ) != MOVETYPE_PUSH ||
	     AgPB_ReadNetVarInt( ground, "moveparent", -1 ) != INVALID_NETWORKED_EHANDLE_VALUE ) return false;

	// Source func_breakable uses MOVETYPE_PUSH for its brush. A parent or
	// actual brush motion makes the support ineligible even for this class.
	CBaseEntity *entity = ground->GetUnknown()->GetBaseEntity();
	if ( entity == NULL ) return false;
	const char *motionFields[] = { "velocity", "avelocity" };
	for ( const char *key : motionFields )
	{
		char value[96];
		Vector motion;
		char trailing;
		if ( !ctx.pServerTools->GetKeyValue( entity, key, value, sizeof( value ) ) ||
		     std::sscanf( value, "%f %f %f %c", &motion.x, &motion.y, &motion.z, &trailing ) != 3 ||
		     !motion.IsValid() || motion != vec3_origin ) return false;
	}

	// The live ground handle alone can still refer to the edge of a beam.
	// Confirm upward support just under the inset player hull on that brush.
	const float inset = AgPB_HULL_RADIUS * 0.5f;
	Ray_t ray;
	ray.Init( feet + Vector( 0, 0, 0.25f ), feet - Vector( 0, 0, 2.0f ),
		Vector( -inset, -inset, 0 ), Vector( inset, inset, 1.0f ) );
	trace_t hit;
	ctx.pTrace->ClipRayToCollideable( ray, MASK_PLAYERSOLID, collision, &hit );
	return !hit.startsolid && !hit.allsolid && hit.fraction < 1.0f && hit.plane.normal.z >= 0.7f;
}

AgPBJump::Conditions CAgPB::JumpLaunchConditions( CGlobalVars *globals ) const
{
	AgPBJump::Conditions conditions;
	const int flags = GetNetVarInt( "m_fFlags" );
	conditions.grounded = ( flags & FL_ONGROUND ) != 0 && GetNetVarInt( "movetype" ) == MOVETYPE_WALK &&
		GetNetVarInt( "m_nWaterLevel" ) < 2;
	conditions.previousJump = ( m_LastSubmittedCmd.buttons & IN_JUMP ) != 0;
	// SyPB JumpAction does not reject crouched launches. Source also accepts
	// them and selects its native crouched impulse from the actual posture.
	conditions.paused = globals == NULL || !IsFinite( globals->frametime ) || globals->frametime <= 0.0f;
	conditions.frozen = AgPB_IsRoundFrozen() || ( flags & FL_FROZEN ) != 0;
	conditions.routeOwned = IsAlive() && HasRoute() && m_uRouteTaskToken != 0 && m_uRouteTaskToken == m_Tasks.Current().token;
	const BotNetVar *field = FindNetVar( "m_vecBaseVelocity" );
	conditions.externalBaseVelocity = field == NULL || field->type != DPT_Vector ||
		!GetNetVarVector( "m_vecBaseVelocity" ).IsValid() || GetNetVarVector( "m_vecBaseVelocity" ).LengthSqr() > 0.0001f ||
		( flags & FL_BASEVELOCITY ) != 0;
	// Source CPlayerMove::CheckMovingGround can replace basevelocity on
	// conveyors. The ordinary, stationary func_breakable uses the same
	// consumption path as world support. Other entity supports stay excluded.
	if ( !conditions.externalBaseVelocity )
	{
		uintp support = (uintp)INVALID_EHANDLE_INDEX;
		conditions.externalBaseVelocity = !GetNetVarHandleValue( "m_hGroundEntity", &support ) ||
			!NetVar_HandleIsValid( support ) || ( NetVar_HandleEntry( support ) != 0 &&
			( m_pInfo == NULL || !HasStationaryBreakableSupport( m_Ctx, HandleToEdict( support ),
			  m_pInfo->GetAbsOrigin() ) ) );
	}
	return conditions;
}

void CAgPB::PrepareRouteJump( CGlobalVars *globals, CBotCmd &cmd, const Vector &authored, const Vector &toward )
{
	const Vector &direction = authored.Length2DSqr() > 0.0001f ? authored : toward;
	const bool directionKnown = direction.Length2DSqr() > 0.0001f;
	QAngle launch( 0, 0, 0 );
	if ( directionKnown ) VectorAngles( Vector( direction.x, direction.y, 0 ), launch );
	const AgPBJump::Vector3 requested( authored.x, authored.y, authored.z );
	const AgPBJump::Conditions conditions = AgPBJump::NonZero( requested )
		? JumpLaunchConditions( globals ) : AgPBJump::Conditions();
	if ( AgPBJump::PrepareLaunchCommand( m_JumpLaunch, requested, conditions, directionKnown, launch.y, IN_JUMP, cmd ) )
	{
		m_vJumpLaunchVelocity = authored;
		m_uJumpLaunchOwner = m_uRouteTaskToken;
		m_bPendingJumpLaunch = true;
	}
}

bool CAgPB::ApplyJumpLaunch( CGlobalVars *globals, CBotCmd &cmd, float &previousMaxSpeed )
{
	if ( !m_bPendingJumpLaunch ) return false;
	m_bPendingJumpLaunch = false;
	const AgPBJump::Vector3 authored( m_vJumpLaunchVelocity.x, m_vJumpLaunchVelocity.y, m_vJumpLaunchVelocity.z );
	if ( ( cmd.buttons & IN_JUMP ) == 0 || m_uJumpLaunchOwner != m_uRouteTaskToken ||
	     !AgPBJump::ShouldInject( m_JumpLaunch, authored, JumpLaunchConditions( globals ) ) )
	{ cmd.buttons &= ~IN_JUMP; return false; }
	Vector current;
	AgPBJump::Vector3 delta;
	previousMaxSpeed = GetNetVarFloat( "m_flMaxspeed", 0.0f );
	static ConVarRef gravity( "sv_gravity" );
	const float playerGravity = GetNetVarFloat( "m_flGravity", 1.0f );
	const float effectiveGravity = ( gravity.IsValid() ? gravity.GetFloat() : 800.0f ) * ( playerGravity == 0.0f ? 1.0f : playerGravity );
	const float temporaryMax = AgPBJump::BunnyMaxSpeed( authored, previousMaxSpeed, effectiveGravity, globals->interval_per_tick );
	if ( !ReadRouteVelocity( *this, current ) || temporaryMax <= 0.0f ||
	     !AgPBJump::BaseVelocityDelta( authored, AgPBJump::Vector3( current.x, current.y, current.z ), globals->interval_per_tick, delta ) ||
	     !SetNetVarFloat( "m_flMaxspeed", temporaryMax ) )
	{ cmd.buttons &= ~IN_JUMP; return false; }
	// Source's public basevelocity path applies an absolute impulse before
	// SetupMove and synchronizes its velocity cache. Raw m_vecVelocity writes
	// alone do not provide that contract. Only unused basevelocity is owned here.
	if ( !SetNetVarVector( "m_vecBaseVelocity", Vector( delta.x, delta.y, delta.z ) ) )
	{
		SetNetVarFloat( "m_flMaxspeed", previousMaxSpeed );
		cmd.buttons &= ~IN_JUMP;
		return false;
	}
	AgPBJump::MarkIssued( m_JumpLaunch );
	++m_uJumpLaunchCount;
	m_iLastJumpLaunchTick = globals->tickcount;
	return true;
}

void CAgPB::ReportLifecycle() const
{
	const float now = gpGlobals != NULL ? gpGlobals->curtime : 0.0f;
	const int team = m_pInfo != NULL ? m_pInfo->GetTeamIndex() : 0;
	const bool alive = IsAlive();
	const Vector position = m_pInfo != NULL ? m_pInfo->GetAbsOrigin() : vec3_origin;
	Vector velocity;
	const bool velocityKnown = ReadRouteVelocity( *this, velocity );
	if ( !velocityKnown ) velocity.Init();
	const AgPBTask &task = m_Tasks.Current();
	const char *map = gpGlobals != NULL ? STRING( gpGlobals->mapname ) : "";
	// Print one versioned record, bypassing RouteReport's 512-byte buffer.
	// cmd fields are the last command submitted to the public bot interface;
	// command state is not fabricated when a console command clears a route.
	META_CONPRINTF( "[AgPB lifecycle] v=1 name=%s edict=%d userid=%d map=%s epoch=%u tick=%d time=%.3f "
		"alive=%d wasalive=%d lifestate=%d team=%d desired=%d auto=%d roam=%d roundfrozen=%d flags=0x%X hp=%d "
		"pos=(%.3f,%.3f,%.3f) vel=(%.3f,%.3f,%.3f) velknown=%d eye=(%.3f,%.3f) "
		"route=%d index=%d node=%d goal=%d owner=%llu arrived=%d settle=%.3f settleage=%.3f "
		"airborne=%d progress=%.3f stuck=%.3f recovery=%.3f task=%s token=%llu tasks=%d "
		"break=%d breaktoken=%llu use=%d action=%.3f pendingvel=%d resets=%u reset=%s "
		"cmdnum=%d cmdtick=%d buttons=0x%X move=(%.3f,%.3f,%.3f) view=(%.3f,%.3f)\n",
		m_Name, m_iIndex, m_pInfo != NULL ? m_pInfo->GetUserID() : -1,
		map != NULL && map[0] != '\0' ? map : "unknown", BotObjectives().Snapshot().roundEpoch,
		gpGlobals != NULL ? gpGlobals->tickcount : -1, now,
		alive ? 1 : 0, m_bWasAlive ? 1 : 0, GetNetVarInt( "m_lifeState", -1 ), team, m_iTeam, m_bAutonomous ? 1 : 0,
		m_bRoam ? 1 : 0, AgPB_IsRoundFrozen() ? 1 : 0, GetNetVarInt( "m_fFlags" ),
		m_pInfo != NULL ? m_pInfo->GetHealth() : -1,
		position.x, position.y, position.z, velocity.x, velocity.y, velocity.z, velocityKnown ? 1 : 0,
		GetNetVarFloat( "m_angEyeAngles[0]", 0.0f ), GetNetVarFloat( "m_angEyeAngles[1]", 0.0f ),
		m_vecRoute.Count(), m_iRouteIndex, RouteNode( m_iRouteIndex ), m_iGoalWaypoint,
		(unsigned long long)m_uRouteTaskToken, m_bRouteArrived ? 1 : 0, m_flRouteSettleSince,
		m_flRouteSettleSince >= 0.0f ? now - m_flRouteSettleSince : -1.0f,
		m_bRouteLegAirborne ? 1 : 0, m_flRouteProgressDistance, m_flStuckCheckTime,
		m_flStuckRecoveryUntil, AgPBTaskName( task.id ), (unsigned long long)task.token, m_Tasks.Count(),
		NetVar_HandleIsValid( m_uBreakHandle ) ? NetVar_HandleEntry( m_uBreakHandle ) : -1,
		(unsigned long long)m_uBreakTaskToken,
		NetVar_HandleIsValid( m_uLastTaskUseHandle ) ? NetVar_HandleEntry( m_uLastTaskUseHandle ) : -1,
		m_flTaskActionStarted, m_bHasVelOverride ? 1 : 0, m_uTaskResetCount, m_pszTaskResetReason,
		m_LastSubmittedCmd.command_number, m_LastSubmittedCmd.tick_count, m_LastSubmittedCmd.buttons,
		m_LastSubmittedCmd.forwardmove, m_LastSubmittedCmd.sidemove, m_LastSubmittedCmd.upmove,
		m_LastSubmittedCmd.viewangles.x, m_LastSubmittedCmd.viewangles.y );
	ReportPlayerAvoidance();
	ReportPropAvoidance();
	RouteReport( "ladder state=%s direction=%s attached=%d movetype=%d first=#%d last=#%d exit=#%d face=%.1f",
		AgPBLadder::Name( m_Ladder.stage ), m_Ladder.ascending ? "up" : "down", m_Ladder.attached ? 1 : 0,
		GetNetVarInt( "movetype", MOVETYPE_NONE ), RouteNode( m_Ladder.first ), RouteNode( m_Ladder.last ),
		RouteNode( m_Ladder.exit ), m_Ladder.faceYaw );
	ReportTransport();
}

void CAgPB::ReportClearance() const
{
	uintp activeHandle = (uintp)INVALID_EHANDLE_INDEX;
	GetNetVarHandleValue( "m_hActiveWeapon", &activeHandle );
	edict_t *weapon = HandleToEdict( activeHandle );
	const char *weaponClass = weapon != NULL ? weapon->GetClassName() : "none";
	const int ammoType = weapon != NULL ? AgPB_ReadNetVarInt( weapon, "m_iPrimaryAmmoType", -1 ) : -1;
	const int reserve = ammoType >= 0 ? GetNetVarArrayInt( "m_iAmmo", ammoType, -1 ) : -1;
	const char *map = gpGlobals != NULL ? STRING( gpGlobals->mapname ) : "";
	META_CONPRINTF( "[AgPB clearance] v=1 name=%s edict=%d userid=%d map=%s tick=%d time=%.3f "
		"target=0x%llX ent=%d route=%d goal=%d owner=%llu index=%d node=%d next=%d "
		"breaktoken=%llu acquired=%.3f deadline=%.3f shots=%d nodamage=%d besthealth=%d "
		"near=%d release=%d knifepending=%d trackedweapon=0x%llX weapon=0x%llX class=%s "
		"clip=%d ammotype=%d reserve=%d nextattack=%.3f playerattack=%.3f "
		"cmdnum=%d cmdtick=%d buttons=0x%X weaponselect=%d move=(%.3f,%.3f,%.3f) "
		"view=(%.3f,%.3f) attackcmds=%u lastattacktick=%d\n",
		m_Name, m_iIndex, m_pInfo != NULL ? m_pInfo->GetUserID() : -1,
		map != NULL && map[0] != '\0' ? map : "unknown", gpGlobals != NULL ? gpGlobals->tickcount : -1,
		gpGlobals != NULL ? gpGlobals->curtime : 0.0f,
		(unsigned long long)m_uBreakHandle,
		NetVar_HandleIsValid( m_uBreakHandle ) ? NetVar_HandleEntry( m_uBreakHandle ) : -1,
		m_vecRoute.Count(), m_iGoalWaypoint, (unsigned long long)m_uRouteTaskToken,
		m_iRouteIndex, RouteNode( m_iRouteIndex ), RouteNode( m_iRouteIndex + 1 ),
		(unsigned long long)m_uBreakTaskToken, m_flBreakStarted,
		m_flBreakDeadline, m_iBreakShots, m_iBreakNoDamageShots, m_iBreakBestHealth,
		m_bBreakNear ? 1 : 0, m_bBreakRelease ? 1 : 0, m_bBreakKnifePending ? 1 : 0,
		(unsigned long long)m_uBreakWeapon, (unsigned long long)activeHandle,
		weaponClass != NULL && weaponClass[0] != '\0' ? weaponClass : "none",
		weapon != NULL ? ReadWeaponClip( weapon ) : -1, ammoType, reserve,
		weapon != NULL ? AgPB_ReadNetVarFloat( weapon, "m_flNextPrimaryAttack", -1.0f ) : -1.0f,
		GetNetVarFloat( "m_flNextAttack", -1.0f ), m_LastSubmittedCmd.command_number,
		m_LastSubmittedCmd.tick_count, m_LastSubmittedCmd.buttons, m_LastSubmittedCmd.weaponselect,
		m_LastSubmittedCmd.forwardmove, m_LastSubmittedCmd.sidemove, m_LastSubmittedCmd.upmove,
		m_LastSubmittedCmd.viewangles.x, m_LastSubmittedCmd.viewangles.y,
		m_uSubmittedAttackCommands, m_iLastSubmittedAttackTick );
}

static bool RouteNodeReached( const AgPBPath &node, const Vector &position, const Vector &velocity,
                              bool entry, bool takeoff, bool jumpLeg, bool grounded, float interval,
                              bool tightIntermediate )
{
	const Vector delta = node.origin - position;
	if ( entry || takeoff )
		return AgPBTerminal::AnchorPositionInside( delta.x, delta.y, delta.z, grounded );
	if ( tightIntermediate )
		return AgPBTerminal::TightIntermediateReached( delta.x, delta.y, delta.z, grounded,
			velocity.x, velocity.y, velocity.z );
	if ( jumpLeg && ( !grounded || fabsf( delta.z ) >= AgPB_ROUTE_ENTRY_TOLERANCE ) )
		return false;
	const float radius = MAX( (float)node.radius, 4.0f );
	if ( fabsf( delta.z ) > 32.0f )
		return delta.Length() < radius;
	if ( delta.Length2D() < radius )
		return true;
	// Landing must actually occur; large-radius points already have tolerance.
	if ( jumpLeg || node.radius >= 50 || !velocity.IsValid() || !IsFinite( interval ) || interval <= 0.0f )
		return false;
	const float speedSquared = velocity.x * velocity.x + velocity.y * velocity.y;
	if ( speedSquared <= 1.0f )
		return false;
	const float time = clamp( ( delta.x * velocity.x + delta.y * velocity.y ) / speedSquared,
	                          0.0f, interval );
	const Vector closest = position + Vector( velocity.x * time, velocity.y * time, 0 );
	return ( closest - node.origin ).Length2D() < radius;
}

bool CAgPB::CanWalkToTaskPosition( const Vector &position, bool crouch ) const
{
	if ( m_pInfo == NULL || m_Ctx.pTrace == NULL ||
	     ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) return false;
	IServerNetworkable *network = m_pEdict != NULL && !m_pEdict->IsFree() && m_pEdict->GetUnknown() != NULL
		? m_pEdict->GetNetworkable() : NULL;
	return network != NULL && CanWalkToRouteStart( m_Ctx.pTrace, network->GetEntityHandle(),
		m_pInfo->GetAbsOrigin(), position, crouch, GetNetVarFloat( "m_flStepSize", 18.0f ) );
}

bool CAgPB::CanCombatStep( const Vector &worldWish, bool crouch, float interval ) const
{
	if ( m_pInfo == NULL || m_Ctx.pTrace == NULL || !worldWish.IsValid() ||
	     !IsFinite( interval ) || interval <= 0.0f ||
	     ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) return false;
	IServerNetworkable *network = m_pEdict != NULL && !m_pEdict->IsFree() && m_pEdict->GetUnknown() != NULL
		? m_pEdict->GetNetworkable() : NULL;
	if ( network == NULL ) return false;
	// SyPB CombatFight checks walls and the predicted drop before strafing.
	// Reuse the actual movement hull/step/floor query, including other players.
	// The prediction follows nearby slopes, not a waypoint on a fixed Z plane.
	Vector prediction = worldWish * 0.2f;
	const float distance = prediction.Length2D();
	if ( distance < 0.01f ) return false;
	if ( distance < AgPB_HULL_RADIUS ) prediction *= AgPB_HULL_RADIUS / distance;
	Vector velocity;
	if ( ReadRouteVelocity( *this, velocity ) )
		prediction += Vector( velocity.x, velocity.y, 0 ) * MIN( interval, 0.05f );
	const Vector origin = m_pInfo->GetAbsOrigin();
	return CanWalkToRouteStart( m_Ctx.pTrace, network->GetEntityHandle(), origin,
		origin + prediction, crouch, GetNetVarFloat( "m_flStepSize", 18.0f ), false );
}

bool CAgPB::CanPlayerAvoidStep( const Vector &wish, bool crouch, float interval, edict_t *contact ) const
{
	if ( CanCombatStep( wish, crouch, interval ) ) return true;
	if ( contact == NULL || contact->IsFree() || m_Ctx.pTrace == NULL || m_pInfo == NULL ||
		!wish.IsValid() || !IsFinite( interval ) || interval <= 0.0f || wish.Length2DSqr() < 0.01f ||
		( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) return false;
	IPlayerInfo *other = PlayerAvoidanceAlly( contact );
	if ( other == NULL ) return false;
	const Vector origin = m_pInfo->GetAbsOrigin(), away = origin - other->GetAbsOrigin();
	// Only an existing overlapping/touching same-team hull can be omitted,
	// and only for a path whose separation is monotonically non-decreasing.
	// Every wall, floor and other player remains in the full movement trace.
	const Vector selfLow = origin + m_pInfo->GetPlayerMins(), selfHigh = origin + m_pInfo->GetPlayerMaxs();
	const Vector otherLow = other->GetAbsOrigin() + other->GetPlayerMins();
	const Vector otherHigh = other->GetAbsOrigin() + other->GetPlayerMaxs();
	// Source uses axis-aligned player boxes: a diagonal corner overlap can
	// exist beyond twice the hull radius measured as a center-circle distance.
	for ( int axis = 0; axis < 3; ++axis )
		if ( selfHigh[axis] + 0.1f < otherLow[axis] || otherHigh[axis] + 0.1f < selfLow[axis] ) return false;
	Vector delta = wish * 0.2f;
	const float length = delta.Length2D();
	if ( length < AgPB_HULL_RADIUS ) delta *= AgPB_HULL_RADIUS / length;
	Vector velocity;
	if ( !ReadRouteVelocity( *this, velocity ) ) return false;
	delta += Vector( velocity.x, velocity.y, 0 ) * MIN( interval, 0.05f );
	if ( delta.x * away.x + delta.y * away.y < 0.0f ||
		( away + delta ).Length2DSqr() <= away.Length2DSqr() + 0.01f ) return false;
	IServerNetworkable *network = m_pEdict->GetNetworkable();
	IServerNetworkable *otherNetwork = contact->GetNetworkable();
	if ( network == NULL || otherNetwork == NULL ) return false;
	return CanWalkToRouteStart( m_Ctx.pTrace, network->GetEntityHandle(), origin,
		origin + delta, crouch, GetNetVarFloat( "m_flStepSize", 18.0f ), false, otherNetwork->GetEntityHandle() );
}

bool CAgPB::BuildRoute( int iGoalWaypoint, char *error, size_t maxlen )
{
	CUtlVector<int> path;
	if ( !FindRouteCandidate( iGoalWaypoint, path, error, maxlen ) ) return false;
	AdoptRoute( iGoalWaypoint, path );
	return true;
}

int CAgPB::WaypointTeam() const
{
	const AgPBGameMode mode = AgPB_GameMode();
	const AgPBZRRole role = AgPB_IsInfectionMode( mode ) && m_pInfo != NULL ?
		AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) : AgPBZRRole::Unknown;
	return AgPB_WaypointTeam( mode, m_pInfo != NULL ? m_pInfo->GetTeamIndex() : m_iTeam, role );
}

void CAgPB::AdoptRoute( int goal, const CUtlVector<int> &path )
{
	ClearRoute();
	m_vecRoute = path;
	m_iRouteIndex = 0;
	m_iGoalWaypoint = goal;
	ResetRouteProgress( gpGlobals != NULL ? gpGlobals->curtime : 0.0f );
}

static bool FallCheckRouteEntry( const AgPBPath &node )
{
	return ( node.flags & ( AgPB_WP_FALLCHECK | AgPB_WP_LADDER | AgPB_WP_LIFT ) ) == AgPB_WP_FALLCHECK;
}

int CAgPB::FindZMRouteFallback( int avoid ) const
{
	// CS-EBOT 2333562 FindWaypoint retries the nearest reachable waypoint.
	// Source requires the complete walking approach to fit the player hull.
	const AgPBGameMode mode = AgPB_GameMode();
	if ( ( mode != AgPB_MODE_ZM && mode != AgPB_MODE_ZE ) || m_pInfo == NULL ||
	     AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) != AgPBZRRole::Zombie ||
	     GetNetVarInt( "movetype", MOVETYPE_NONE ) != MOVETYPE_WALK ||
	     GetNetVarInt( "m_nWaterLevel" ) >= 2 || ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ||
	     m_Ctx.pTrace == NULL ) return -1;
	IServerNetworkable *network = m_pEdict != NULL && !m_pEdict->IsFree() && m_pEdict->GetUnknown() != NULL
		? m_pEdict->GetNetworkable() : NULL;
	IHandleEntity *self = network != NULL ? network->GetEntityHandle() : NULL;
	const Vector origin = m_pInfo->GetAbsOrigin();
	if ( self == NULL || !origin.IsValid() ) return -1;
	CAgPBWaypoints &waypoints = BotWaypoints();
	CUtlVector<AgPBRouteEntryCandidate> entries;
	const int team = WaypointTeam();
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( i );
		if ( i == avoid || !waypoints.IsPassable( i, team ) || !node->origin.IsValid() ||
		     ( node->flags & ( AgPB_WP_TRANSPORT | AgPB_WP_LIFT | AgPB_WP_LADDER | AgPB_WP_JUMP | AgPB_WP_DJUMP ) ) != 0 ||
		     fabsf( node->origin.z - origin.z ) >= AgPBTerminal::HeightTolerance ) continue;
		const float distance = ( node->origin - origin ).LengthSqr();
		if ( distance <= AgPB_ROUTE_PICK * AgPB_ROUTE_PICK ) continue;
		AgPBRouteEntryCandidate entry;
		entry.index = i;
		entry.distance = distance;
		entries.AddToTail( entry );
	}
	entries.Sort( CompareRouteEntries );
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	const bool ducked = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	for ( int i = 0; i < entries.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( entries[i].index );
		if ( CanWalkToRouteStart( m_Ctx.pTrace, self, origin, node->origin,
		     ducked || NavigationRequiresCrouch( node->flags ), stepSize ) ) return entries[i].index;
	}
	return -1;
}

int CAgPB::FindZMRouteEntry() const
{
	if ( m_pInfo == NULL || m_Ctx.pTrace == NULL ) return -1;
	const bool swimming = GetNetVarInt( "movetype" ) == MOVETYPE_WALK && GetNetVarInt( "m_nWaterLevel" ) >= 2;
	const int flags = GetNetVarInt( "m_fFlags" );
	if ( !swimming && ( flags & FL_ONGROUND ) == 0 ) return -1;
	IServerNetworkable *network = m_pEdict != NULL && !m_pEdict->IsFree() && m_pEdict->GetUnknown() != NULL
		? m_pEdict->GetNetworkable() : NULL;
	IHandleEntity *self = network != NULL ? network->GetEntityHandle() : NULL;
	const Vector origin = m_pInfo->GetAbsOrigin();
	if ( self == NULL || !origin.IsValid() ) return -1;

	CAgPBWaypoints &waypoints = BotWaypoints();
	const int team = WaypointTeam();
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	int best = -1;
	float bestDistance = AgPB_ROUTE_PICK * AgPB_ROUTE_PICK;
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( i );
		if ( !waypoints.IsPassable( i, team ) || !node->origin.IsValid() ) continue;
		const float distance = ( node->origin - origin ).LengthSqr();
		if ( distance >= bestDistance ) continue;
		const bool crouch = ( flags & FL_DUCKING ) != 0 || NavigationRequiresCrouch( node->flags );
		const bool reachable = swimming
			? CanSwimToRouteStart( m_Ctx.pTrace, self, origin, node->origin, crouch )
			: CanWalkToRouteStart( m_Ctx.pTrace, self, origin, node->origin, crouch, stepSize );
		if ( !reachable ) continue;
		best = i;
		bestDistance = distance;
	}
	return best >= 0 ? best : FindZMRouteFallback();
}

bool CAgPB::FindRouteCandidate( int iGoalWaypoint, CUtlVector<int> &vecPath, char *error, size_t maxlen, int avoid,
	int allowedTransport, int requiredEntry, float *pathCost, bool infectionPath ) const
{
	vecPath.RemoveAll();
	const int ebotBotIndex = infectionPath ? m_iIndex - 1 : -1;
	CAgPBWaypoints &wp = BotWaypoints();
	if ( !IsValid() )
	{
		Q_strncpy( error, "bot is not valid (spawned yet?)", (int)maxlen );
		return false;
	}

	if ( m_pInfo == NULL )
	{
		Q_strncpy( error, "no player info", (int)maxlen );
		return false;
	}
	const int team = WaypointTeam();
	const bool swimming = GetNetVarInt( "movetype" ) == MOVETYPE_WALK &&
		GetNetVarInt( "m_nWaterLevel" ) >= 2;
	if ( !IsAlive() || ( !swimming && ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) )
	{
		Q_strncpy( error, "route entry requires a living, grounded or swimming T/CT player", (int)maxlen );
		return false;
	}
	if ( m_Ctx.pTrace == NULL )
	{
		Q_strncpy( error, "route entry requires IEngineTrace", (int)maxlen );
		return false;
	}

	if ( !wp.IsValid( iGoalWaypoint ) )
	{
		Q_snprintf( error, (int)maxlen, "invalid waypoint index %d (%d total)", iGoalWaypoint, wp.Count() );
		return false;
	}

	if ( !wp.IsPassable( iGoalWaypoint, team ) )
	{
		Q_snprintf( error, (int)maxlen, "waypoint #%d is not passable for team %d", iGoalWaypoint, team );
		return false;
	}
	const Vector vPos = m_pInfo->GetAbsOrigin();
	IServerNetworkable *network = m_pEdict != NULL && !m_pEdict->IsFree() && m_pEdict->GetUnknown() != NULL
		? m_pEdict->GetNetworkable() : NULL;
	IHandleEntity *self = network != NULL ? network->GetEntityHandle() : NULL;
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	if ( self == NULL || !vPos.IsValid() )
	{
		Q_strncpy( error, "route entry has no valid player handle or position", (int)maxlen );
		return false;
	}
	CUtlVector<AgPBRouteEntryCandidate> entries;
	const int carrier = SupportedTransportWaypoint();
	const bool helicopterWaitEntry = requiredEntry >= 0 && IsZEHelicopterWaitGoal( requiredEntry );
	for ( int i = 0; i < wp.Count(); ++i )
	{
		const AgPBPath *node = wp.Get( i );
		if ( ( requiredEntry >= 0 && i != requiredEntry ) || i == avoid ||
		     !wp.IsPassable( i, team ) || !node->origin.IsValid() )
			continue;
		const bool transport = ( node->flags & AgPB_WP_TRANSPORT ) != 0;
		if ( carrier >= 0 ? i != carrier : transport ) continue;
		Vector origin = node->origin;
		if ( transport && !AgPB_TransportAnchor( m_Ctx, i, origin ) ) continue;
		AgPBRouteEntryCandidate entry;
		entry.index = i;
		entry.distance = ( origin - vPos ).LengthSqr();
		if ( helicopterWaitEntry || entry.distance <= AgPB_ROUTE_PICK * AgPB_ROUTE_PICK )
			entries.AddToTail( entry );
	}
	entries.Sort( CompareRouteEntries );
	bool foundEntry = false;
	// A bot leaving a real low ceiling may still need its observed duck hull.
	// CAMP controls authored posture, not whether the native hull fits here.
	const bool enteringDucked = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	for ( int e = 0; e < entries.Count(); ++e )
	{
		const int i = entries[e].index;
		const AgPBPath *node = wp.Get( i );
		// A physically supported rider starts from the moving node. The
		// transport controller transitions from the actual deck position.
		if ( i == carrier )
		{
			foundEntry = true;
			wp.FindPath( i, iGoalWaypoint, vecPath, team, avoid, allowedTransport, ebotBotIndex, pathCost );
			break;
		}
		const bool crouch = NavigationRequiresCrouch( node->flags ) || enteringDucked;
		const bool reachable = swimming ? CanSwimToRouteStart( m_Ctx.pTrace, self, vPos, node->origin, crouch ) :
			( helicopterWaitEntry ? AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, vPos, node->origin, crouch, stepSize ) :
			  CanWalkToRouteStart( m_Ctx.pTrace, self, vPos, node->origin, crouch, stepSize ) );
		if ( !reachable )
			continue;
		if ( FallCheckRouteEntry( *node ) && !AgPB_HasGroundSupport( m_Ctx, vPos, node->origin ) )
			continue;
		foundEntry = true;
		if ( wp.FindPath( i, iGoalWaypoint, vecPath, team, avoid, allowedTransport, ebotBotIndex, pathCost ) )
		{
			if ( pathCost != NULL ) *pathCost += ( node->origin - vPos ).Length();
			break;
		}
	}
	if ( !foundEntry && carrier < 0 )
	{
		const int fallback = FindZMRouteFallback( avoid );
		if ( fallback >= 0 && ( requiredEntry < 0 || fallback == requiredEntry ) )
		{
			foundEntry = true;
			if ( wp.FindPath( fallback, iGoalWaypoint, vecPath, team, avoid, allowedTransport, ebotBotIndex, pathCost ) &&
			     pathCost != NULL ) *pathCost += ( wp.Get( fallback )->origin - vPos ).Length();
		}
	}
	if ( vecPath.Count() == 0 )
	{
		Q_snprintf( error, (int)maxlen, foundEntry ? "no path from a reachable entry to #%d" :
		            "no reachable route entry for goal #%d", iGoalWaypoint );
		return false;
	}

	// Query only. A local collision replan must inspect the graph candidate
	// before replacing the owned route, its index or collision episode.
	return true;
}

// ---------------------------------------------------------------------------
// 随机漫游（agpb_bot_roam）：EBot / SyPB 的"没目标就随便走"最小版
// ---------------------------------------------------------------------------

void CAgPB::SetRoam( bool bEnable )
{
	ResetTaskSystem( "roam" );
	m_bAutonomous = false;
	m_bRoam = bEnable;
	m_flNextRoamTime = 0.0f;

	// 关掉漫游时顺手把当前路线停掉，不然还剩半条路要走
	if ( !bEnable )
		ClearRoute();
}

/**
 * 随机挑一个可达路点走过去。
 *
 * 只挑 passable 的点（AVOID / 阵营不符等会被 IsWaypointPassable 挡掉），
 * 优先挑直线距离 >= AgPB_ROAM_MIN_DIST 的；A* 走不通就换一个。
 * 两轮都挑不到返回 false，Think 里会 1 秒后再试。
 */
bool CAgPB::StartRandomRoute()
{
	CAgPBWaypoints &wp = BotWaypoints();
	const int nCount = wp.Count();

	if ( nCount < 2 || !IsValid() || m_pInfo == NULL )
		return false;

	const Vector vPos = m_pInfo->GetAbsOrigin();
	const int iStart = wp.FindNearest( vPos, AgPB_ROUTE_PICK );
	const int team = AgPB_IsInfectionMode( AgPB_GameMode() ) ? WaypointTeam() : m_iTeam;

	if ( !wp.IsValid( iStart ) )
		return false;

	char szError[192];

	for ( int iPass = 0; iPass < 2; ++iPass )
	{
		const bool bPreferFar = ( iPass == 0 );

		for ( int iTry = 0; iTry < AgPB_ROAM_TRIES; ++iTry )
		{
			const int iGoal = RandomInt( 0, nCount - 1 );

			if ( iGoal == iStart || iGoal == m_iLastRoamGoal )
				continue;

			if ( !wp.IsPassable( iGoal, team ) )
				continue;

			const AgPBPath *pGoal = wp.Get( iGoal );

			if ( pGoal == NULL )
				continue;

			if ( bPreferFar )
			{
				if ( ( pGoal->origin - vPos ).Length2D() < AgPB_ROAM_MIN_DIST )
					continue;

				if ( IsRoamGoalCrowded( pGoal->origin, AgPB_ROAM_SPREAD ) )
					continue;
			}

			if ( BuildRoute( iGoal, szError, sizeof( szError ) ) )
			{
				m_iLastRoamGoal = iGoal;
				RouteReport( "roam: -> #%d (%d hop(s))", iGoal, RouteCount() - 1 );
				return true;
			}
		}
	}

	return false;
}

bool CAgPB::IsRoamGoalCrowded( const Vector &vGoal, float flRadius ) const
{
	CAgPBManager &bots = AgPB_Bots();

	for ( int i = 0; i < bots.Count(); ++i )
	{
		CAgPB *pOther = bots.Get( i );

		if ( pOther == NULL || pOther == this )
			continue;

		IPlayerInfo *pOtherInfo = pOther->PlayerInfo();

		if ( !pOther->IsAlive() )
			continue;

		// 已经有 bot 站在目标点附近
		if ( ( pOtherInfo->GetAbsOrigin() - vGoal ).Length2D() < flRadius )
			return true;

		// 或者已经有 bot 正朝那个点走
		if ( pOther->HasRoute() && pOther->RouteGoal() >= 0 )
		{
			const AgPBPath *pOtherGoal = BotWaypoints().Get( pOther->RouteGoal() );

			if ( pOtherGoal != NULL && ( pOtherGoal->origin - vGoal ).Length2D() < flRadius )
				return true;
		}
	}

	return false;
}

// SyPB keeps ladder navigation aimed at its authored destination and compares
// full 3D waypoint distances. CS-EBOT confirms the ladder movement-button path.
// Source's public movement code supplies only the physical command contract:
// LadderMove uses IN_FORWARD/BACK/LEFT/RIGHT, not forwardmove alone.
static void LadderCommand( CBotCmd &cmd, float pitch, float yaw, float forward, float side = 0.0f )
{
	cmd.viewangles.Init( pitch, yaw, 0.0f );
	cmd.forwardmove = forward; cmd.sidemove = side; cmd.upmove = 0.0f;
	cmd.buttons &= ~( IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT | IN_JUMP );
	if ( forward > 0.0f ) cmd.buttons |= IN_FORWARD;
	else if ( forward < 0.0f ) cmd.buttons |= IN_BACK;
	if ( side > 0.0f ) cmd.buttons |= IN_MOVERIGHT;
	else if ( side < 0.0f ) cmd.buttons |= IN_MOVELEFT;
}

bool CAgPB::RecoverLadderAttachment( CBotCmd &cmd, bool hadRoute, float now )
{
	if ( GetNetVarInt( "movetype", MOVETYPE_NONE ) != MOVETYPE_LADDER ||
	     !( m_bAutonomous || m_bRoam || HasRoute() || ( hadRoute && !m_bRouteArrived ) ) ||
	     AgPB_IsRoundFrozen() || ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) != 0 ) return false;

	// Source can attach before the authored entrance or retain the attachment
	// after a route is cancelled. With no ladder owner, jump off using the
	// engine's ladder normal. Resume the current task after returning to walk.
	LadderCommand( cmd, cmd.viewangles.x, cmd.viewangles.y, 0.0f );
	cmd.buttons &= ~( IN_ATTACK | IN_ATTACK2 | IN_RELOAD | IN_USE );
	cmd.weaponselect = 0;
	m_bPendingJumpLaunch = false;
	ResetPropAvoidance();
	if ( ( m_LastSubmittedCmd.buttons & IN_JUMP ) == 0 )
	{
		cmd.buttons |= IN_JUMP;
		ResetRouteProgress( now );
		RouteReport( "detaching from unowned ladder at waypoint #%d", RouteNode( m_iRouteIndex ) );
	}
	return true;
}

static float AuthoredLadderYaw( IEngineTrace *trace, IHandleEntity *self,
                               const Vector &low, const Vector &high, Vector inward, bool &faceFound )
{
	faceFound = false;
	inward.z = 0.0f;
	if ( inward.Length2DSqr() < 0.01f ) inward.Init( 1, 0, 0 );
	VectorNormalize( inward );
	// Read only: correct an oblique authored approach against the actual ladder
	// face. Neither NAV edges nor map coordinates are used. A point trace stays
	// outside the face even when the player's hull is already touching it.
	if ( trace != NULL )
	{
		Vector sample = ( low + high ) * 0.5f;
		sample.z += MIN( 32.0f, ( high.z - low.z ) * 0.25f );
		const Vector directions[] = { inward, Vector( 1, 0, 0 ), Vector( -1, 0, 0 ),
			Vector( 0, 1, 0 ), Vector( 0, -1, 0 ) };
		CAgPBRouteEntryFilter filter( trace, self );
		float nearest = 65.0f;
		for ( int i = 0; i < ARRAYSIZE( directions ); ++i )
		{
			Ray_t ray; ray.Init( sample, sample + directions[i] * 64.0f );
			trace_t hit;
			trace->TraceRay( ray, MASK_PLAYERSOLID & ~CONTENTS_PLAYERCLIP, &filter, &hit );
			// Slanted ladder sides provide a facing direction too. Ignore
			// floor- or ceiling-like caps when choosing the side to approach.
			if ( hit.startsolid || hit.allsolid || hit.fraction >= 1.0f ||
				( hit.contents & CONTENTS_LADDER ) == 0 || fabsf( hit.plane.normal.z ) >= 0.7f ) continue;
			const float distance = ( hit.endpos - sample ).Length();
			if ( distance >= nearest ) continue;
			nearest = distance;
			faceFound = true;
			inward = -hit.plane.normal; inward.z = 0.0f; VectorNormalize( inward );
		}
	}
	QAngle facing; VectorAngles( inward, facing );
	return facing.y;
}

bool CAgPB::UpdateLadderRoute( CGlobalVars *globals, CBotCmd &cmd )
{
	using namespace AgPBLadder;
	CAgPBWaypoints &wp = BotWaypoints();
	const AgPBPath *node = wp.Get( RouteNode( m_iRouteIndex ) );
	if ( node == NULL || m_pInfo == NULL ) return false;
	const Vector position = m_pInfo->GetAbsOrigin();
	const float now = globals->curtime;
	const int moveType = GetNetVarInt( "movetype", MOVETYPE_NONE );
	const bool onLadder = moveType == MOVETYPE_LADDER;
	const int playerFlags = GetNetVarInt( "m_fFlags" );
	const bool grounded = ( playerFlags & FL_ONGROUND ) != 0;
	if ( !m_Ladder.Active() )
	{
		int first = m_iRouteIndex, last = m_iRouteIndex;
		const bool earlyAttachment = ( node->flags & AgPB_WP_LADDER ) == 0;
		if ( earlyAttachment )
		{
			if ( !onLadder ) return false;
			const AgPBPath *entry = wp.Get( RouteNode( first + 1 ) );
			if ( entry == NULL || ( entry->flags & AgPB_WP_LADDER ) == 0 ) return false;
			const Vector delta = entry->origin - position;
			if ( !NearAttachedEntry( delta.x, delta.y, delta.z ) ) return false;
			++first;
			++last;
		}
		while ( first > 0 )
		{
			const AgPBPath *previous = wp.Get( RouteNode( first - 1 ) );
			if ( previous == NULL || ( previous->flags & AgPB_WP_LADDER ) == 0 ) break;
			--first;
		}
		while ( last + 1 < m_vecRoute.Count() )
		{
			const AgPBPath *next = wp.Get( RouteNode( last + 1 ) );
			if ( next == NULL || ( next->flags & AgPB_WP_LADDER ) == 0 ) break;
			++last;
		}
		const AgPBPath *start = wp.Get( RouteNode( first ) );
		const AgPBPath *end = wp.Get( RouteNode( last ) );
		const AgPBPath *firstApproach = wp.Get( RouteNode( first - 1 ) );
		bool jumpEntry = false;
		// The ladder controller can own a native jump into its first point.
		// Ballistic launches and any jump between ladder points keep their owner.
		for ( int i = MAX( 1, first ); i <= last; ++i )
		{
			unsigned int flags = 0;
			const int from = RouteNode( i - 1 ), to = RouteNode( i );
			wp.IsConnected( from, to, &flags );
			if ( ( flags & AgPB_PATH_JUMP ) == 0 ) continue;
			if ( i != first || flags != AgPB_PATH_JUMP || firstApproach == NULL ||
			     ( firstApproach->flags & ( AgPB_WP_LIFT | AgPB_WP_TRANSPORT | AgPB_WP_CROUCH ) ) != 0 ||
			     start == NULL || end == NULL || end->origin.z - start->origin.z < 4.0f ||
			     wp.JumpVelocity( from, to ) != vec3_origin ) return false;
			const Vector entryDelta = start->origin - firstApproach->origin;
			if ( !RaisedEntryGeometry( entryDelta.Length2D(), entryDelta.z,
				GetNetVarFloat( "m_flStepSize", 18.0f ), AgPB_JUMP_HEIGHT ) ) return false;
			jumpEntry = true;
		}
		if ( start == NULL || end == NULL || first == last || fabsf( end->origin.z - start->origin.z ) < 4.0f )
		{
			if ( earlyAttachment ) return false;
			RouteReport( "ladder route needs two authored LADDER endpoints at different heights - stopped" );
			ClearRoute(); LadderCommand( cmd, 0, cmd.viewangles.y, 0 );
			return true;
		}
		const bool ascending = end->origin.z > start->origin.z;
		const Vector low = ascending ? start->origin : end->origin;
		const Vector high = ascending ? end->origin : start->origin;
		const AgPBPath *lowerApproach = ascending ? firstApproach : wp.Get( RouteNode( last + 1 ) );
		const AgPBPath *upperExit = wp.Get( RouteNode( ascending ? last + 1 : first - 1 ) );
		Vector inward = lowerApproach != NULL ? low - lowerApproach->origin :
			( upperExit != NULL ? upperExit->origin - high : Vector( 0, 0, 0 ) );
		if ( inward.Length2DSqr() < 0.01f ) AngleVectors( QAngle( 0, cmd.viewangles.y, 0 ), &inward );
		IHandleEntity *self = m_pEdict->GetNetworkable()->GetEntityHandle();
		bool faceFound;
		const float faceYaw = AuthoredLadderYaw( m_Ctx.pTrace, self, low, high, inward, faceFound );
		if ( jumpEntry && !faceFound ) return false;
		Begin( m_Ladder, first, last, last + 1 < m_vecRoute.Count() ? last + 1 : -1,
			m_uRouteTaskToken, start->origin.z, end->origin.z, faceYaw, now, jumpEntry );
		if ( earlyAttachment )
		{
			m_iRouteIndex = first;
			node = start;
			m_bRouteLegAirborne = false;
			AgPBJump::Reset( m_JumpLaunch );
			ResetRouteProgress( now );
		}
		m_flRouteSettleSince = -1.0f;
		ResetPlayerAvoidance();
		RouteReport( "ladder begin direction=%s first=#%d last=#%d exit=#%d face=%.1f",
			ascending ? "up" : "down", RouteNode( first ), RouteNode( last ), RouteNode( m_Ladder.exit ), faceYaw );
	}
	if ( m_Ladder.owner != m_uRouteTaskToken || m_iRouteIndex < m_Ladder.first ||
		m_iRouteIndex > m_Ladder.last + 1 )
	{
		Reset( m_Ladder );
		return false;
	}
	const AgPBPath *entry = wp.Get( RouteNode( m_Ladder.first ) );
	const AgPBPath *end = wp.Get( RouteNode( m_Ladder.last ) );
	const AgPBPath *exit = wp.Get( RouteNode( m_Ladder.exit ) );
	if ( entry == NULL || end == NULL || !position.IsValid() )
	{
		RouteReport( "ladder route lost authored endpoints - stopped" );
		ClearRoute(); LadderCommand( cmd, 0, cmd.viewangles.y, 0 ); return true;
	}
	if ( onLadder )
	{
		m_Ladder.attached = true;
		if ( m_Ladder.stage == Stage::Approach )
		{
			SetStage( m_Ladder, Stage::Traverse, now );
			RouteReport( "ladder attached direction=%s", m_Ladder.ascending ? "up" : "down" );
		}
	}
	// Consume only authored ladder nodes and only at their actual vertical
	// level. The ordinary ground rule's 32-unit Z tolerance is unsuitable here.
	if ( m_iRouteIndex <= m_Ladder.last )
	{
		const Vector delta = node->origin - position;
		const bool reached = onLadder ? delta.Length2D() <= 32.0f &&
			HeightReached( m_Ladder.ascending, position.z, node->origin.z ) :
			m_iRouteIndex == m_Ladder.first &&
			CanAdvanceUnattachedEntry( m_Ladder.ascending, delta.x, delta.y, delta.z, m_Ladder.jumpEntry );
		if ( reached && m_iRouteIndex == m_Ladder.last && exit == NULL )
		{
			// A requested endpoint on the ladder can stop and hold without being
			// grounded. An ordinary ground goal still uses terminal feedback.
			LadderCommand( cmd, 0, m_Ladder.faceYaw, 0 );
			Vector velocity;
			if ( !ReadRouteVelocity( *this, velocity ) || velocity.Length() > 5.0f )
				m_flRouteSettleSince = -1.0f;
			else if ( m_flRouteSettleSince < 0.0f ) m_flRouteSettleSince = now;
			if ( m_flRouteSettleSince >= 0.0f && now - m_flRouteSettleSince >= AgPBTerminal::StableSeconds )
			{
				const int goal = m_iGoalWaypoint;
				RouteReport( "arrived at ladder waypoint #%d", goal );
				ClearRoute(); m_bRouteArrived = true; m_uRouteTaskToken = m_Tasks.Current().token;
			}
			return true;
		}
		if ( reached )
		{
			++m_iRouteIndex;
			m_flRouteSettleSince = -1.0f; m_bRouteLegAirborne = false;
			AgPBJump::Reset( m_JumpLaunch ); ResetRouteProgress( now );
			m_Ladder.bestDistance = -1.0f; m_Ladder.progressAt = now;
			if ( m_iRouteIndex > m_Ladder.last )
			{
				SetStage( m_Ladder, Stage::Dismount, now );
				RouteReport( "ladder dismount direction=%s exit=#%d", m_Ladder.ascending ? "up" : "down", RouteNode( m_Ladder.exit ) );
			}
		}
	}
	// A physical detach at the endpoint may precede its exact authored height
	// by a small step. Finish through the authored exit instead of remounting.
	if ( !onLadder && m_Ladder.attached && m_Ladder.stage == Stage::Traverse && exit != NULL &&
		HeightReached( m_Ladder.ascending, position.z, end->origin.z, 8.0f ) )
	{
		m_iRouteIndex = m_Ladder.exit;
		SetStage( m_Ladder, Stage::Dismount, now );
		ResetRouteProgress( now );
	}
	const Vector progressTarget = m_Ladder.stage == Stage::Dismount && exit != NULL ? exit->origin :
		( m_Ladder.stage == Stage::Approach && m_iRouteIndex == m_Ladder.first ? entry->origin : end->origin );
	Progress( m_Ladder, ( progressTarget - position ).Length(), now );
	if ( TimedOut( m_Ladder, now ) )
	{
		RouteReport( "ladder timeout stage=%s direction=%s node=#%d pos=(%.1f,%.1f,%.1f) - stopped",
			AgPBLadder::Name( m_Ladder.stage ), m_Ladder.ascending ? "up" : "down", RouteNode( m_iRouteIndex ),
			position.x, position.y, position.z );
		ClearRoute(); LadderCommand( cmd, 0, cmd.viewangles.y, 0 ); return true;
	}
	if ( m_Ladder.stage == Stage::Dismount && exit != NULL )
	{
		const int waterLevel = !m_Ladder.ascending && !onLadder && moveType == MOVETYPE_WALK
			? GetNetVarInt( "m_nWaterLevel" ) : 0;
		const bool swimExit = waterLevel >= 2 &&
			RoutePositionIsSwimmable( m_Ctx.pTrace, exit->origin, NavigationRequiresCrouch( exit->flags ) );
		if ( DismountFinished( m_Ladder.ascending, onLadder, grounded, waterLevel, swimExit ) )
		{
			RouteReport( "ladder detached %s; continuing to waypoint #%d",
				grounded ? "on ground" : "in water", RouteNode( m_Ladder.exit ) );
			Reset( m_Ladder ); ResetRouteProgress( now );
			LadderCommand( cmd, 0, cmd.viewangles.y, 0 ); return true;
		}
		Vector flat = exit->origin - position; flat.z = 0;
		QAngle toward( 0, m_Ladder.faceYaw, 0 );
		if ( flat.Length2DSqr() > 1.0f ) VectorAngles( flat, toward );
		LadderCommand( cmd, DismountPitch( m_Ladder.ascending, onLadder ), toward.y, 200.0f );
		return true;
	}
	if ( !onLadder )
	{
		Vector flat = entry->origin - position; flat.z = 0;
		QAngle toward( 0, m_Ladder.faceYaw, 0 );
		if ( m_iRouteIndex == m_Ladder.first && flat.Length2DSqr() > 4.0f ) VectorAngles( flat, toward );
		// The upward wish lifts Source's short attachment hull sweep away
		// from an ascending floor. Descending stays horizontal until attached.
		LadderCommand( cmd, MountPitch( m_Ladder.ascending ), toward.y, 200.0f );
		if ( m_Ladder.jumpEntry && !m_Ladder.jumpSubmitted && m_iRouteIndex == m_Ladder.first )
		{
			const AgPBPath *anchor = wp.Get( RouteNode( m_Ladder.first - 1 ) );
			const bool readyOnGround = grounded && moveType == MOVETYPE_WALK &&
				( playerFlags & FL_DUCKING ) == 0 && GetNetVarInt( "m_nWaterLevel" ) < 2;
			if ( anchor != NULL )
			{
				const Vector fromAnchor = position - anchor->origin;
				uintp support = (uintp)INVALID_EHANDLE_INDEX;
				if ( CanSubmitMountJump( m_Ladder, readyOnGround, ( m_LastSubmittedCmd.buttons & IN_JUMP ) != 0,
					fromAnchor.Length2D(), fromAnchor.z, flat.Length2D(), AngleDiff( toward.y, m_Ladder.faceYaw ) ) &&
				     GetNetVarHandleValue( "m_hGroundEntity", &support ) && NetVar_HandleIsValid( support ) )
				{
					cmd.buttons |= IN_JUMP;
					m_Ladder.jumpSubmitted = true;
					RouteReport( "ladder mount jump #%d -> #%d", RouteNode( m_Ladder.first - 1 ), RouteNode( m_Ladder.first ) );
				}
			}
		}
		return true;
	}
	const AgPBPath *target = wp.Get( RouteNode( m_iRouteIndex ) );
	Vector right; AngleVectors( QAngle( 0, m_Ladder.faceYaw, 0 ), NULL, &right, NULL );
	const float lateral = target != NULL ? DotProduct( target->origin - position, right ) : 0.0f;
	const Wish wish = TraverseWish( m_Ladder.ascending, lateral );
	LadderCommand( cmd, wish.pitch, m_Ladder.faceYaw, wish.forward, wish.side );
	return true;
}

bool CAgPB::UpdateRouteGroundSupport( CGlobalVars *globals, CBotCmd &cmd, const AgPBPath &node,
                                      const Vector &position, int playerFlags, unsigned int legFlags )
{
	const int from = RouteNode( m_iRouteIndex - 1 );
	const int to = RouteNode( m_iRouteIndex );
	const bool grounded = ( playerFlags & FL_ONGROUND ) != 0;
	const bool jump = ( legFlags & AgPB_PATH_JUMP ) != 0;
	if ( m_iFallCheckBlockedTick < 0 )
	{
		CAgPBWaypoints &wp = BotWaypoints();
		if ( from < 0 )
		{
			if ( AgPB_HasGroundSupport( m_Ctx, position, node.origin ) ) return false;
		}
		else
		{
			// On the first airborne frame, distinguish a submitted takeoff
			// from support that vanished before the bot could jump.
			const bool jumpAirborne = jump && ( m_bRouteLegAirborne ||
				( !grounded && ( m_LastSubmittedCmd.buttons & IN_JUMP ) != 0 ) );
			if ( wp.LinkHasGroundSupport( from, to, legFlags, jumpAirborne ) )
				return false;
			// A gap that opened behind this bot need not send it back across
			// the deck. Check the remaining segment only from real ground.
			const AgPBPath *start = wp.Get( from );
			if ( !jump && grounded && start != NULL &&
			     DotProduct( position - start->origin, node.origin - start->origin ) > 0.0f &&
			     AgPB_HasGroundSupport( m_Ctx, position, node.origin ) ) return false;
		}
		m_iFallCheckBlockedTick = globals->tickcount;
		RouteReport( "route aborted: FALLCHECK lost ground support #%d -> #%d; goal=#%d owner=%llu",
			from, to, m_iGoalWaypoint, (unsigned long long)m_uRouteTaskToken );
	}

	// An interrupted jump keeps its existing velocity and native gravity.
	// Release steering towards the missing landing while waiting for support.
	cmd.forwardmove = cmd.sidemove = cmd.upmove = 0.0f;
	cmd.buttons &= ~( IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT | IN_JUMP );
	m_vBlockedRouteWish.Init();
	ResetPropAvoidance();
	ResetPlayerAvoidance();
	// Ground flags can still describe the previous command when a brush is
	// removed this tick. Let movement update the player's support before
	// reporting that no usable route begins from a falling position. A bot
	// already in deep water may instead rejoin an authored swimming route.
	if ( GetNetVarInt( "m_nWaterLevel" ) < 2 &&
	     ( !grounded || ( m_iFallCheckBlockedTick == globals->tickcount &&
	       !CanWalkToTaskPosition( position, ( playerFlags & FL_DUCKING ) != 0 ) ) ) ) return true;

	const int goal = m_iGoalWaypoint;
	const int allowedTransport = m_iRouteAllowedTransport;
	const std::uint64_t owner = m_uRouteTaskToken;
	CUtlVector<int> candidate;
	char error[192];
	const bool infectionPath = owner != 0 && owner == m_ZM.task;
	if ( FindRouteCandidate( goal, candidate, error, sizeof( error ), -1, allowedTransport, -1, NULL, infectionPath ) )
	{
		AdoptRoute( goal, candidate );
		m_iRouteAllowedTransport = allowedTransport;
		m_uRouteTaskToken = owner;
		RouteReport( "FALLCHECK rebuilt route to #%d via #%d (%d hop(s), owner=%llu)",
			goal, candidate[0], candidate.Count() - 1, (unsigned long long)owner );
	}
	else
	{
		RouteReport( "FALLCHECK replan failed: %s - stopped", error );
		ClearRoute();
	}
	return true;
}

bool CAgPB::UpdateInfectionRouteDoor( CGlobalVars *globals, const Vector &position,
	const Vector &waypoint, const Vector &velocity, int waterLevel, bool waterExit, bool slowThink )
{
	const Vector mins = m_pInfo->GetPlayerMins(), maxs = m_pInfo->GetPlayerMaxs();
	float distance = 0.0f;
	const uintp door = AgPB_RouteDoor( m_Ctx, m_pEdict, position, waypoint, mins, maxs, waterExit, distance );
	if ( door != m_uRouteDoor )
	{
		if ( NetVar_HandleIsValid( door ) )
			RouteReport( "route door blocked: ent=%d from=#%d to=#%d owner=%llu water=%d distance=%.1f",
				NetVar_HandleEntry( door ), RouteNode( m_iRouteIndex - 1 ), RouteNode( m_iRouteIndex ),
				(unsigned long long)m_uRouteTaskToken, waterLevel, distance );
		else
			RouteReport( "route door clear: ent=%d node=#%d owner=%llu water=%d",
				NetVar_HandleEntry( m_uRouteDoor ), RouteNode( m_iRouteIndex ),
				(unsigned long long)m_uRouteTaskToken, waterLevel );
		m_uRouteDoor = door;
		m_flRouteDoorPauseUntil = 0.0f;
	}
	if ( !NetVar_HandleIsValid( door ) ) return false;

	// CS-EBOT 2333562 source/navigate.cpp DoWaypointNav: the nearby door
	// owns the obstruction, so do not spend the ordinary stuck budget.
	// Source brush pivots can sit deep inside the solid. Use the remaining
	// player-hull travel to the first collision for the 54-unit proximity.
	// ResetStuck / IgnoreCollisionShortly gives the current hop at least 7s.
	const float now = globals->curtime;
	bool resetStuck = distance < 54.0f && now >= m_flRouteDoorPauseUntil;
	const float maxSpeed = GetNetVarFloat( "m_flMaxspeed", AgPB_WALK_SPEED );
	const float lowSpeed = maxSpeed * 0.20f;
	if ( m_flRouteDoorCheckAt < now && velocity.Length2DSqr() < lowSpeed * lowSpeed )
	{
		m_flRouteDoorCheckAt = now + 3.0f;
		// CS-EBOT ssm/pause.cpp PauseReq rejects fully submerged players.
		if ( slowThink && waterLevel <= 2 )
		{
			m_flRouteDoorPauseUntil = now + 1.25f;
			resetStuck = true;
			RouteReport( "route door pause: ent=%d node=#%d owner=%llu water=%d",
				NetVar_HandleEntry( door ), RouteNode( m_iRouteIndex ),
				(unsigned long long)m_uRouteTaskToken, waterLevel );
		}
	}
	if ( waterLevel > 2 ) m_flRouteDoorPauseUntil = 0.0f;
	if ( resetStuck )
	{
		if ( now >= m_flRouteDoorReachUntil )
			RouteReport( "route door retain: ent=%d node=#%d owner=%llu water=%d distance=%.1f",
				NetVar_HandleEntry( door ), RouteNode( m_iRouteIndex ),
				(unsigned long long)m_uRouteTaskToken, waterLevel, distance );
		ResetRouteProgress( now );
		m_flRouteDoorReachUntil = now + 7.0f;
	}
	return now < m_flRouteDoorPauseUntil;
}

static void SwimRouteCommand( CBotCmd &cmd, const Vector &delta, const Vector &velocity,
                              bool exitWater, bool crouch, float interval, float maxSpeed )
{
	// SyPB/CS-EBOT steer from the full 3D delta in water. Keep the exit yaw
	// facing the bank so Source's waist-deep CheckWaterJump can see the ledge.
	const Vector direction = exitWater ? delta : delta - velocity * 0.2f;
	QAngle aim;
	VectorAngles( delta, aim );
	if ( crouch ) cmd.buttons |= IN_DUCK;
	if ( exitWater && delta.z > 4.0f )
	{
		cmd.viewangles.x = MAX( AgPBMovement::Pitch( aim.x ), -45.0f );
		if ( delta.Length2DSqr() > 4.0f )
		{
			cmd.viewangles.y = aim.y;
			cmd.forwardmove = AgPB_WALK_SPEED;
		}
		cmd.buttons |= IN_JUMP;
		return;
	}
	const float yaw = delta.Length2DSqr() > 64.0f ? aim.y : cmd.viewangles.y;
	const float pitch = clamp( AgPBMovement::Pitch( aim.x ), -35.0f, 35.0f );
	const AgPBMovement::View view = AgPBMovement::ApproachView(
		cmd.viewangles.x, cmd.viewangles.y, pitch, yaw, interval );
	cmd.viewangles.Init( clamp( view.pitch, -35.0f, 35.0f ), view.yaw, 0.0f );
	const float distance = direction.Length();
	const Vector wish = direction * ( distance > 0.0f ? MIN( 4.0f, AgPB_WALK_SPEED / distance ) : 0.0f );
	Vector forward, right;
	AngleVectors( cmd.viewangles, &forward, &right, NULL );
	cmd.forwardmove = ( wish.x * forward.x + wish.y * forward.y ) / forward.Length2DSqr();
	cmd.sidemove = wish.x * right.x + wish.y * right.y;
	const float rise = cmd.forwardmove * forward.z;
	// Source applies extra lift to upward forward movement. Remove that lift
	// from our vertical wish so the locomotion vector can hold the route depth.
	cmd.upmove = wish.z - rise - clamp( 2.0f * rise, 0.0f, MAX( 0.0f, maxSpeed ) );
	if ( wish.LengthSqr() < 0.01f )
		cmd.upmove = AgPB_SWIM_NEUTRAL;
}

void CAgPB::UpdateRoute( CGlobalVars *pGlobals, CBotCmd &cmd, bool infectionSlowThink )
{
	if ( !HasRoute() || m_pInfo == NULL )
		return;
	// A round's freeze time is not failed movement. Keep the requested route
	// and release attack until movement is enabled again.
	if ( AgPB_IsRoundFrozen() || ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) != 0 )
	{
		SuspendTaskActions( pGlobals->curtime );
		ResetPropAvoidance();
		return;
	}
	if ( UpdateBreakable( pGlobals, cmd ) ) return;
	if ( UpdateTransportRoute( pGlobals, cmd ) ) return;

	CAgPBWaypoints &wp = BotWaypoints();

	const int iNode = m_vecRoute[m_iRouteIndex];
	const AgPBPath *pNode = wp.Get( iNode );

	if ( pNode == NULL )
	{
		RouteReport( "route aborted: waypoint #%d no longer exists", iNode );
		ClearRoute();
		return;
	}
	const bool infectionMode = AgPB_IsInfectionMode( AgPB_GameMode() );
	if ( infectionMode && !wp.IsPassable( iNode, WaypointTeam() ) )
	{
		RouteReport( "route aborted: waypoint #%d unavailable for current ZR role", iNode );
		ClearRoute();
		return;
	}
	if ( UpdateLadderRoute( pGlobals, cmd ) ) { ResetPropAvoidance(); return; }

	// 这一段要不要跳 —— 看"上一点 -> 这一点"那条边的标志
	unsigned int uLegFlags = 0;
	const int iPrevious = RouteNode( m_iRouteIndex - 1 );
	const bool bConnected = iPrevious >= 0 && wp.IsConnected( iPrevious, iNode, &uLegFlags );

	const Vector vPos = m_pInfo->GetAbsOrigin();
	const Vector vDelta = pNode->origin - vPos;
	const float flDist2D = vDelta.Length2D();
	const bool bJumpLeg = ( uLegFlags & AgPB_PATH_JUMP ) != 0;
	AgPBJump::SetLeg( m_JumpLaunch, bJumpLeg ? iPrevious : -1, bJumpLeg ? iNode : -1 );
	unsigned int nextLegFlags = 0;
	const int iNext = RouteNode( m_iRouteIndex + 1 );
	const bool nextConnected = iNext >= 0 && wp.IsConnected( iNode, iNext, &nextLegFlags );
	const bool bTakeoff = nextConnected && ( nextLegFlags & AgPB_PATH_JUMP ) != 0;
	const bool bEntry = m_iRouteIndex == 0;
	const int playerFlags = GetNetVarInt( "m_fFlags" );
	const bool bGrounded = ( playerFlags & FL_ONGROUND ) != 0;
	const int routeMoveType = GetNetVarInt( "movetype", MOVETYPE_NONE );
	const int waterLevel = routeMoveType == MOVETYPE_WALK ? GetNetVarInt( "m_nWaterLevel" ) : 0;
	const bool swimming = waterLevel >= 2;
	const AgPBPath *pPrevious = wp.Get( iPrevious );
	const bool crouchInWater = NavigationRequiresCrouch( pNode->flags );
	const bool swimTarget = RoutePositionIsSwimmable( m_Ctx.pTrace, pNode->origin, crouchInWater );
	const bool waterExit = !swimTarget && ( swimming || ( !bGrounded && pPrevious != NULL &&
		RoutePositionIsSwimmable( m_Ctx.pTrace, pPrevious->origin, NavigationRequiresCrouch( pPrevious->flags ) ) ) );
	const bool checkGround = bEntry ? FallCheckRouteEntry( *pNode ) :
		bConnected && wp.RequiresGroundSupport( iPrevious, iNode, uLegFlags );
	if ( ( m_iFallCheckBlockedTick >= 0 || ( checkGround && routeMoveType == MOVETYPE_WALK ) ) &&
	     UpdateRouteGroundSupport( pGlobals, cmd, *pNode, vPos, playerFlags, uLegFlags ) ) return;
	if ( PlayerAvoidanceActive( pGlobals->curtime ) )
	{
		// The final player layer owns its bounded yield/replan cycle; a live
		// teammate must not consume the static-obstacle failure budget.
		m_flStuckCheckTime = pGlobals->curtime + AgPB_STUCK_WINDOW;
		m_flStuckRecoveryUntil = 0.0f;
	}
	const bool bTerminal = m_iRouteIndex + 1 == m_vecRoute.Count();
	// Arrive at the center before turning onto or away from a checked floor.
	// Otherwise a large waypoint radius can cut a corner off the authored line.
	const bool fallCheckAnchor = !bTerminal && !bEntry && !bTakeoff && !bJumpLeg &&
		routeMoveType == MOVETYPE_WALK && fabsf( vDelta.z ) < AgPB_ROUTE_ENTRY_TOLERANCE &&
		( pPrevious == NULL || ( pPrevious->flags & ( AgPB_WP_LADDER | AgPB_WP_LIFT ) ) == 0 ) &&
		( checkGround || ( nextConnected && wp.RequiresGroundSupport( iNode, iNext, nextLegFlags ) ) );
	const bool bTightIntermediate = fallCheckAnchor || AgPBTerminal::TightIntermediate( (float)pNode->radius,
		bTerminal, bEntry, bTakeoff, bJumpLeg,
		( pNode->flags & AgPB_WP_LADDER ) != 0 || routeMoveType == MOVETYPE_LADDER );
	const bool bTightControl = AgPBTerminal::TightIntermediateControl( bTightIntermediate,
		bGrounded, routeMoveType == MOVETYPE_WALK, vDelta.z );
	Vector velocity;
	if ( !ReadRouteVelocity( *this, velocity ) )
	{
		RouteReport( "route aborted: finite reflected velocity unavailable" );
		ClearRoute();
		return;
	}
	const AgPBPath *nextNode = wp.Get( iNext );
	bool runUp = false;
	if ( bTakeoff && bConnected && !bJumpLeg && ( uLegFlags & ( AgPB_PATH_DOUBLE | AgPB_PATH_VISIBLE ) ) == 0 &&
	     !swimTarget && !waterExit && routeMoveType == MOVETYPE_WALK && bGrounded &&
	     ( playerFlags & FL_DUCKING ) == 0 && flDist2D <= 72.0f && m_flStuckRecoveryUntil <= 0.0f &&
	     pPrevious != NULL && nextNode != NULL &&
	     ( ( pPrevious->flags | pNode->flags | nextNode->flags ) & ( AgPB_WP_LADDER | AgPB_WP_LIFT ) ) == 0 &&
	     !NavigationRequiresCrouch( pPrevious->flags ) && !NavigationRequiresCrouch( pNode->flags ) &&
	     !NavigationRequiresCrouch( nextNode->flags ) && wp.JumpVelocity( iNode, iNext ) == vec3_origin )
	{
		const Vector approach = pNode->origin - pPrevious->origin;
		const Vector jump = nextNode->origin - pNode->origin;
		runUp = AgPBJump::NativeRunUpAligned( { approach.x, approach.y, approach.z },
			{ jump.x, jump.y, jump.z }, { vDelta.x, vDelta.y, vDelta.z },
			{ velocity.x, velocity.y, velocity.z } ) &&
			AgPB_CanTraverseGround( m_Ctx, m_pEdict, vPos, pNode->origin, false,
				GetNetVarFloat( "m_flStepSize", 18.0f ) );
	}
	if ( !bGrounded ) m_bRouteLegAirborne = true;
	// Do not brake a jump in flight or cancel its takeoff. The final landing
	// must occur on the authored height before terminal feedback takes over.
	const bool bLandedJumpLeg = AgPBTerminal::LandedJump( bJumpLeg, m_bRouteLegAirborne, bGrounded, vDelta.z );
	const bool bTerminalControl = bTerminal && bGrounded && ( !bJumpLeg || bLandedJumpLeg );
	float terminalRadius = (float)pNode->radius;
	if ( bTerminalControl && IsZEHelicopterWaitGoal( iNode ) &&
	     AgPBTerminal::PositionInside( vDelta.x, vDelta.y, vDelta.z, terminalRadius, bGrounded ) &&
	     !AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, vPos, pNode->origin, crouchInWater || ( playerFlags & FL_DUCKING ) != 0,
		GetNetVarFloat( "m_flStepSize", 18.0f ) ) )
		terminalRadius = AgPBTerminal::MinRadius;
	// A jump's altitude changes are not progress towards its landing. Only
	// grounded distance reductions refresh the jump leg's movement budget.
	const float progressDistance = swimTarget || waterExit || ( pNode->flags & AgPB_WP_LADDER ) != 0
		? vDelta.Length() : flDist2D;
	if ( !bJumpLeg || bGrounded || swimming )
	{
		if ( m_flRouteProgressDistance < 0.0f )
			m_flRouteProgressDistance = progressDistance;
		else if ( m_flRouteProgressDistance - progressDistance >=
		          ( ( bTerminal || bTightControl || swimming ) ? 0.25f : AgPB_STUCK_MOVE ) )
		{
			m_flRouteProgressDistance = progressDistance;
			m_flStuckCheckTime = pGlobals->curtime + AgPB_STUCK_WINDOW;
			m_flStuckRecoveryUntil = 0.0f;
		}
	}
	bool bArrived = false;
	bool swimBraking = false;
	if ( swimming && swimTarget )
	{
		const float radius = bEntry && !bTerminal ? AgPB_ROUTE_ENTRY_TOLERANCE : MAX( (float)pNode->radius, 4.0f );
		bArrived = vDelta.LengthSqr() <= radius * radius;
		if ( bTerminal )
		{
			const float innerRadius = radius - 0.5f;
			swimBraking = vDelta.LengthSqr() <= innerRadius * innerRadius &&
				fabsf( vDelta.z ) <= AgPBTerminal::HeightTolerance - 0.5f;
			// Reserve one bounded braking window. Sustained low speed may
			// finish its stable window even if the travel deadline expires.
			if ( swimBraking && m_flStuckRecoveryUntil <= 0.0f )
				m_flStuckRecoveryUntil = pGlobals->curtime + AgPB_STUCK_RECOVERY;
			const bool stable = bArrived && fabsf( vDelta.z ) <= AgPBTerminal::HeightTolerance &&
				velocity.LengthSqr() <= AgPBTerminal::MaxStopSpeed * AgPBTerminal::MaxStopSpeed;
			if ( !stable ) m_flRouteSettleSince = -1.0f;
			else if ( m_flRouteSettleSince < 0.0f ) m_flRouteSettleSince = pGlobals->curtime;
			bArrived = stable && pGlobals->curtime - m_flRouteSettleSince >= AgPBTerminal::StableSeconds;
		}
	}
	else if ( bTerminal && !swimming && !swimTarget )
	{
		const bool stable = bTerminalControl &&
			AgPBTerminal::ControlPositionInside( vDelta.x, vDelta.y, vDelta.z, terminalRadius, bGrounded ) &&
			AgPBTerminal::CanSettle(
				vDelta.x, vDelta.y, vDelta.z, terminalRadius, bGrounded,
			velocity.x, velocity.y, velocity.z );
		if ( !stable ) m_flRouteSettleSince = -1.0f;
		else
		{
			if ( m_flRouteSettleSince < 0.0f ) m_flRouteSettleSince = pGlobals->curtime;
			bArrived = pGlobals->curtime - m_flRouteSettleSince >= AgPBTerminal::StableSeconds;
		}
	}
	else if ( !swimTarget && !waterExit )
		bArrived = RouteNodeReached( *pNode, vPos, velocity,
			bEntry, bTakeoff, bJumpLeg, bGrounded, pGlobals->interval_per_tick, bTightIntermediate );
	else
		m_flRouteSettleSince = -1.0f;

	if ( bArrived )
	{
		if ( bTakeoff && nextNode != NULL && ( nextNode->flags & AgPB_WP_HELICOPTER ) != 0 &&
		     wp.GetTransport( iNext ) != NULL )
			RouteReport( "helicopter boarding anchor #%d -> #%d feet=(%.2f %.2f %.2f) anchor=(%.2f %.2f %.2f)",
				iNode, iNext, vPos.x, vPos.y, vPos.z, pNode->origin.x, pNode->origin.y, pNode->origin.z );
		++m_iRouteIndex;
		// Reaching an adopted replan's entry anchor is not proof that its
		// obstacle was passed. Keep the bounded episode until actual clearance.
		if ( !m_PropAvoidance.active || !m_PropAvoidance.replanned ) ResetPropAvoidance();
		m_flRouteSettleSince = -1.0f;
		m_bRouteLegAirborne = false;
		m_flRouteDoorReachUntil = 0.0f;
		AgPBJump::Reset( m_JumpLaunch );
		ResetRouteProgress( pGlobals->curtime );

		if ( m_iRouteIndex >= m_vecRoute.Count() )
		{
			const int iGoal = m_iGoalWaypoint;

			RouteReport( "arrived at waypoint #%d (%d hop(s) walked)", iGoal, m_vecRoute.Count() - 1 );

			ClearRoute();
			m_bRouteArrived = true;
			m_uRouteTaskToken = m_Tasks.Current().token;

		}
		else if ( runUp )
		{
			// The precise anchor is already reached. Process the following
			// jump now so its floor checks and native jump input own this
			// command. An incoming jump cannot qualify for another run-up.
			UpdateRoute( pGlobals, cmd, infectionSlowThink );
		}

		return;
	}

	// A swimmer can briefly lose both waist-deep water and ground support
	// before clearing a door at the surface. An actual jump still owns its input.
	const bool doorApproach = bGrounded || swimming || ( waterExit && !bJumpLeg );
	const bool routeJumping = m_bPendingJumpLaunch || ( bJumpLeg && m_bRouteLegAirborne ) ||
		( playerFlags & FL_WATERJUMP ) != 0;
	if ( infectionMode && routeMoveType == MOVETYPE_WALK && doorApproach &&
	     UpdateInfectionRouteDoor( pGlobals, vPos, pNode->origin, velocity, waterLevel, waterExit,
		infectionSlowThink && !routeJumping ) && !routeJumping )
	{
		ResetPropAvoidance();
		if ( swimming )
		{
			// Source sinks with zero input. Pause horizontal steering only.
			SwimRouteCommand( cmd, Vector( 0, 0, vDelta.z ), Vector( 0, 0, velocity.z ), false, crouchInWater,
				pGlobals->interval_per_tick, GetNetVarFloat( "m_flMaxspeed", AgPB_WALK_SPEED ) );
		}
		else if ( ( playerFlags & FL_DUCKING ) != 0 || crouchInWater ) cmd.buttons |= IN_DUCK;
		return;
	}

	const float stuckCheckTime = MAX( m_flStuckCheckTime, m_flRouteDoorReachUntil );
	if ( swimming )
	{
		ResetPropAvoidance();
		const float deadline = MAX( stuckCheckTime, m_flStuckRecoveryUntil );
		if ( pGlobals->curtime >= deadline && m_flRouteSettleSince < 0.0f )
		{
			RouteReport( "swim route stalled at %.1f %.1f %.1f towards waypoint #%d "
				"(dist %.2f, dz %.2f, velocity %.2f %.2f %.2f) - stopped",
				vPos.x, vPos.y, vPos.z, iNode, progressDistance, vDelta.z, velocity.x, velocity.y, velocity.z );
			ClearRoute();
			return;
		}
		if ( swimBraking )
		{
			cmd.upmove = AgPB_SWIM_NEUTRAL;
			if ( crouchInWater ) cmd.buttons |= IN_DUCK;
			return;
		}
		SwimRouteCommand( cmd, vDelta, velocity, waterExit, crouchInWater,
			pGlobals->interval_per_tick, GetNetVarFloat( "m_flMaxspeed", AgPB_WALK_SPEED ) );
		return;
	}

	// 朝下一个点转（视角会跟随 CUserCmd，已实测，见 PROGRESS.md 问题 6）。
	// 只用水平方向算 yaw：爬梯子时目标在正上方，水平分量≈0，
	// 拿三维向量算出来的 yaw 会乱跳（机器人转头撞墙）；这时保持当前朝向。
	Vector vFlat( vDelta.x, vDelta.y, 0.0f );
	const bool smoothGroundView = bGrounded && !bJumpLeg && !bTakeoff &&
		( pNode->flags & AgPB_WP_LADDER ) == 0 && routeMoveType != MOVETYPE_LADDER;

	if ( vFlat.LengthSqr() > 1.0f )
	{
		QAngle angTo;
		VectorAngles( vFlat, angTo );
		if ( smoothGroundView )
		{
			// SyPB tracks view and movement angles independently. Keep the
			// manual route direction while turning the submitted view smoothly.
			const AgPBMovement::View view = AgPBMovement::ApproachView(
				GetNetVarFloat( "m_angEyeAngles[0]" ), GetNetVarFloat( "m_angEyeAngles[1]" ),
				0.0f, angTo.y, pGlobals->interval_per_tick );
			cmd.viewangles.Init( view.pitch, view.yaw, 0 );
		}
		else
		{
			cmd.viewangles.x = 0.0f;
			cmd.viewangles.y = angTo.y;
		}
	}
	else
	{
		cmd.viewangles.y = GetNetVarFloat( "m_angEyeAngles[1]", 0.0f );
	}

	// 前进（USP 跑速上限 250）
	cmd.forwardmove = AgPB_WALK_SPEED;
	if ( ( bEntry || ( bTakeoff && !runUp ) ) && !NavigationRequiresCrouch( pNode->flags ) &&
	     ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) == 0 )
	{
		// Very small wish speeds cannot overcome Source's stop-speed friction.
		// Keep a walking-speed floor; crouch movement is already slow enough.
		cmd.forwardmove = MIN( cmd.forwardmove, MAX( 100.0f, flDist2D * 4.0f ) );
	}

	if ( smoothGroundView && flDist2D > 0.01f )
	{
		const float speed = cmd.forwardmove;
		const AgPBMovement::LocalWish wish = AgPBMovement::WorldToLocal(
			vDelta.x * speed / flDist2D, vDelta.y * speed / flDist2D, cmd.viewangles.y );
		cmd.forwardmove = wish.forward; cmd.sidemove = wish.side;
	}

	// Align a completed jump on the ground without restarting it. A following
	// takeoff must reach the same precise 3D anchor used by route acceptance.
	// A tight ordinary ground anchor also brakes before handing off a turn;
	// it needs no terminal stable window and cannot brake a different-floor drop.
	if ( bTerminalControl || bLandedJumpLeg || bTightControl )
	{
		static ConVarRef acceleration( "sv_accelerate" );
		static ConVarRef friction( "sv_friction" );
		static ConVarRef stopSpeed( "sv_stopspeed" );
		const bool inside = AgPBTerminal::ControlApproachInside( vDelta.x, vDelta.y, vDelta.z,
			terminalRadius, bGrounded, bTerminal, bEntry, bTakeoff, bTightIntermediate );
		const AgPBTerminal::Wish wish = AgPBTerminal::ComputeWish( vDelta.x, vDelta.y,
			velocity.x, velocity.y, pGlobals->interval_per_tick,
			acceleration.IsValid() ? acceleration.GetFloat() : 5.0f,
			friction.IsValid() ? friction.GetFloat() : 4.0f,
			stopSpeed.IsValid() ? stopSpeed.GetFloat() : 100.0f, AgPB_WALK_SPEED, inside );
		Vector forward, right;
		AngleVectors( QAngle( 0, cmd.viewangles.y, 0 ), &forward, &right, NULL );
		const Vector worldWish( wish.x, wish.y, 0 );
		cmd.forwardmove = DotProduct( worldWish, forward );
		cmd.sidemove = DotProduct( worldWish, right );
	}

	// SyPB distinguishes passage crouch from the posture of a CAMP point.
	// Ordinary CROUCH applies while travelling; CAMP+CROUCH applies on hold.
	// Preserve the low-passage overlap when leaving an ordinary crouch node.
	const bool lowCeiling = bGrounded && ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0 &&
		!CanWalkToTaskPosition( vPos, false );
	bool bCrouch = NavigationRequiresCrouch( pNode->flags ) || lowCeiling;

	if ( !bCrouch && pPrevious != NULL && NavigationRequiresCrouch( pPrevious->flags ) )
	{
		if ( ( pPrevious->origin - vPos ).Length2D() < 64.0f )
			bCrouch = true;
	}

	const AgPBTerminal::RoutePosture posture = AgPBTerminal::ComputeRoutePosture(
		bCrouch, nextNode != NULL && NavigationRequiresCrouch( nextNode->flags ),
		bTakeoff, flDist2D, bJumpLeg, bLandedJumpLeg, bGrounded,
		m_flStuckRecoveryUntil > 0.0f );

	const bool beforeJump = bJumpLeg && !m_bRouteLegAirborne && !m_JumpLaunch.issued;
	if ( bGrounded && routeMoveType == MOVETYPE_WALK && !swimTarget && !waterExit &&
	     ( pNode->flags & ( AgPB_WP_LADDER | AgPB_WP_LIFT ) ) == 0 &&
	     !m_bPendingJumpLaunch && ( m_LastSubmittedCmd.buttons & IN_JUMP ) == 0 &&
	     ( !bJumpLeg || beforeJump ) && ( beforeJump || pGlobals->curtime >= m_flNextExplosiveProbe ) )
	{
		m_flNextExplosiveProbe = pGlobals->curtime + 0.15f;
		AgPBObstacle explosive;
		if ( InspectObstacle( explosive, -1, false, (uintp)INVALID_EHANDLE_INDEX, false, true ) &&
		     BeginBreakable( explosive, pGlobals->curtime, posture.crouch, true ) )
		{
			UpdateBreakable( pGlobals, cmd );
			return;
		}
	}

	// Local prop recovery owns only this ordinary grounded navigation wish.
	// Higher-priority actions, authored jumps/ladders and players are gated inside.
	if ( UpdatePropAvoidance( pGlobals, cmd, bJumpLeg, bTakeoff, posture.crouch ) ) return;

	// Source ZBot checks breakables before ordinary navigation is updated.
	// SyPB/CS-EBOT pause their current path while breaking. Keep our manual
	// route, and run this check before IN_JUMP as well as on ordinary legs.
	// Airborne crouch-jump remains owned by the game movement code.
	if ( bGrounded && ( pNode->flags & AgPB_WP_LADDER ) == 0 )
	{
		AgPBObstacle obstacle;
		InspectObstacle( obstacle, -1, m_flStuckRecoveryUntil > 0.0f,
		                 (uintp)INVALID_EHANDLE_INDEX, true );
		if ( BeginBreakable( obstacle, pGlobals->curtime, posture.crouch ) )
		{
			UpdateBreakable( pGlobals, cmd );
			return;
		}
	}

	// SyPB permits authored CROUCH and PATH_JUMP together. Preserve the
	// passage posture through takeoff/flight; Source selects the corresponding
	// native jump impulse. Without authored crouch, the engine still owns its
	// automatic bot crouch-jump. Do not force a standing launch or clear flags.
	if ( posture.jump ) cmd.buttons |= IN_JUMP;
	if ( posture.crouch ) cmd.buttons |= IN_DUCK;

	// Stuck recovery uses the wider near probe to catch small pushaway props.
	// Optional lookahead diagnostics are throttled and log only identity changes.
	if ( agpb_obstacle_debug.GetBool() && pGlobals != NULL && pGlobals->curtime >= m_flNextObstacleCheck )
	{
		AgPBObstacle obstacle;
		InspectObstacle( obstacle );
		if ( obstacle.found != m_bLastObstacleFound || obstacle.handle != m_uLastObstacleHandle )
			ReportObstacle( obstacle );
		m_bLastObstacleFound = obstacle.found;
		m_uLastObstacleHandle = obstacle.handle;
		m_flNextObstacleCheck = pGlobals->curtime + 0.25f;
	}

	if ( pGlobals->curtime >= stuckCheckTime )
	{
		if ( m_flStuckRecoveryUntil == 0.0f )
		{
			m_flStuckRecoveryUntil = pGlobals->curtime + AgPB_STUCK_RECOVERY;
			RouteReport( "no progress towards waypoint #%d; retaining goal #%d for a grounded obstacle check",
			             iNode, m_iGoalWaypoint );
		}
		cmd.buttons &= ~IN_JUMP;
		if ( bGrounded )
		{
			AgPBObstacle obstacle;
			InspectObstacle( obstacle, -1, true, (uintp)INVALID_EHANDLE_INDEX, true );
			if ( ( pNode->flags & AgPB_WP_LADDER ) == 0 &&
			     BeginBreakable( obstacle, pGlobals->curtime, posture.crouch ) )
			{
				UpdateBreakable( pGlobals, cmd );
				return;
			}
			// Only a traced teammate detour may replace this stopped command.
			if ( smoothGroundView && m_flRouteSettleSince < 0.0f &&
				m_uRouteTaskToken == m_Tasks.Current().token )
			{
				Vector forward, right;
				AngleVectors( QAngle( 0, cmd.viewangles.y, 0 ), &forward, &right, NULL );
				const Vector wish = forward * cmd.forwardmove + right * cmd.sidemove;
				if ( DotProduct( wish, vFlat ) > 0.0f ) m_vBlockedRouteWish = wish;
			}
			cmd.forwardmove = cmd.sidemove = cmd.upmove = 0.0f;
		}
		if ( pGlobals->curtime < m_flStuckRecoveryUntil )
			return;
		AgPBObstacle obstacle;
		InspectObstacle( obstacle, -1, true );
		ReportObstacle( obstacle );
		RouteReport( "stuck at %.0f %.0f %.0f: no progress towards waypoint #%d after bounded recovery (dist %.0f, hop %d/%d) - stopped",
		             vPos.x, vPos.y, vPos.z, iNode, flDist2D,
		             m_iRouteIndex, m_vecRoute.Count() - 1 );
		ClearRoute();
	}
	if ( HasRoute() && ( cmd.buttons & IN_JUMP ) != 0 && bJumpLeg )
	{
		const Vector authored = wp.JumpVelocity( RouteNode( m_iRouteIndex - 1 ), iNode );
		PrepareRouteJump( pGlobals, cmd, authored, vDelta );
	}
}

// ---------------------------------------------------------------------------
// CAgPBManager
// ---------------------------------------------------------------------------

static bool BotNameInUse( IServer *server, const char *name )
{
	if ( server == NULL )
		return false;
	for ( int i = 0; i < server->GetClientCount(); ++i )
	{
		const IClient *client = server->GetClient( i );
		if ( client != NULL && client->IsConnected() && V_stricmp( client->GetClientName(), name ) == 0 )
			return true;
	}
	return false;
}

static bool IsBotPoolName( char *name, int maxLength )
{
	const int length = V_StrTrim( name );
	// Keep the engine's stripped characters and diagnostic delimiters out of names.
	if ( length <= 0 || length > maxLength || name[0] == '#' || name[0] == ';' ||
	     ( name[0] == '/' && name[1] == '/' ) || V_strcspn( name, "%~\"\\:=" ) != length )
		return false;

	for ( const unsigned char *ch = reinterpret_cast<const unsigned char *>( name ); *ch; ++ch )
	{
		if ( *ch < 32 || *ch == 127 )
			return false;
	}
	return Q_UnicodeValidate( name ) && !Q_RemoveAllEvilCharacters( name );
}

// The name lexicon and unused-name policy follow SyPB (SyPB Team / HsK-Dev and
// Yet Another POD-Bot Development Team, GPL-3.0). See SyPB control.cpp / interface.cpp.
// Compare CS-EBOT's control.cpp, which additionally mutates names and can tag skill.
static bool SelectBotPoolName( IServer *server, char ( &name )[MAX_PLAYER_NAME_LENGTH] )
{
	if ( filesystem == NULL )
		return false;

	FileHandle_t file = filesystem->Open( "addons/AgPB/configs/names.cfg", "rb", "MOD" );
	if ( file == FILESYSTEM_INVALID_HANDLE )
		file = filesystem->Open( "addons/AgPB/configs/defaults/names.cfg", "rb", "MOD" );
	if ( file == FILESYSTEM_INVALID_HANDLE )
		return false;

	const unsigned int size = filesystem->Size( file );
	CUtlVector<char> data;
	if ( size > 0 && size <= 64 * 1024 )
		data.SetSize( static_cast<int>( size ) + 1 );
	const int read = data.Count() > 0 ? filesystem->Read( data.Base(), static_cast<int>( size ), file ) : 0;
	filesystem->Close( file );
	if ( read <= 0 || static_cast<unsigned int>( read ) != size )
		return false;

	const int maxLength = static_cast<int>( sizeof( name ) ) - 1;
	char *line = data.Base();
	char *const end = line + read;
	if ( read >= 3 && V_memcmp( line, "\xEF\xBB\xBF", 3 ) == 0 )
		line += 3;

	int available = 0;
	while ( line < end )
	{
		char *current = line;
		while ( line < end && *line != '\n' )
			++line;
		const int length = static_cast<int>( line - current );
		*line++ = '\0';
		if ( V_strlen( current ) != length || !IsBotPoolName( current, maxLength ) )
			continue;

		if ( BotNameInUse( server, current ) )
			continue;
		// Reservoir sampling keeps the choice random when only a few names remain.
		++available;
		if ( RandomInt( 1, available ) == 1 )
			V_strncpy( name, current, sizeof( name ) );
	}
	return available > 0;
}

CAgPBManager::CAgPBManager()
{
	m_uNextSerial = 1;
}

void CAgPBManager::Init( const BotEngineContext &ctx, CreateInterfaceFn pServerFactory )
{
	m_Ctx = ctx;

	// 关键：IBotManager 是 server.dll 通过 CreateInterface 暴露的
	// "BotManager001"（实现类为 CPluginBotManager），而不是引擎接口。
	if ( m_Ctx.pBotManager == NULL && pServerFactory != NULL )
	{
		m_Ctx.pBotManager = (IBotManager *)pServerFactory( INTERFACEVERSION_PLAYERBOTMANAGER, NULL );
	}
	if ( pServerFactory != NULL )
	{
		m_Ctx.pServerTools = (IServerTools *)pServerFactory( VSERVERTOOLS_INTERFACE_VERSION, NULL );
		m_Ctx.serverToolsNameLookup = m_Ctx.pServerTools != NULL;
		if ( m_Ctx.pServerTools == NULL )
			m_Ctx.pServerTools = (IServerTools *)pServerFactory( VSERVERTOOLS_INTERFACE_VERSION_2, NULL );
		if ( m_Ctx.pServerTools == NULL )
			m_Ctx.pServerTools = (IServerTools *)pServerFactory( VSERVERTOOLS_INTERFACE_VERSION_1, NULL );
		META_CONPRINTF( "[AgPB] read-only server tools: %s\n", m_Ctx.pServerTools != NULL ? "ok" : "MISSING" );
	}
}

void CAgPBManager::Shutdown()
{
	RemoveAll();

	m_Ctx = BotEngineContext();
}

int CAgPBManager::SelectTeam() const
{
	int counts[AgPB_TEAM_CT + 1] = {};
	if ( gpGlobals != NULL )
	{
		for ( int i = 1; i <= gpGlobals->maxClients; ++i )
		{
			edict_t *edict = m_Ctx.pEngine->PEntityOfEntIndex( i );
			if ( edict == NULL || edict->IsFree() )
				continue;
			IPlayerInfo *info = m_Ctx.pPlayerInfoManager->GetPlayerInfo( edict );
			if ( info == NULL || !info->IsConnected() )
				continue;
			const int team = info->GetTeamIndex();
			if ( team == AgPB_TEAM_T || team == AgPB_TEAM_CT )
				++counts[team];
		}
	}
	for ( int i = 0; i < m_Bots.Count(); ++i )
	{
		const CAgPB *bot = m_Bots[i];
		IPlayerInfo *info = bot->PlayerInfo();
		if ( info == NULL )
			continue;
		const int current = info->GetTeamIndex();
		const int desired = bot->DesiredTeam();
		if ( ( current != AgPB_TEAM_T && current != AgPB_TEAM_CT ) &&
		     ( desired == AgPB_TEAM_T || desired == AgPB_TEAM_CT ) )
			++counts[desired];
	}
	if ( counts[AgPB_TEAM_T] == counts[AgPB_TEAM_CT] )
		return RandomInt( AgPB_TEAM_T, AgPB_TEAM_CT );
	return counts[AgPB_TEAM_T] < counts[AgPB_TEAM_CT] ? AgPB_TEAM_T : AgPB_TEAM_CT;
}

CAgPB *CAgPBManager::Add( int team, char *error, size_t maxlen, const AgPBBotAddOptions &options )
{
	if ( !IsReady() )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "IBotManager ('%s') unavailable", INTERFACEVERSION_PLAYERBOTMANAGER );
		return NULL;
	}

	if ( team == 0 )
		team = SelectTeam();

	char szName[MAX_PLAYER_NAME_LENGTH];
	IServer *server = m_Ctx.pEngine->GetIServer();
	unsigned int serial = m_uNextSerial;
	if ( !SelectBotPoolName( server, szName ) )
	{
		V_snprintf( szName, sizeof( szName ), "AgPB_%02u", serial );
		while ( BotNameInUse( server, szName ) )
			V_snprintf( szName, sizeof( szName ), "AgPB_%02u", ++serial );
	}

	CAgPB *pBot = new CAgPB();
	if ( !pBot->Create( m_Ctx, szName, team, error, maxlen, options ) )
	{
		delete pBot;
		return NULL;
	}

	m_uNextSerial = serial + 1;
	m_Bots.AddToTail( pBot );

	return pBot;
}

int CAgPBManager::FreeClientSlots() const
{
	const IServer *server = m_Ctx.pEngine->GetIServer();
	if ( server == NULL || !server->IsActive() )
		return -1;

	// The engine count includes clients that are still connecting and all fake clients.
	const int slots = server->GetMaxClients() - server->GetNumClients();
	return MAX( 0, slots );
}

// Fill and population rules follow SyPB (CCNHsK-Dev and contributors, GPL-3.0).
static ConVar agpb_auto_players( "agpb_auto_players", "-1", FCVAR_GAMEDLL,
	"Maintain this total player count with AgPB bots. -1 disables; one slot stays open for joins.",
	true, -1.0f, false, 0.0f );
static ConVar agpb_join_after_player( "agpb_join_after_player", "1", FCVAR_GAMEDLL,
	"Wait for an active human before adding bots through agpb_auto_players." );

int CAgPBManager::FillServer( int team, int minSkill, int maxSkill, int personality, char *error, size_t maxlen )
{
	const bool defaultSkill = minSkill == -1 && maxSkill == -1;
	const char *failure = NULL;
	if ( !IsReady() )
		failure = "Bot manager unavailable";
	else if ( m_Fill.remaining > 0 )
		failure = "A server fill is already in progress";
	else if ( ( team != 0 && team != AgPB_TEAM_T && team != AgPB_TEAM_CT ) ||
	          ( !defaultSkill && ( minSkill < 1 || maxSkill > 100 || minSkill > maxSkill ) ) ||
	          personality < -1 || personality > 2 )
		failure = "Invalid fill team, skill range, or personality";

	const int slots = failure == NULL ? FreeClientSlots() : -1;
	if ( slots < 0 )
	{
		if ( error && maxlen )
			Q_snprintf( error, (int)maxlen, "%s", failure != NULL ? failure : "No active server" );
		return -1;
	}
	if ( slots == 0 )
		return 0;

	if ( team != 0 )
	{
		// Preserve the selected team across the game's round-start balancing.
		ConVarRef limitTeams( "mp_limitteams", true );
		ConVarRef autoBalance( "mp_autoteambalance", true );
		if ( limitTeams.IsValid() )
			limitTeams.SetValue( 0 );
		if ( autoBalance.IsValid() )
			autoBalance.SetValue( 0 );
	}

	m_Fill = { team, minSkill, maxSkill, personality, slots, 0.0f };
	return slots;
}

void CAgPBManager::UpdateFill( CGlobalVars *globals )
{
	if ( m_Fill.remaining == 0 || globals == NULL || globals->curtime < m_Fill.nextAddAt )
		return;

	const int slots = FreeClientSlots();
	if ( slots <= 0 )
	{
		m_Fill = {};
		if ( slots == 0 )
			META_CONPRINTF( "[AgPB] Server fill complete: no free client slots.\n" );
		return;
	}

	m_Fill.nextAddAt = globals->curtime + 0.18f;
	AgPBBotAddOptions options;
	if ( m_Fill.minSkill != -1 ) options.skill = RandomInt( m_Fill.minSkill, m_Fill.maxSkill );
	options.personality = m_Fill.personality;
	char error[256] = {};
	if ( Add( m_Fill.team, error, sizeof( error ), options ) == NULL )
	{
		m_Fill = {};
		META_CONPRINTF( "[AgPB] Server fill stopped: %s\n", error );
		return;
	}

	if ( m_Fill.remaining > 0 && --m_Fill.remaining == 0 )
		META_CONPRINTF( "[AgPB] Server fill complete.\n" );
}

void CAgPBManager::UpdateAutoPlayers( CGlobalVars *globals )
{
	const int target = agpb_auto_players.GetInt();
	if ( target < 0 || !IsReady() || m_Fill.remaining > 0 || globals->curtime < m_flNextAutoPlayersAt )
		return;
	IServer *server = m_Ctx.pEngine->GetIServer();
	if ( server == NULL || !server->IsActive() ) return;
	m_flNextAutoPlayersAt = globals->curtime + 0.18f;

	// The engine rejects a connection before the game DLL sees it if no slot is free.
	const int limit = MIN( target, MAX( 0, server->GetMaxClients() - 1 ) );
	const int occupied = server->GetNumClients();
	const int otherClients = MAX( 0, occupied - m_Bots.Count() );
	const int desired = MAX( 0, limit - otherClients );
	if ( m_Bots.Count() > desired )
	{
		const int largerTeam = SelectTeam() == AgPB_TEAM_T ? AgPB_TEAM_CT : AgPB_TEAM_T;
		for ( int i = m_Bots.Count() - 1; i >= 0; --i )
		{
			const CAgPB *bot = m_Bots[i];
			IPlayerInfo *info = bot->PlayerInfo();
			int team = info != NULL ? info->GetTeamIndex() : 0;
			if ( team != AgPB_TEAM_T && team != AgPB_TEAM_CT ) team = bot->DesiredTeam();
			if ( team != largerTeam ) continue;
			Remove( i );
			return;
		}
		Remove( m_Bots.Count() - 1 );
		return;
	}
	if ( m_Bots.Count() == desired || occupied >= limit ) return;
	if ( agpb_join_after_player.GetBool() )
	{
		bool activeHuman = false;
		for ( int i = 0; i < server->GetClientCount(); ++i )
		{
			const IClient *client = server->GetClient( i );
			if ( client != NULL && client->IsActive() && !client->IsFakeClient() && !client->IsHLTV() )
			{
				activeHuman = true;
				break;
			}
		}
		if ( !activeHuman ) return;
	}
	char error[256] = {};
	if ( Add( 0, error, sizeof( error ) ) == NULL )
	{
		META_CONPRINTF( "[AgPB] Auto fill could not add a bot: %s\n", error );
		m_flNextAutoPlayersAt = globals->curtime + 5.0f;
	}
}

bool CAgPBManager::Remove( int listIndex )
{
	if ( listIndex < 0 || listIndex >= m_Bots.Count() )
		return false;

	CAgPB *pBot = m_Bots[listIndex];
	pBot->Destroy();
	delete pBot;

	m_Bots.Remove( listIndex );
	return true;
}

void CAgPBManager::RemoveAll()
{
	m_Fill = {};
	m_flNextAutoPlayersAt = 0.0f;
	for ( int i = 0; i < m_Bots.Count(); ++i )
	{
		m_Bots[i]->Destroy();
		delete m_Bots[i];
	}

	m_Bots.RemoveAll();
}

void CAgPBManager::KickAll()
{
	agpb_auto_players.SetValue( -1 );
	RemoveAll();
}

void AgPB_EndRound( edict_t *client )
{
	CAgPBManager &bots = AgPB_Bots();
	const BotEngineContext &ctx = bots.EngineContext();
	IVEngineServer *engine = ctx.pEngine;
	if ( engine == NULL || client == NULL || client->IsFree() ) return;
	if ( engine->IsDedicatedServer() || engine->IndexOfEdict( client ) != 1 )
	{
		engine->ClientPrintf( client, "[AgPB] End Round is available to the listen host.\n" );
		return;
	}
	if ( !ctx.IsReady() || ctx.pHelpers == NULL )
	{
		engine->ClientPrintf( client, "[AgPB] End Round requires native client commands.\n" );
		return;
	}

	struct Target
	{
		int slot;
		int userid;
	};
	CUtlVector<Target> targets;
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *bot = bots.Get( i );
		if ( !bot->IsAlive() ) continue;
		const int userid = engine->GetPlayerUserId( bot->Edict() );
		if ( userid > 0 ) targets.AddToTail( { bot->Index(), userid } );
	}
	if ( targets.Count() == 0 )
	{
		engine->ClientPrintf( client, "[AgPB] No live AgPB bots to end the round.\n" );
		return;
	}

	int killed = 0;
	for ( int i = 0; i < targets.Count(); ++i )
	{
		// A player_death listener may change the roster during a native command.
		const Target &target = targets[i];
		edict_t *edict = engine->PEntityOfEntIndex( target.slot );
		if ( edict == NULL || edict->IsFree() || engine->GetPlayerUserId( edict ) != target.userid ) continue;
		IPlayerInfo *info = ctx.pPlayerInfoManager->GetPlayerInfo( edict );
		if ( info == NULL || !info->IsFakeClient() || AgPB_ReadNetVarInt( edict, "m_lifeState", -1 ) != LIFE_ALIVE ) continue;
		RunClientCommand( ctx.pHelpers, edict, "kill" );
		if ( edict->IsFree() || engine->GetPlayerUserId( edict ) != target.userid ) continue;
		// CS:CZS can retain one health point on a dead player.
		const int lifeState = AgPB_ReadNetVarInt( edict, "m_lifeState", -1 );
		if ( lifeState >= 0 && lifeState != LIFE_ALIVE ) ++killed;
	}

	char text[160];
	Q_snprintf( text, sizeof( text ), "[AgPB] End Round: %d of %d AgPB bots killed. The game rules decide when the round ends.\n",
		killed, targets.Count() );
	engine->ClientPrintf( client, text );
}

void CAgPBManager::RemoveByEdict( edict_t *pEdict )
{
	for ( int i = 0; i < m_Bots.Count(); ++i )
	{
		if ( m_Bots[i]->Edict() == pEdict )
		{
			// 玩家已经断开，不需要再 kick。
			delete m_Bots[i];
			m_Bots.Remove( i );
			return;
		}
	}
}

void CAgPBManager::ThinkAll( CGlobalVars *pGlobals )
{
	BotObjectives().Refresh( m_Ctx, pGlobals );
	for ( int i = 0; i < m_Bots.Count(); ++i )
	{
		m_Bots[i]->Think( pGlobals );
	}
}

void CAgPBManager::ResetAllTasks( const char *reason )
{
	for ( int i = 0; i < m_Bots.Count(); ++i ) m_Bots[i]->ResetTaskSystem( reason );
}

CAgPB *CAgPBManager::Get( int listIndex )
{
	if ( listIndex < 0 || listIndex >= m_Bots.Count() )
		return NULL;

	return m_Bots[listIndex];
}

// ---------------------------------------------------------------------------
// netvar 反射（M2）
// ---------------------------------------------------------------------------

CNetVarRegistry &BotNetVarRegistry()
{
	// 字段表来自引擎启动时静态构建的 SendTable，生命周期覆盖整个进程，
	// 所以缓存一次就够，不需要任何失效逻辑。
	static CNetVarRegistry s_Registry;
	return s_Registry;
}

void *CAgPB::NetVarBase() const
{
	return AgPB_EntityBase( m_pEdict );
}

const CNetVarTable *CAgPB::NetVarTable() const
{
	return AgPB_EntityNetVarTable( m_pEdict );
}

const BotNetVar *CAgPB::FindNetVar( const char *name ) const
{
	return AgPB_FindEntityNetVar( m_pEdict, name );
}

bool CAgPB::GetNetVarBool( const char *name, bool defaultValue ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL )
		return defaultValue;

	return NetVar_GetBool( pBase, *pVar );
}

int CAgPB::GetNetVarInt( const char *name, int defaultValue ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL )
		return defaultValue;

	return NetVar_GetInt( pBase, *pVar );
}

float CAgPB::GetNetVarFloat( const char *name, float defaultValue ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL )
		return defaultValue;

	return NetVar_GetFloat( pBase, *pVar );
}

Vector CAgPB::GetNetVarVector( const char *name ) const
{
	return AgPB_ReadNetVarVector( m_pEdict, name );
}

int CAgPB::GetNetVarArrayInt( const char *name, int index, int defaultValue ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL )
		return defaultValue;

	if ( pVar->type != DPT_Array || pVar->elementType == DPT_Float )
		return defaultValue;

	if ( index < 0 || index >= pVar->elements || pVar->stride <= 0 )
		return defaultValue;

	return NetVar_GetArrayInt( pBase, *pVar, index );
}

float CAgPB::GetNetVarArrayFloat( const char *name, int index, float defaultValue ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL )
		return defaultValue;

	if ( pVar->type != DPT_Array || pVar->elementType != DPT_Float )
		return defaultValue;

	if ( index < 0 || index >= pVar->elements || pVar->stride <= 0 )
		return defaultValue;

	return NetVar_GetArrayFloat( pBase, *pVar, index );
}

bool CAgPB::GetNetVarHandleValue( const char *name, uintp *pHandle ) const
{
	const BotNetVar *pVar = FindNetVar( name );
	void *pBase = NetVarBase();

	if ( pVar == NULL || pBase == NULL || pHandle == NULL )
		return false;

	// EHandle 在网络上就是 DPT_Int；数组（DPT_Array）不走这条路。
	// 不用 stride 做门禁：标量的 m_ElementStride 永远是 SIZEOF_IGNORE(-1)。
	if ( pVar->type != DPT_Int )
		return false;

	*pHandle = NetVar_ReadHandleRaw( pBase, *pVar );
	return true;
}

bool CAgPB::GetNetVarHandle( const char *name, int *pEntry, int *pSerial ) const
{
	uintp h = 0;

	if ( !GetNetVarHandleValue( name, &h ) )
		return false;

	if ( !NetVar_HandleIsValid( h ) )
		return false;

	if ( pEntry != NULL )
		*pEntry = NetVar_HandleEntry( h );

	if ( pSerial != NULL )
		*pSerial = NetVar_HandleSerial( h );

	return true;
}

edict_t *CAgPB::HandleToEdict( uintp handle ) const
{
	if ( m_Ctx.pEngine == NULL || !NetVar_HandleIsValid( handle ) )
		return NULL;

	const int entry = NetVar_HandleEntry( handle );

	if ( entry < 0 || entry >= MAX_EDICTS )
		return NULL;

	edict_t *pEdict = m_Ctx.pEngine->PEntityOfEntIndex( entry );
	if ( pEdict == NULL || pEdict->IsFree() || pEdict->GetUnknown() == NULL )
		return NULL;

	// 权威校验：拿引擎自己维护的 ref ehandle 整值比对。
	// 这同时验证了 entry 是否解对、以及内存里读到的值是否真是该实体的句柄。
	IServerNetworkable *pNet = pEdict->GetNetworkable();
	if ( pNet == NULL )
		return NULL;

	IHandleEntity *pHandleEntity = pNet->GetEntityHandle();
	if ( pHandleEntity == NULL )
		return NULL;

	if ( (uintp)pHandleEntity->GetRefEHandle().ToInt() != handle )
		return NULL;

	return pEdict;
}

bool CAgPB::SetNetVarFloat( const char *pszName, float flValue )
{
	// 走任意实体那套 API：bot 只是"实体"的一个特例（见 bot.h 的说明）
	const NetVarWriteResult result = AgPB_WriteNetVarFloat( m_pEdict, pszName, flValue );

	if ( result != NETVAR_WRITE_OK )
	{
		META_CONPRINTF( "[AgPB] %s: write %s refused (%s)\n",
		                m_Name, pszName, NetVarWriteResultName( result ) );
		return false;
	}

	return true;
}

bool CAgPB::SetNetVarInt( const char *pszName, int iValue )
{
	const NetVarWriteResult result = AgPB_WriteNetVarInt( m_pEdict, pszName, iValue );

	if ( result != NETVAR_WRITE_OK )
	{
		META_CONPRINTF( "[AgPB] %s: write %s refused (%s)\n",
		                m_Name, pszName, NetVarWriteResultName( result ) );
		return false;
	}

	return true;
}

bool CAgPB::SetNetVarVector( const char *pszName, const Vector &vValue )
{
	if ( pszName == NULL )
		return false;

	// 优先按 VECTORELEM 的三个元素写（m_vecVelocity 在表里就是 [0]/[1]/[2]）
	static const char *s_szIndex[3] = { "[0]", "[1]", "[2]" };

	char szName[96];

	const float *pValues = &vValue.x;
	bool bAllFound = true;

	for ( int i = 0; i < 3; ++i )
	{
		Q_snprintf( szName, sizeof( szName ), "%s%s", pszName, s_szIndex[i] );

		if ( AgPB_WriteNetVarFloat( m_pEdict, szName, pValues[i] ) != NETVAR_WRITE_OK )
		{
			bAllFound = false;
			break;
		}
	}

	if ( bAllFound )
		return true;

	// 退路：整条 Vector 字段（DPT_Vector）—— 内存里就是 3 个 float
	return ( AgPB_WriteNetVarVector( m_pEdict, pszName, vValue ) == NETVAR_WRITE_OK );
}

void CAgPB::SetVelocityOverride( const Vector &vVelocity )
{
	m_vVelOverride = vVelocity;
	m_bHasVelOverride = true;
}

const char *AgPB_EntityClassName( edict_t *pEdict )
{
	if ( pEdict == NULL || pEdict->IsFree() || pEdict->GetUnknown() == NULL )
		return NULL;

	IServerNetworkable *pNet = pEdict->GetNetworkable();
	if ( pNet == NULL || pNet->GetServerClass() == NULL )
		return NULL;

	return pNet->GetServerClass()->GetName();
}

// ---------------------------------------------------------------------------
// netvar 访问：任意实体（见 bot.h 的说明）
// ---------------------------------------------------------------------------

void CAgPBManager::ReportNamedObstacle( const char *name ) const
{
	if ( m_Ctx.pServerTools == NULL || m_Ctx.pGameEnts == NULL ) return;
	CBaseEntity *base = m_Ctx.pServerTools->FindEntityByName( NULL, name );
	edict_t *entity = base != NULL ? m_Ctx.pGameEnts->BaseEntityToEdict( base ) : NULL;
	if ( entity == NULL || entity->IsFree() )
	{
		META_CONPRINTF( "[AgPB] named obstacle not found: %s\n", name );
		return;
	}
	AgPBObstacle result;
	AgPB_ClassifyObstacle( m_Ctx, entity, result );
	char origin[128];
	origin[0] = '\0';
	m_Ctx.pServerTools->GetKeyValue( base, "origin", origin, sizeof( origin ) );
	META_CONPRINTF( "[AgPB] named obstacle: %s ent=%d model-index=%d origin=%s center=(%.1f %.1f %.1f) group=%d candidate=%s health=%d\n",
	                name, NetVar_HandleEntry( result.handle ), AgPB_ReadNetVarInt( entity, "m_nModelIndex", -1 ), origin,
	                result.center.x, result.center.y, result.center.z, result.collisionGroup,
	                result.breakableCandidate ? "yes" : "no", result.healthKnown ? result.health : -1 );
}

void *AgPB_EntityBase( edict_t *pEdict )
{
	if ( pEdict == NULL || pEdict->IsFree() )
		return NULL;

	IServerUnknown *pUnk = pEdict->GetUnknown();
	if ( pUnk == NULL )
		return NULL;

	// CBaseEntity*，公开头文件里只有前置声明，这里当不透明指针用。
	return (void *)pUnk->GetBaseEntity();
}

const CNetVarTable *AgPB_EntityNetVarTable( edict_t *pEdict )
{
	return BotNetVarRegistry().GetForEdict( pEdict );
}

const BotNetVar *AgPB_FindEntityNetVar( edict_t *pEdict, const char *pszName )
{
	if ( pszName == NULL )
		return NULL;

	const CNetVarTable *pTable = AgPB_EntityNetVarTable( pEdict );
	if ( pTable == NULL )
		return NULL;

	return pTable->Find( pszName );
}

NetVarWriteResult AgPB_WriteNetVarInt( edict_t *pEdict, const char *pszName, int iValue, int iElement )
{
	void *pBase = AgPB_EntityBase( pEdict );
	const BotNetVar *pVar = AgPB_FindEntityNetVar( pEdict, pszName );

	if ( pBase == NULL )
		return NETVAR_WRITE_NO_BASE;

	if ( pVar == NULL )
		return NETVAR_WRITE_NOT_FOUND;

	const NetVarWriteResult result = NetVar_WriteInt( pBase, *pVar, iValue, iElement );

	if ( result == NETVAR_WRITE_OK )
		NetVar_NotifyChanged( pEdict, pVar->offset );

	return result;
}

NetVarWriteResult AgPB_WriteNetVarFloat( edict_t *pEdict, const char *pszName, float flValue, int iElement )
{
	void *pBase = AgPB_EntityBase( pEdict );
	const BotNetVar *pVar = AgPB_FindEntityNetVar( pEdict, pszName );

	if ( pBase == NULL )
		return NETVAR_WRITE_NO_BASE;

	if ( pVar == NULL )
		return NETVAR_WRITE_NOT_FOUND;

	const NetVarWriteResult result = NetVar_WriteFloat( pBase, *pVar, flValue, iElement );

	if ( result == NETVAR_WRITE_OK )
		NetVar_NotifyChanged( pEdict, pVar->offset );

	return result;
}

NetVarWriteResult AgPB_WriteNetVarVector( edict_t *pEdict, const char *pszName, const Vector &vValue )
{
	void *pBase = AgPB_EntityBase( pEdict );
	const BotNetVar *pVar = AgPB_FindEntityNetVar( pEdict, pszName );

	if ( pBase == NULL )
		return NETVAR_WRITE_NO_BASE;

	if ( pVar == NULL )
		return NETVAR_WRITE_NOT_FOUND;

	const NetVarWriteResult result = NetVar_WriteVector( pBase, *pVar, vValue );

	if ( result == NETVAR_WRITE_OK )
		NetVar_NotifyChanged( pEdict, pVar->offset );

	return result;
}

int AgPB_ReadNetVarInt( edict_t *pEdict, const char *pszName, int iDefault )
{
	void *pBase = AgPB_EntityBase( pEdict );
	const BotNetVar *pVar = AgPB_FindEntityNetVar( pEdict, pszName );

	if ( pBase == NULL || pVar == NULL )
		return iDefault;

	return NetVar_GetInt( pBase, *pVar );
}

float AgPB_ReadNetVarFloat( edict_t *pEdict, const char *pszName, float flDefault )
{
	void *pBase = AgPB_EntityBase( pEdict );
	const BotNetVar *pVar = AgPB_FindEntityNetVar( pEdict, pszName );

	if ( pBase == NULL || pVar == NULL )
		return flDefault;

	return NetVar_GetFloat( pBase, *pVar );
}

Vector AgPB_ReadNetVarVector( edict_t *pEdict, const char *pszName )
{
	if ( pszName == NULL || pszName[0] == '\0' )
		return vec3_origin;

	void *pBase = AgPB_EntityBase( pEdict );
	const CNetVarTable *pTable = AgPB_EntityNetVarTable( pEdict );

	if ( pBase == NULL || pTable == NULL )
		return vec3_origin;

	const BotNetVar *pVar = pTable->Find( pszName );

	if ( pVar != NULL )
	{
		// VectorXY and scalar fields must not be read as three floats.
		if ( pVar->type != DPT_Vector )
			return vec3_origin;

		const Vector vValue = NetVar_GetVector( pBase, *pVar );
		return vValue.IsValid() ? vValue : vec3_origin;
	}

	// SENDINFO_VECTORELEM exposes velocity/view offset as three named floats.
	char szElementName[256];
	if ( Q_strlen( pszName ) > (int)sizeof( szElementName ) - 4 )
		return vec3_origin;

	const BotNetVar *pElements[3];
	for ( int i = 0; i < 3; ++i )
	{
		Q_snprintf( szElementName, sizeof( szElementName ), "%s[%d]", pszName, i );
		pElements[i] = pTable->Find( szElementName );
		if ( pElements[i] == NULL || pElements[i]->type != DPT_Float )
			return vec3_origin;
	}

	Vector vValue;
	for ( int i = 0; i < 3; ++i )
		vValue[i] = NetVar_GetFloat( pBase, *pElements[i] );

	return vValue.IsValid() ? vValue : vec3_origin;
}

uintp AgPB_RefEHandle( edict_t *pEdict )
{
	if ( pEdict == NULL || pEdict->IsFree() || pEdict->GetUnknown() == NULL )
		return (uintp)INVALID_EHANDLE_INDEX;

	IServerNetworkable *pNet = pEdict->GetNetworkable();
	if ( pNet == NULL )
		return (uintp)INVALID_EHANDLE_INDEX;

	IHandleEntity *pHandleEntity = pNet->GetEntityHandle();
	if ( pHandleEntity == NULL )
		return (uintp)INVALID_EHANDLE_INDEX;

	return (uintp)pHandleEntity->GetRefEHandle().ToInt();
}

void CAgPB::ResetPropAvoidance()
{
	AgPBPropAvoid::Reset( m_PropAvoidance );
	m_pszPropAvoidance = "idle";
}

static Vector PropPrediction( const Vector &wish, const Vector &velocity, float interval )
{
	Vector delta = wish * 0.2f;
	const float distance = delta.Length2D();
	if ( distance > 0.0001f && distance < AgPB_HULL_RADIUS ) delta *= AgPB_HULL_RADIUS / distance;
	delta += Vector( velocity.x, velocity.y, 0 ) * MIN( interval, 0.05f );
	return delta;
}

bool CAgPB::UpdatePropAvoidance( CGlobalVars *globals, CBotCmd &cmd,
                                bool jumpLeg, bool takeoff, bool crouch )
{
	using namespace AgPBPropAvoid;
	const AgPBTask &task = m_Tasks.Current();
	const int flags = GetNetVarInt( "m_fFlags" );
	const AgPBPath *node = BotWaypoints().Get( RouteNode( m_iRouteIndex ) );
	if ( globals == NULL || !IsAlive() || !HasRoute() || m_pInfo == NULL ||
		AgPB_GameMode() != AgPB_MODE_NORMAL || AgPB_IsRoundFrozen() ||
		( flags & ( FL_ONGROUND | FL_FROZEN ) ) != FL_ONGROUND ||
		GetNetVarInt( "movetype" ) != MOVETYPE_WALK || GetNetVarInt( "m_nWaterLevel" ) >= 2 ||
		m_uRouteTaskToken == 0 || m_uRouteTaskToken != task.token || node == NULL ||
		jumpLeg || takeoff || m_Ladder.Active() || ( node->flags & AgPB_WP_LADDER ) != 0 ||
		m_bPendingJumpLaunch || ( ( cmd.buttons | m_LastSubmittedCmd.buttons ) & IN_JUMP ) != 0 ||
		( cmd.buttons & ( IN_ATTACK | IN_ATTACK2 | IN_USE | IN_RELOAD ) ) != 0 ||
		NetVar_HandleIsValid( m_uCombatEnemy ) || m_bCombatRelease ||
		IsHoldingTaskPosition() || task.id == AgPBTaskId::DestroyBreakable ||
		( task.id == AgPBTaskId::DefuseBomb && GetNetVarInt( "m_bIsDefusing" ) != 0 ) ||
		( task.deadline > 0 && globals->curtime >= task.deadline ) ||
		PlayerAvoidanceActive( globals->curtime ) || cmd.weaponselect != 0 || cmd.upmove != 0 ||
		!IsFinite( globals->interval_per_tick ) || globals->interval_per_tick <= 0 ||
		!IsFinite( globals->frametime ) || globals->frametime <= 0 ||
		!IsFinite( cmd.viewangles.y ) || !IsFinite( cmd.forwardmove ) || !IsFinite( cmd.sidemove ) )
	{
		ResetPropAvoidance(); return false;
	}
	Vector forward, right, velocity;
	AngleVectors( QAngle( 0, cmd.viewangles.y, 0 ), &forward, &right, NULL );
	const Vector original = forward * cmd.forwardmove + right * cmd.sidemove;
	const Vector here = m_pInfo->GetAbsOrigin();
	if ( !original.IsValid() || original.Length2D() < 10 || !ReadRouteVelocity( *this, velocity ) ||
		DotProduct( original, node->origin - here ) <= 0 )
	{
		// In particular, terminal braking and stop commands cannot become a
		// side/back movement merely because a prop is close behind the player.
		ResetPropAvoidance(); return false;
	}
	Input input;
	input.now = globals->curtime; input.maxSpeed = MIN( GetNetVarFloat( "m_flMaxspeed", 250.0f ), 170.0f );
	input.goalDistance = ( node->origin - here ).Length2D();
	input.owner = m_uRouteTaskToken; input.goal = m_iGoalWaypoint;
	input.wish = Vec2( original.x, original.y ); input.permitted = true;
	if ( !Valid( input ) ) { ResetPropAvoidance(); return false; }
	const bool ducking = crouch || ( flags & FL_DUCKING ) != 0;
	const Vec2 initialWish = OriginalWish( input );
	const Vector prediction = PropPrediction( Vector( initialWish.x, initialWish.y, 0 ), velocity, globals->interval_per_tick );
	AgPBObstacle blocker;
	const bool propHit = AgPB_FindGroundProp( m_Ctx, m_pEdict, here, here + prediction, ducking, blocker );
	if ( ( blocker.found && Q_stricmp( blocker.kind, "player" ) == 0 ) ||
		( propHit && blocker.breakableCandidate ) )
	{
		// A live player belongs to the final player layer. A confirmed
		// destructible object belongs to the existing breakable task.
		ResetPropAvoidance(); return false;
	}
	if ( !propHit && !m_PropAvoidance.active ) { ResetPropAvoidance(); return false; }
	if ( !propHit && m_PropAvoidance.active )
	{
		AgPBObstacle retained;
		AgPB_ClassifyObstacle( m_Ctx, HandleToEdict( (uintp)m_PropAvoidance.blocker ), retained );
		if ( !retained.found || Q_stricmp( retained.kind, "physics-prop" ) != 0 || retained.breakableCandidate )
		{ ResetPropAvoidance(); return false; }
	}
	input.blockedByProp = propHit;
	input.blocker = propHit ? (std::uint64_t)blocker.handle : 0;
	input.forwardClear = AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, here + prediction,
		ducking, GetNetVarFloat( "m_flStepSize", 18.0f ) );
	// A cleared/displaced prop must not transfer its episode to a new wall/ledge.
	if ( !propHit && !input.forwardClear ) { ResetPropAvoidance(); return false; }
	const Vector away = here - blocker.center;
	input.preferredSide = DotProduct( away, right ) < 0 ? -1 : 1;
	Probes probes;
	const auto safe = [&]( int side, bool retreat ) {
		const Vec2 wish = CandidateWish( input, side, retreat );
		const Vector delta = PropPrediction( Vector( wish.x, wish.y, 0 ), velocity, globals->interval_per_tick );
		return AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, here + delta,
			ducking, GetNetVarFloat( "m_flStepSize", 18.0f ), propHit ? blocker.entity : NULL );
	};
	if ( NeedsProbes( m_PropAvoidance, input ) )
	{
		if ( ( node->flags & AgPB_WP_FALLRISK ) == 0 )
		{
			probes.right = safe( 1, false ); probes.left = safe( -1, false );
			probes.rightBack = safe( 1, true ); probes.leftBack = safe( -1, true );
		}
		probes.back = safe( 0, true );
	}
	const char *previous = m_pszPropAvoidance;
	const Output output = Step( m_PropAvoidance, input, probes );
	m_pszPropAvoidance = output.reason;
	if ( Q_strcmp( previous, output.reason ) != 0 && m_PropAvoidance.active )
		RouteReport( "prop recovery state=%s blocker=0x%llX owner=%llu goal=%d side=%d elapsed=%.3f",
			output.reason, (unsigned long long)m_PropAvoidance.blocker,
			(unsigned long long)m_uRouteTaskToken, m_iGoalWaypoint, m_PropAvoidance.side,
			input.now - m_PropAvoidance.started );
	if ( !output.active ) return false;
	// The exact duck hull was certified above; UpdateRoute returns before its
	// ordinary posture emission, so keep that same posture in this command.
	if ( ducking ) cmd.buttons |= IN_DUCK;
	// Side motion may temporarily increase goal distance. Its finite policy
	// budget replaces generic stuck time while keeping the same route/owner.
	m_flStuckCheckTime = input.now + AgPB_STUCK_WINDOW;
	m_flStuckRecoveryUntil = 0;
	cmd.forwardmove = cmd.sidemove = cmd.upmove = 0;
	if ( output.failed )
	{
		RouteReport( "prop recovery failed: no supported local passage within 6 seconds; blocker=0x%llX owner=%llu goal=%d - stopped",
			(unsigned long long)m_PropAvoidance.blocker, (unsigned long long)m_uRouteTaskToken, m_iGoalWaypoint );
		const bool agentOwned = m_AgentIntent.token != 0 && m_AgentIntent.token == m_uRouteTaskToken;
		ClearRoute(); m_bRoam = false;
		if ( agentOwned ) ClearAgentIntent( "route-failed" );
		else CompleteCurrentTask( "nonbreakable prop blocked navigation", true );
		return true;
	}
	if ( output.requestReplan )
	{
		const State continued = m_PropAvoidance;
		const int goal = m_iGoalWaypoint;
		const int allowedTransport = m_iRouteAllowedTransport;
		const std::uint64_t owner = m_uRouteTaskToken;
		CUtlVector<int> candidate;
		char error[192]; ++m_uPropAvoidanceReplans;
		const bool infectionPath = owner != 0 && owner == m_ZM.task;
		const bool rebuilt = FindRouteCandidate( goal, candidate, error, sizeof( error ), -1, allowedTransport, -1, NULL, infectionPath );
		const bool changed = rebuilt && HasAlternativeRoute( m_vecRoute.Base(), m_vecRoute.Count(),
			m_iRouteIndex, candidate.Base(), candidate.Count() );
		if ( changed )
		{
			ClearRoute();
			m_vecRoute = candidate; m_iRouteIndex = 0; m_iGoalWaypoint = goal;
			m_iRouteAllowedTransport = allowedTransport;
			m_uRouteTaskToken = owner; m_PropAvoidance = continued;
			ResetRouteProgress( input.now );
		}
		m_pszPropAvoidance = changed ? "prop-recomputed" : "prop-recompute-wait";
		RouteReport( "prop recovery recompute owner=%llu goal=%d count=%u result=%s path-changed=%d solved=0",
			(unsigned long long)owner, goal, m_uPropAvoidanceReplans,
			changed ? "alternative" : ( rebuilt ? "same-blocked-leg" : error ), changed ? 1 : 0 );
		return true; // Release this command without renewing the episode budget.
	}
	if ( Length( output.wish ) > 0.01f )
	{
		const Vector wish( output.wish.x, output.wish.y, 0 );
		// Recheck the selected exact vector before handing it to CUserCmd.
		if ( AgPB_CanTraverseGround( m_Ctx, m_pEdict, here,
			here + PropPrediction( wish, velocity, globals->interval_per_tick ), ducking,
			GetNetVarFloat( "m_flStepSize", 18.0f ), propHit ? blocker.entity : NULL ) )
		{
			const AgPBMovement::LocalWish local = AgPBMovement::WorldToLocal( wish.x, wish.y, cmd.viewangles.y );
			cmd.forwardmove = local.forward; cmd.sidemove = local.side;
		}
	}
	return true;
}

void CAgPB::ReportPropAvoidance() const
{
	RouteReport( "prop avoidance: policy=sypb_ebot_ground_props_v1 state=%s active=%d blocker=0x%llX owner=%llu goal=%d side=%d since=%.3f replanned=%d recomputes=%u",
		m_pszPropAvoidance, m_PropAvoidance.active ? 1 : 0, (unsigned long long)m_PropAvoidance.blocker,
		(unsigned long long)m_PropAvoidance.owner, m_PropAvoidance.goal, m_PropAvoidance.side,
		m_PropAvoidance.started, m_PropAvoidance.replanned ? 1 : 0, m_uPropAvoidanceReplans );
}
