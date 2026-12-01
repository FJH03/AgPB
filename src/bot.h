/**
 * AgPB - bot 生命周期与底层控制。
 *
 * 当前阶段：
 *   1. 用 IBotManager("BotManager001") 创建无 AI 假客户端
 *   2. 用 IBotController::RunPlayerMove() 逐 tick 注入 usercmd
 *   3. 队伍切换 / 出生（ChangeTeam + joinclass）
 *   4. netvar 反射（读实体网络字段）—— EBot 移植的 Entity 底座
 *
 * 输入生成（移动、瞄准、战斗）将由 EBot 移植过来的
 * control / navigate / combat 模块接管。
 *
 * 只依赖引擎对外暴露的虚接口，不需要特征码扫描，也不需要链接 server.dll。
 */

#ifndef _INCLUDE_AGPB_BOT_H_
#define _INCLUDE_AGPB_BOT_H_

#include <eiface.h>
#include <edict.h>
#include <interface.h>
#include <mathlib/vector.h>
#include <utlvector.h>
#include <game/server/iplayerinfo.h>
#include <engine/iserverplugin.h>
#include <engine/IEngineTrace.h>

#include "netvars.h"
#include "game_target.h"
#include "game_mode.h"
#include "tasks.h"
#include "local_planner.h"
#include "search_policy.h"
#include "combat_movement.h"
#include "jump_control.h"
#include "ladder_control.h"
#include "weapon_selection.h"
#include "purchase_policy.h"
#include "firing_policy.h"
#include "player_avoidance.h"
#include "prop_avoidance.h"
#include "bot_communication.h"
#include "waypoint.h"

class IServerTools;

/**
 * 引擎上下文：插件 Load() 时填一次，之后只读。
 */
struct BotEngineContext
{
	BotEngineContext()
	{
		pBotManager = NULL;
		pEngine = NULL;
		pPlayerInfoManager = NULL;
		pHelpers = NULL;
		pTrace = NULL;
		pGameEnts = NULL;
		pServerTools = NULL;
		serverToolsNameLookup = false;
	}

	IBotManager         *pBotManager;
	IVEngineServer      *pEngine;
	IPlayerInfoManager  *pPlayerInfoManager;
	IServerPluginHelpers *pHelpers;
	IEngineTrace        *pTrace;
	IServerGameEnts     *pGameEnts;
	IServerTools        *pServerTools; // Optional, read-only entity key queries.
	bool                 serverToolsNameLookup;

	bool IsReady() const
	{
		return pBotManager != NULL && pEngine != NULL && pPlayerInfoManager != NULL;
	}
};

struct AgPBObstacle;
struct AgPBPath;

struct AgPBBotAddOptions
{
	int skill = -1;       // -1 uses agpb_difficulty, 1–100 fixes the initial skill.
	int personality = -1; // -1 is random, then Normal, Rusher, Careful.
	int appearance = 0;   // 0 is native random, positive values are team-specific choices.
};

class CAgPB
{
public:
	CAgPB();

	bool Create( const BotEngineContext &ctx,
				 const char *name,
				 int team,
				 char *error,
				 size_t maxlen,
				 const AgPBBotAddOptions &options = AgPBBotAddOptions() );

	void Destroy();

	/** 每 tick 调用一次：处理入队/出生，并驱动引擎的命令链。 */
	void Think( CGlobalVars *pGlobals );

	/**
	 * 设置目标队伍并立即开始切换。
	 * 合法值：1 = 观察者，2 = T，3 = CT。
	 */
	bool SetTeam( int team );

	bool IsValid() const { return m_pEdict != NULL && m_pController != NULL; }
	bool IsAlive() const;

	edict_t *Edict() const { return m_pEdict; }
	const char *Name() const { return m_Name; }
	int Index() const { return m_iIndex; }
	int DesiredTeam() const { return m_iTeam; }
	IPlayerInfo *PlayerInfo() const { return m_pInfo; }
	bool RequestWeaponDrop( edict_t *client, bool c4 );

	// -----------------------------------------------------------------------
	// netvar 访问（M2）
	//
	// 字段表按 ServerClass 缓存，查找是线性扫描（单类约 300 条），
	// 够用；EBot 移植时会在自己的 Entity 层做一次缓存。
	// -----------------------------------------------------------------------

	/** 实体对象基址（CBaseEntity*），netvar 偏移相对它计算。 */
	void *NetVarBase() const;

	/** 本实体所属类的扁平化字段表；失败返回 NULL。 */
	const CNetVarTable *NetVarTable() const;

	/** 按名字查字段；找不到返回 NULL。 */
	const BotNetVar *FindNetVar( const char *name ) const;

	bool   GetNetVarBool( const char *name, bool defaultValue = false ) const;
	int    GetNetVarInt( const char *name, int defaultValue = 0 ) const;
	float  GetNetVarFloat( const char *name, float defaultValue = 0.0f ) const;
	Vector GetNetVarVector( const char *name ) const;

	/** size 超出 GetNumElements() 时返回 defaultValue。 */
	int    GetNetVarArrayInt( const char *name, int index, int defaultValue = 0 ) const;
	float  GetNetVarArrayFloat( const char *name, int index, float defaultValue = 0.0f ) const;

	/** 读 EHANDLE 字段的原始 8 字节值；字段不是 DPT_Int 标量时返回 false。 */
	bool GetNetVarHandleValue( const char *name, uintp *pHandle ) const;

	/** 便捷版：同时给出解包后的 entry / serial（仅用于显示与诊断）。 */
	bool GetNetVarHandle( const char *name, int *pEntry, int *pSerial ) const;

	// -----------------------------------------------------------------------
	// netvar 写入（**只对 bot 自己**，改的是引擎里的真成员）
	//
	// 注意：网络表示 != 内存表示 —— 1 字节成员（m_lifeState）和发送时位压缩的
	// 字段不能乱写。目前只开放确认过宽度的那几种，详见 netvars.h 的说明。
	// -----------------------------------------------------------------------

	bool SetNetVarFloat( const char *name, float flValue );
	bool SetNetVarInt( const char *name, int iValue );

	/** 写一个 Vector：优先按 name[0..2] 三个元素写，退路是整条 Vector 字段。 */
	bool SetNetVarVector( const char *name, const Vector &vValue );

	/**
	 * 【弹道跳/调试】下一 tick 直接把 `m_vecVelocity` 灌成这个值。
	 *
	 * 时序很关键：值会存在 bot 上，在 `Think()` 里**紧挨着 RunPlayerMove 之前**
	 * 写进引擎（这样引擎的 GroundMove/AirMove 会在这个速度基础上继续算：
	 * 摩擦、重力、CheckJumpButton 的 `+=` 冲量都作用在它之上），写完立刻清空。
	 */
	void SetVelocityOverride( const Vector &vVelocity );

	/**
	 * 句柄 -> edict_t*。
	 *
	 * 校验方式是拿 engine 自己为那个实体维护的 ref ehandle 做**整值比对**
	 * （`IHandleEntity::GetRefEHandle()`，ihandleentity.h:23 是公开接口）。
	 * 这样就不需要 `CBaseHandle::Get()`（那个要 `g_pEntityList` 全局），
	 * 也不需要猜 serial 的口径 —— 实测里 `edict_t::m_NetworkSerialNumber`
	 * 和句柄里的 serial 就**对不上**。
	 */
	edict_t *HandleToEdict( uintp handle ) const;

	// -----------------------------------------------------------------------
	// 最小导航（M3 验证用"会不会走路"）
	//
	// 不是 EBot 的 navigate/control 移植版，只做四件事：
	//   朝着路线上的下一个点转 yaw、forwardmove 前进、
	//   边带 PATH_JUMP 就按跳、点带 CROUCH 就按蹲，另外加一个卡住检测。
	// 目的是先用真实数据把"路点图 + ucmd 注入"这条链验证透。
	// -----------------------------------------------------------------------

	/** A* 出路线并开始走。失败时把原因写进 error。 */
	bool StartRoute( int iGoalWaypoint, char *error, size_t maxlen );

	/** 停止行走（清路线与输入）。 */
	void StopRoute();
	void SetAutonomous( bool enable );
	bool IsAutonomous() const { return m_bAutonomous; }
	void ResetTaskSystem( const char *reason = "reset" );
	// Valid high-level intentions own the goal; local execution handles its subactions.
	bool SetAgentIntent( bool camp, int waypoint, float ttl, char *error, size_t maxlen );
	void ClearAgentIntent( const char *reason = "cleared" );
	void ReportAgentIntent() const;
	void ReportTasks() const;
	void ReportLifecycle() const;
	void ReportClearance() const;
	void SetCombat( bool enable );
	bool IsCombatEnabled() const { return m_bCombatEnabled; }
	void ReportCombat() const;
	void ReportWeaponSelection() const;
	void ReportPurchases() const;
	void ReportSearch() const;
	void OnPerceptionEvent( edict_t *source, const Vector &eventOrigin, float now, float radius, float ttl );
	bool QueueChat( AgPBChat cue, edict_t *speaker, bool teamOnly, float now, const char *text );
	bool QueueIdleChat( float now );
	void ReportPendingChat( float now ) const;
	void ReleaseExternalChatDecision();
	const char *AcceptChatReply( std::uint64_t id, unsigned int map, unsigned int round,
		int userId, int botUserId, const char *text, float now );
	bool QueueRadioOrder( AgPBRadio order, edict_t *issuer, float now );
	bool FollowsRadioIssuer( uintp handle ) const;
	void SendRadio( AgPBRadio call, float now );
	bool SetSkill( int skill );
	bool SetDifficulty( int difficulty );
	int Skill() const { return m_iCombatSkill; }
	int Difficulty() const { return m_iCombatDifficulty; }

	/** 随机漫游：没路线时随机挑一个可达路点走过去，到了再挑下一个（EBot/SyPB 式"瞎逛"的最小版）。 */
	void SetRoam( bool bEnable );
	bool IsRoaming() const { return m_bRoam; }

	bool HasRoute() const { return m_vecRoute.Count() > 0; }
	int  RouteCount() const { return m_vecRoute.Count(); }
	int  RouteGoal() const { return m_iGoalWaypoint; }
	int  RouteIndex() const { return m_iRouteIndex; }
	int  RouteNode( int i ) const;
	int  SupportedTransportWaypoint() const;
	bool IsRidingTransport() const { return SupportedTransportWaypoint() >= 0; }
	bool DrivesTransportCommand( int tick ) const { return m_iTransportCommandTick == tick; }

	/** 行走过程的状态回显（服务器控制台）。 */
	void RouteReport( const char *pszFormat, ... ) const;

	/** ZBot-style read-only path inspection; explicit waypoint probes a single segment. */
	bool InspectObstacle( AgPBObstacle &result, int iWaypoint = -1, bool bStuck = false,
	                      uintp onlyHandle = (uintp)INVALID_EHANDLE_INDEX,
	                      bool breakableOnly = false, bool explosiveOnly = false ) const;
	void ReportObstacle( const AgPBObstacle &result ) const;
	/** Cheat-only loadout fixture; never used by AI weapon selection. */
	bool TestWeapon( const char *name, bool only );

private:
	void TryJoinTeam( float flCurTime );
	int WaypointTeam() const;

	/** 随机挑一个可达点开一条新路线（漫游用）。 */
	bool StartRandomRoute();

	/** 漫游选点用：这个目标点附近是不是已经有别的 bot（站着或正要去）。 */
	bool IsRoamGoalCrowded( const Vector &vGoal, float flRadius ) const;

	/** 每 tick 的"走路"部分：把路线翻译成 CUserCmd。 */
	void UpdateRoute( CGlobalVars *pGlobals, CBotCmd &cmd, bool infectionSlowThink = false );
	bool UpdateInfectionRouteDoor( CGlobalVars *globals, const Vector &position, const Vector &waypoint,
		const Vector &velocity, int waterLevel, bool waterExit, bool slowThink );
	bool UpdateTransportRoute( CGlobalVars *globals, CBotCmd &cmd );
	bool UpdateZEBoardingAvoidance( CGlobalVars *globals, CBotCmd &cmd, int entry, int carrier );
	bool HasCommittedTransportLeg( int carriedBy ) const;
	void TransportCommand( CBotCmd &cmd, const Vector &delta, float speed ) const;
	bool IsStandingOnTransport( uintp carrier ) const;
	void ReportTransport() const;
	bool UpdateLadderRoute( CGlobalVars *globals, CBotCmd &cmd );
	bool RecoverLadderAttachment( CBotCmd &cmd, bool hadRoute, float now );
	bool UpdateRouteGroundSupport( CGlobalVars *globals, CBotCmd &cmd, const AgPBPath &node,
	                               const Vector &position, int playerFlags, unsigned int legFlags );
	bool BuildRoute( int goal, char *error, size_t maxlen );
	bool FindRouteCandidate( int goal, CUtlVector<int> &path, char *error, size_t maxlen, int avoid = -1,
		int allowedTransport = AgPB_AnyTransport, int requiredEntry = -1, float *pathCost = NULL,
		bool infectionPath = false ) const;
	void AdoptRoute( int goal, const CUtlVector<int> &path );
	void ClearRoute();
	void UpdateTasks( CGlobalVars *globals, CBotCmd &cmd );
	void UpdateAgentIntent( CGlobalVars *globals );
	void PlanNormalTask( CGlobalVars *globals, bool urgentOnly = false );
	void RefreshTaskPlan( CGlobalVars *globals );
	bool PlanPlantedBombTask( CGlobalVars *globals, bool urgentOnly );
	bool PlanWeaponPickup( CGlobalVars *globals );
	void UpdateWeaponPickup( CGlobalVars *globals, CBotCmd &cmd );
	void UpdateRequestedWeaponDrop( CGlobalVars *globals, CBotCmd &cmd );
	void ResetWeaponPickup();
	void FinishWeaponPickup( const AgPBTask &task, bool failed );
	bool ReadWeaponPickupSlots( edict_t *(&slots)[2] ) const;
	bool CanSeekWeaponPickup( float now ) const;
	void ResetBombEscape();
	bool ExecuteObjectiveTask( CGlobalVars *globals, CBotCmd &cmd );
	bool NavigateTaskTo( const Vector &position, int preferredWaypoint, float interactionRange,
	                     CGlobalVars *globals, CBotCmd &cmd );
	void CompleteCurrentTask( const char *reason, bool failed = false );
	bool TaskAimAt( edict_t *target, const Vector &point, CBotCmd &cmd ) const;
	edict_t *FindOwnedWeapon( const char *classname ) const;
	void ResetTaskUse();
	void ResetAutonomy( float now );
	void UpdateAutonomyEmotions( float now );
	bool PlanAutonomousPatrol( CGlobalVars *globals );
	bool ShouldCampAtGoal( int waypoint, float now ) const;
	void RememberAutonomyGoal( int waypoint, float now );
	void UpdateIdleLook( CGlobalVars *globals, CBotCmd &cmd );
	void ResetSearch();
	void RememberVisibleEnemy( edict_t *target, const Vector &point, float now );
	bool PlanEnemyInvestigation( CGlobalVars *globals );
	bool UpdateEnemyInvestigation( CGlobalVars *globals, CBotCmd &cmd );
	bool UpdateEnemyMemoryLook( CGlobalVars *globals, CBotCmd &cmd );
	bool CanWalkToTaskPosition( const Vector &position, bool crouch ) const;
	bool CanCombatStep( const Vector &worldWish, bool crouch, float interval ) const;
	AgPBJump::Conditions JumpLaunchConditions( CGlobalVars *globals ) const;
	void PrepareRouteJump( CGlobalVars *globals, CBotCmd &cmd, const Vector &authored, const Vector &toward );
	bool ApplyJumpLaunch( CGlobalVars *globals, CBotCmd &cmd, float &previousMaxSpeed );
	int PickTaskWaypoint( const Vector &position, unsigned int requiredFlags = 0 ) const;
	void ResetRouteProgress( float now );
	void SuspendTaskActions( float now );
	bool IsHoldingTaskPosition() const;
	static bool NavigationRequiresCrouch( unsigned int flags );
	bool TaskRequiresCrouch() const;
	void ApplyTaskPosture( CBotCmd &cmd ) const;
	void ResetPropAvoidance();
	bool UpdatePropAvoidance( CGlobalVars *globals, CBotCmd &cmd, bool jumpLeg, bool takeoff, bool crouch );
	void ReportPropAvoidance() const;
	void ResetPlayerAvoidance();
	void UpdatePlayerAvoidance( CGlobalVars *globals, CBotCmd &cmd, const Vector &blockedWish );
	bool PlayerAvoidanceActive( float now ) const;
	IPlayerInfo *PlayerAvoidanceAlly( edict_t *other, int expectedUserId = 0 ) const;
	bool CanPlayerAvoidStep( const Vector &wish, bool crouch, float interval, edict_t *contact ) const;
	void ReportPlayerAvoidance() const;
	void InitializeCombatSkill( int skill = -1 );
	// agpb_nametag is sampled when the bot is created.
	bool m_bShowDifficultyTag = false;
	void UpdateDifficultyClanTag();
	void ResetWeaponSelection( const char *reason = "reset" );
	bool UpdateWeaponSelection( CGlobalVars *globals, CBotCmd &cmd, edict_t *visibleEnemy, float distance,
	                            bool jumpApproach = false );
	void UpdateSilencer( CGlobalVars *globals, CBotCmd &cmd );
	bool UpdateGrenadeThrow( CGlobalVars *globals, CBotCmd &cmd );
	bool PlanGrenadeThrow( CGlobalVars *globals, bool infection );
	void ResetGrenadeThrow();
	bool GrenadeLandingSafe( CGlobalVars *globals, const Vector &landing, float radius ) const;
	bool CoverGrenadeThreatHidden( edict_t *enemy ) const;
	void UpdateIdleWeaponZoom( CGlobalVars *globals, CBotCmd &cmd );
	enum class KnifeIntent { None, Spawn, Jump, Combat };
	KnifeIntent ChooseKnifeIntent( CGlobalVars *globals, const CBotCmd &cmd, bool enemyVisible,
	                              edict_t *enemy, edict_t *active );
	bool ShouldUseCombatKnife( edict_t *enemy, bool holdingKnife ) const;
	void BeginKnifeSpawn( float now );
	void UpdatePurchases( CGlobalVars *globals );
	void UpdateCommunication( CGlobalVars *globals );
	IPlayerInfo *RadioIssuerInfo( edict_t *issuer, const AgPBRadioIssuer &context ) const;
	AgPBRadio RadioStatus() const;
	void RespondToRadio( AgPBRadio call, const AgPBRadioIssuer &issuer, IPlayerInfo &source, float now );
	bool ChatScopeValid() const;
	bool CanIdleChat() const;
	void ExecuteRadioOrder( CGlobalVars *globals, CBotCmd &cmd );
	void ClearCombat( const char *reason = "reset" );
	bool UpdateCombat( CGlobalVars *globals, CBotCmd &cmd, Vector &blockedCombatWish );
	bool TryStartCover( CGlobalVars *globals, bool reloading, bool withdrawing = false );
	bool CanThrowFromCover( float now ) const;
	edict_t *CoverReloadWeapon() const;
	void UpdateCoverTask( CGlobalVars *globals, CBotCmd &cmd );
	void UpdateCoverFire( CGlobalVars *globals, CBotCmd &cmd, edict_t *enemy, int userId );
	void ResetZombieMode();
	void UpdateZombieMode( CGlobalVars *globals, CBotCmd &cmd );
	bool ZombieModeAimPoint( edict_t *target, Vector &point ) const;
	void UpdateZMCombat( CGlobalVars *globals, CBotCmd &cmd, edict_t *target, AgPBZRRole role );
	bool IsZMHoldingPosition() const;
	IPlayerInfo *ZMPlayer( edict_t *entity, AgPBZRRole role, int expectedUserId = 0 ) const;
	bool StartZMRoute( int goal, float now, bool camp, const Vector *escapeFrom = NULL );
	bool AdoptZMRoute( int goal, const CUtlVector<int> &path, float now, bool camp, bool retreat,
		int allowedTransport = AgPB_AnyTransport );
	bool PlanZEObjectiveRoute( float now, const Vector *threat );
	bool IsZEHelicopterWaitGoal( int waypoint ) const;
	float ZEHelicopterWaitRange( const AgPBPath &station ) const;
	void UpdateZEHelicopterWaitStand( CGlobalVars *globals, CBotCmd &cmd, const AgPBPath &station );
	bool PlanZMHuman( CGlobalVars *globals, const Vector *threat, bool retreat );
	struct ZMSighting;
	bool PlanZMZombie( float now, const ZMSighting *target, int targetWaypoint = -1 );
	bool PlanZEZombieSearch( float now );
	int ZMClientWaypoint( edict_t *entity, const Vector &position ) const;
	bool ZMGroundMove( const Vector &step, CBotCmd &cmd ) const;
	bool ZMThreatCanReach( edict_t *threat, const Vector &position ) const;
	int FindZMRouteEntry() const;
	int FindZMRouteFallback( int avoid = -1 ) const;
	void UpdateZMCombatOverlay( CGlobalVars *globals, CBotCmd &cmd, edict_t *target );
	void UpdateCombatMovement( CGlobalVars *globals, CBotCmd &cmd, edict_t *target,
	                           edict_t *weapon, bool fireIntent, bool reloadIntent, bool decisionTick,
	                           Vector &blockedCombatWish );
	bool CombatStrafeLogEnabled() const;
	void ReportCombatStrafe( CGlobalVars *globals, const CBotCmd &cmd, const Vector &start );
	void PauseCombatOwner( CGlobalVars *globals );
	void ObserveCombatShots();
	void TrackCombatWeapon( uintp weaponHandle, int clip );
	void AimAndFire( CGlobalVars *globals, CBotCmd &cmd, edict_t *target, const Vector &eye, Vector point,
	                 unsigned int visibility, edict_t *weapon, bool knife, int clip, int reserve, Vector *blockedCombatWish,
	                 bool infectionHuman = false );
	bool IsCombatEnemy( edict_t *target, int expectedUserId = 0 ) const;
	bool CombatAimPoint( edict_t *target, const Vector &eye, Vector &point, bool requireViewCone, unsigned int *visibility = NULL ) const;
	edict_t *CurrentCombatWeapon( uintp &handle, bool &knife, int &clip, int &reserve ) const;
	static AgPBWeaponSelect::Weapon ClassifyWeapon( edict_t *weapon );
	void ClearBreakable();
	int BreakableBrushHealthLimit() const;
	bool BeginBreakable( const AgPBObstacle &obstacle, float now, bool crouch, bool explosive = false );
	bool UpdateBreakable( CGlobalVars *pGlobals, CBotCmd &cmd );
	void FailBreakable( const char *reason );
	edict_t *SelectBreakableWeapon( CBotCmd &cmd, bool allowKnife, bool longRange = false ) const;

	char                 m_Name[64];
	edict_t             *m_pEdict;
	IBotController      *m_pController;
	IPlayerInfo         *m_pInfo;
	BotEngineContext     m_Ctx;

	int   m_iIndex;            // edict 索引
	int   m_iTeam;             // 目标队伍（1/2/3）
	int   m_iAppearance = 0;
	int   m_iCommandNumber;
	CBotCmd m_LastSubmittedCmd;
	unsigned int m_uSubmittedAttackCommands;
	int m_iLastSubmittedAttackTick;
	int   m_iObservedTeam;
	unsigned int m_uTaskResetCount;
	const char *m_pszTaskResetReason;
	bool  m_bClassRequested;   // 是否已经补发过 joinclass

	float m_flNextJoinAttempt;
	float m_flJoinDeadline;    // 小于 0 表示尚未开始计时

	// 【弹道跳】下一 tick 的 m_vecVelocity 覆盖值（写一次就清）
	Vector m_vVelOverride;
	bool   m_bHasVelOverride;

	// 最小导航的路線
	CUtlVector<int> m_vecRoute;
	int    m_iRouteIndex;
	int    m_iGoalWaypoint;
	int    m_iRouteAllowedTransport = AgPB_AnyTransport;
	float  m_flRouteProgressDistance;
	float  m_flStuckCheckTime;
	float  m_flStuckRecoveryUntil;
	uintp  m_uRouteDoor = (uintp)INVALID_EHANDLE_INDEX;
	float  m_flRouteDoorCheckAt = 0.0f;
	float  m_flRouteDoorPauseUntil = 0.0f;
	float  m_flRouteDoorReachUntil = 0.0f;
	Vector m_vBlockedRouteWish;
	bool   m_bRouteArrived;
	float  m_flRouteSettleSince;
	bool   m_bRouteLegAirborne;
	int    m_iFallCheckBlockedTick = -1;
	AgPBJump::State m_JumpLaunch;
	AgPBLadder::State m_Ladder;
	enum class TransportPhase { Approach, Boarding, Ride, RunUp, ToLedge, Disembarking };
	struct TransportRoute
	{
		TransportPhase phase = TransportPhase::Approach;
		int waypoint = -1;
		int transitExit = -1;
		unsigned int pendingTransitExits = 0;
		uintp carrier = (uintp)INVALID_EHANDLE_INDEX;
		float deadline = 0.0f;
		bool leftGround = false;
		bool backingUp = false;
		bool ledgeChecked = false;
		bool hasLedge = false;
		Vector ledge = Vector( 0, 0, 0 );
		Vector ledgeCarrierOrigin = Vector( 0, 0, 0 );
		const char *jumpProbe = "untried";
		float jumpSpeed = 0.0f;
		float jumpHitZ = 0.0f;
	} m_Transport;
	int m_iTransportCommandTick = -1;
	bool m_bPendingJumpLaunch = false;
	Vector m_vJumpLaunchVelocity = Vector( 0, 0, 0 );
	std::uint64_t m_uJumpLaunchOwner = 0;
	unsigned int m_uJumpLaunchCount = 0;
	int m_iLastJumpLaunchTick = -1;
	float  m_flNextObstacleCheck;
	float  m_flNextExplosiveProbe = 0.0f;
	uintp  m_uLastObstacleHandle;
	bool   m_bLastObstacleFound;
	uintp  m_uBreakHandle;
	uintp  m_uBreakWeapon;
	Vector m_vBreakHit;
	float  m_flBreakStarted, m_flBreakDeadline;
	float  m_flBreakNextAttack;
	int    m_iBreakBestHealth;
	int    m_iBreakClip;
	int    m_iBreakShots;
	int    m_iBreakNoDamageShots;
	bool   m_bBreakCrouch;
	bool   m_bBreakNear;
	bool   m_bBreakExplosive;
	bool   m_bBreakDurableBrush;
	bool   m_bBreakZombie = false;
	bool   m_bBreakRelease;
	bool   m_bBreakKnifePending;
	float  m_flBreakWeaponAttack;
	std::uint64_t m_uBreakTaskToken;
	AgPBTaskStack m_Tasks;
	AgPBLocalPlannerState m_Autonomy;
	AgPBSearch::State m_Search;
	bool m_bAutonomous;
	bool m_bWasAlive;
	std::uint64_t m_uObservedTaskToken;
	std::uint64_t m_uRouteTaskToken;
	float m_flNextTaskPlan;
	float m_flTaskActionStarted;
	float m_flNextTaskUse;
	uintp m_uLastTaskUseHandle;
	uintp m_uDeclinedObjectiveHandle;
	std::uint64_t m_uPickupActionToken = 0;
	float m_flPickupActionDeadline = 0.0f, m_flPickupNextSelectAt = 0.0f;
	bool m_bPickupDropIssued = false;
	bool m_bPickupEquipping = false;
	uintp m_uDeclinedPickupHandle = (uintp)INVALID_EHANDLE_INDEX;
	float m_flPickupRetryAfter = 0.0f;
	float m_flNextPickupScan = 0.0f;
	struct RequestedWeaponDrop
	{
		uintp requester = (uintp)INVALID_EHANDLE_INDEX;
		uintp weapon = (uintp)INVALID_EHANDLE_INDEX;
		float deadline = 0.0f;
		float nextSelect = 0.0f;
		bool c4 = false;
	} m_RequestedWeaponDrop;
	float m_flObjectiveRetryAfter;
	uintp m_uEscapeBombHandle;
	unsigned int m_uEscapeRoundEpoch;
	bool m_bEscapeCommitted;
	CUtlVector<int> m_vecEscapeFailedGoals;
	float m_flEscapeRetryAfter;
	float m_flNextEscapeReport;
	AgPBChatState m_Chat;
	AgPBRadioOrder m_PendingRadio;
	AgPBRadioOrder m_RadioOrder;
	AgPBRadioReply m_RadioReply;
	Vector m_vRadioPathTarget = Vector( 0, 0, 0 );
	float m_flNextRadio = 0.0f;

	enum class GrenadePhase { Idle, Prepare, Prime, Release };
	struct GrenadeThrow
	{
		GrenadePhase phase = GrenadePhase::Idle;
		uintp weapon = (uintp)INVALID_EHANDLE_INDEX, enemy = (uintp)INVALID_EHANDLE_INDEX;
		int userId = 0, ammoType = -1, ammoBefore = 0;
		float deadline = 0.0f, nextAim = 0.0f, safetyRadius = 0.0f, maxFlight = 0.0f;
		bool coverCrouch = false;
		bool nativeThrowQueued = false;
		Vector landing = Vector( 0, 0, 0 );
		QAngle aim = QAngle( 0, 0, 0 );
	};
	GrenadeThrow m_Grenade;
	float m_flNextGrenadeCheck = 0.0f, m_flGrenadeRetryUntil = 0.0f;
	unsigned int m_uConfirmedGrenades = 0;
	const char *m_pszGrenadeState = "idle";

	struct ZMSighting
	{
		uintp handle = (uintp)INVALID_EHANDLE_INDEX;
		int userId = 0;
		Vector origin = Vector( 0, 0, 0 );
		float seenAt = -1.0f;
	};
	struct ZMState
	{
		AgPBZRRole role = AgPBZRRole::Unknown;
		ZMSighting sight;
		ZMSighting pursuit;
		std::uint64_t task = 0;
		int goal = -1, blockedGoal = -1;
		float scanAt = 0.0f, planAt = 0.0f, blockedUntil = 0.0f;
		float threatCheckAt = 0.0f, checkedThreatDistance = 0.0f;
		uintp checkedThreat = (uintp)INVALID_EHANDLE_INDEX;
		float sweepAt = 0.0f, sweepYaw = 0.0f;
		float knifeTravelCheckAt = 0.0f, knifeSwingAt = -1.0f;
		bool knifeTravel = false;
		bool campGoal = false, retreating = false, holding = false, pursuing = false, reachableThreat = false;
		bool enemyVisible = false;
		uintp ignoredBreakHandle = (uintp)INVALID_EHANDLE_INDEX;
		int escapeTransport = -1, escapeCheckpoint = -1, escapeObjective = -1;
		int escapeLocalGoal = -1;
		CUtlVector<int> escapeDepartures, escapeCrossings;
		bool escaping = false, escapeWaiting = false, escaped = false, escapeLocalChosen = false;
		bool helicopterWaitStandChosen = false;
		Vector helicopterWaitStand = Vector( 0, 0, 0 );
	};
	ZMState m_ZM;

	struct AgentIntentState
	{
		std::uint64_t token = 0;
		unsigned int mapSerial = 0;
		unsigned int roundEpoch = 0;
		int waypoint = -1;
		int team = 0;
		float deadline = 0.0f;
		bool camp = false;
		bool arrived = false;
		char reason[96] = "none";
	};
	AgentIntentState m_AgentIntent;

	// Combat is a command overlay; it never replaces the route/task owner.
	float m_flNextCoverAt = 0.0f, m_flCoverReachedAt = 0.0f;
	int m_iCoverEnemyUserId = 0;
	uintp m_uCoverReloadWeapon = (uintp)INVALID_EHANDLE_INDEX;
	int m_iCoverReloadClip = -1;
	int m_iCombatSkill = 80;
	int m_iCombatDifficulty = 3;
	float m_flCombatIdealReaction = 0.1f;
	float m_flCombatActualReaction = 0.1f;
	float m_flCombatReactionLastTime = -1.0f;
	float m_flCombatReactionNextAt = 0.0f;
	float m_flCombatSurpriseUntil;
	float m_flCombatRearCheckAt;
	float m_flCombatFirePause;
	float m_flNextBurstRequest = 0.0f;
	float m_flCombatZoomCheckAt = -1.0f;
	Vector m_vCombatAimDeviation;
	bool m_bCombatPerfectAim;
	bool m_bCombatEnabled;
	uintp m_uCombatEnemy;
	uintp m_uCombatWeapon;
	int m_iCombatEnemyUserId;
	int m_iCombatLastClip;
	std::uint64_t m_uCombatOwnerToken = 0;
	float m_flCombatLastTime;
	float m_flCombatAimError;
	bool m_bCombatRelease;
	unsigned int m_uCombatAttackCommands;
	unsigned int m_uCombatConfirmedShots;
	const char *m_pszCombatState;
	AgPBCombatMove::State m_CombatMovement;
	AgPBCombatMove::Output m_CombatMovePlan;
	bool m_bCombatMovePlanValid = false;
	bool m_bCombatSniperStop = false;
	AgPBFiring::State m_CombatFire;
	const char *m_pszCombatFire = "idle";
	bool m_bCombatFireHold = false;
	const char *m_pszCombatMotion = "idle";
	float m_flCombatMoveForward = 0.0f, m_flCombatMoveSide = 0.0f;
	float m_flCombatMoveDistance = 0.0f, m_flCombatMoveSpeed = 0.0f;
	bool m_bCombatMoveBlocked = false;
	int m_iCombatMoveTick = -1;
	Vector m_vCombatMoveRight;
	float m_flCombatMovePolicySide = 0.0f, m_flCombatMoveSafeSide = 0.0f;
	const char *m_pszCombatMoveFilter = "none";
	const char *m_pszCombatStrafeLogPhase = "";
	float m_flCombatStrafeLogAt = -1.0f;
	bool m_bCombatDuckWanted = false;
	float m_flCombatEyeZ = -1.0f, m_flCombatEyeStableSince = 0.0f;
	AgPBWeaponSelect::State m_WeaponSelection;
	std::uint64_t m_uIdleReloadKey = 0;
	bool m_bPrefersSilencer = false;
	int m_iSilencerCheckTick = -1;
	float m_flIdleReloadDeadline = 0.0f;
	float m_flIdleReloadRetryAt = 0.0f;
	bool m_bCombatReloadRequested = false;
	unsigned int m_uKnifeSpawnRound = 0;
	float m_flKnifeSpawnAt = -1.0f;
	bool m_bKnifeSpawnChecked = false;
	bool m_bKnifeSpawnTravel = false;
	int m_iKnifeJumpFrom = -1, m_iKnifeJumpTo = -1;
	std::uint64_t m_uKnifeJumpOwner = 0;
	AgPBPurchaseState m_Purchases;
	AgPBPropAvoid::State m_PropAvoidance;
	const char *m_pszPropAvoidance = "idle";
	unsigned int m_uPropAvoidanceReplans = 0;
	AgPBPlayerAvoid::State m_PlayerAvoidance;
	Vector m_vPlayerAvoidanceWish;
	int m_iPlayerAvoidanceWishTick = -1;
	const char *m_pszPlayerAvoidance = "idle";
	float m_flPlayerAvoidanceAt = -1.0f;
	bool m_bPlayerAvoidanceActive = false;
	bool m_bPlayerAvoidanceYielding = false;
	unsigned int m_uPlayerAvoidanceReplans = 0;
	const char *m_pszWeaponSelection = "idle";
	uintp m_uWeaponSelected = (uintp)INVALID_EHANDLE_INDEX;
	unsigned int m_uWeaponSelectCommands = 0;
	int m_iWeaponSelectTick = -1;

	// 随机漫游（agpb_bot_roam）
	bool   m_bRoam;
	float  m_flNextRoamTime;    // 上一轮挑不到点后的重试时间
	int    m_iLastRoamGoal;     // 别连着两次去同一个点

};

class CAgPBManager
{
public:
	CAgPBManager();

	void Init( const BotEngineContext &ctx, CreateInterfaceFn pServerFactory );
	void Shutdown();

	bool IsReady() const { return m_Ctx.IsReady(); }
	IBotManager *BotManager() { return m_Ctx.pBotManager; }
	const BotEngineContext &EngineContext() const { return m_Ctx; }

	// Team 0 balances active teams, including pending AgPB joins.
	CAgPB *Add( int team, char *error, size_t maxlen,
	            const AgPBBotAddOptions &options = AgPBBotAddOptions() );
	// Returns the number queued, 0 if full, or -1 on error. Pass -1/-1 for agpb_difficulty.
	int FillServer( int team, int minSkill, int maxSkill, int personality, char *error, size_t maxlen );
	void UpdateFill( CGlobalVars *globals );
	void UpdateAutoPlayers( CGlobalVars *globals );
	bool Remove( int listIndex );
	void RemoveAll();
	void KickAll();
	void RemoveByEdict( edict_t *pEdict );

	void ThinkAll( CGlobalVars *pGlobals );
	void ResetAllTasks( const char *reason = "reset" );

	int Count() const { return m_Bots.Count(); }
	CAgPB *Get( int listIndex );
	void ReportNamedObstacle( const char *name ) const;

private:
	int SelectTeam() const;
	int FreeClientSlots() const;

	struct FillRequest
	{
		int team = 0;
		int minSkill = 1;
		int maxSkill = 1;
		int personality = -1;
		int remaining = 0;
		float nextAddAt = 0.0f;
	};

	BotEngineContext m_Ctx;

	CUtlVector<CAgPB *> m_Bots;
	unsigned int m_uNextSerial;
	FillRequest m_Fill;
	float m_flNextAutoPlayersAt = 0.0f;
};

/** netvar 字段表注册表（按 ServerClass 缓存，进程内单例）。 */
CNetVarRegistry &BotNetVarRegistry();

/** 插件里唯一的 bot 管理器（plugin.cpp 里那个单例的访问器，菜单要用）。 */
CAgPBManager &AgPB_Bots();
bool AgPB_AgentCombatOverrideEnabled();

/**
 * edict -> ServerClass 名（如 "CCSPlayer" / "CWeaponUSP45"）。
 * 抽出来是为了让 plugin.cpp 不必引入 iserverunknown.h。
 */
const char *AgPB_EntityClassName( edict_t *pEdict );

// ---------------------------------------------------------------------------
// netvar 访问：**任意实体**，不限于 bot
//
// 为什么要有这一层：EBot 的 ssm 模块写的是**别的实体** —— 定点投雷写手雷的
// `v.velocity`（`ssm/throw*.cpp`）、拆箱子写箱子的 `v.health`
// （`ssm/destroybreakable.cpp:18`）。写层本身是"名字 → 偏移 → 值"，
// 和写哪个实体无关，所以入口不能只挂在 CAgPB 上。
//
// 注意：这是"按 netvar 名字读写"的访问层，**不是** §9 定的 B 方案那层
// `entvars_t` 代理（那个是给 EBot 的 `ent->v.xxx` 源码用的）。
// ---------------------------------------------------------------------------

/** 实体对象基址（CBaseEntity*，不透明指针）；无效实体返回 NULL。 */
void *AgPB_EntityBase( edict_t *pEdict );

/** 该实体所属类的扁平化字段表；失败返回 NULL。 */
const CNetVarTable *AgPB_EntityNetVarTable( edict_t *pEdict );

/** 按名字查字段；找不到返回 NULL。 */
const BotNetVar *AgPB_FindEntityNetVar( edict_t *pEdict, const char *pszName );

/** 写完会自动通知引擎（`NetVar_NotifyChanged`）。 */
NetVarWriteResult AgPB_WriteNetVarInt( edict_t *pEdict, const char *pszName, int iValue, int iElement = 0 );
NetVarWriteResult AgPB_WriteNetVarFloat( edict_t *pEdict, const char *pszName, float flValue, int iElement = 0 );
NetVarWriteResult AgPB_WriteNetVarVector( edict_t *pEdict, const char *pszName, const Vector &vValue );

/** 读：字段缺失 / 实体无效时返回默认值。 */
int    AgPB_ReadNetVarInt( edict_t *pEdict, const char *pszName, int iDefault = 0 );
float  AgPB_ReadNetVarFloat( edict_t *pEdict, const char *pszName, float flDefault = 0.0f );
Vector AgPB_ReadNetVarVector( edict_t *pEdict, const char *pszName );

/**
 * 引擎为该实体维护的 ref ehandle 的整值（`CBaseHandle::ToInt()`）。
 * 取不到时返回 INVALID_EHANDLE_INDEX。
 */
uintp AgPB_RefEHandle( edict_t *pEdict );

#endif // _INCLUDE_AGPB_BOT_H_
