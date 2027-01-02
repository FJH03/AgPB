/*
 * AgPB task lifecycle, manual waypoint navigation and ZE reporting.
 * Adapted from SyPB source/basecode.cpp task dispatch and navigate.cpp FindGoal.
 * Copyright (c) 2003-2023 HsK-Dev Blog.
 * Copyright (c) 2003-2009 Yet Another POD-Bot Development Team.
 * SyPB's permission notice is retained in tasks.cpp. AgPB: MITNC-1.0-only.
 */
#include <tier1/strtools.h>
#include <mathlib/mathlib.h>
#include <gametrace.h>
#include <in_buttons.h>
#include <iservernetworkable.h>
#include <vstdlib/random.h>
#include "plugin.h"
#include "bot.h"
#include "game_mode.h"
#include "waypoint.h"
#include "holding_policy.h"

extern CGlobalVars *gpGlobals;
extern bool AgPB_IsRoundFrozen();

bool CAgPB::NavigationRequiresCrouch( unsigned int flags )
{
	// SyPB basecode.cpp: navigation excludes CAMP from authored crouch.
	// CAMP+CROUCH selects the posture only after entering a holding task.
	return AgPBHolding::NavigationCrouch( ( flags & AgPB_WP_CROUCH ) != 0,
		( flags & AgPB_WP_CAMP ) != 0 );
}

bool CAgPB::TaskRequiresCrouch() const
{
	if ( !m_AgentIntent.arrived || !m_AgentIntent.camp ||
	     m_AgentIntent.token == 0 || m_AgentIntent.token != m_Tasks.Current().token ) return false;
	const AgPBPath *wp = BotWaypoints().Get( m_AgentIntent.waypoint );
	return wp != NULL && ( wp->flags & AgPB_WP_CROUCH ) != 0;
}

void CAgPB::ApplyTaskPosture( CBotCmd &cmd ) const
{
	// Never release crouch requested by combat, geometry or explicit input.
	// Think starts a fresh command each tick, so invalidated tasks add nothing.
	if ( TaskRequiresCrouch() ) cmd.buttons |= IN_DUCK;
}

void CAgPB::ResetTaskUse()
{
	m_flNextTaskUse = 0.0f;
	m_uLastTaskUseHandle = (uintp)INVALID_EHANDLE_INDEX;
}

void CAgPB::ResetTaskSystem( const char *reason )
{
	++m_uTaskResetCount;
	m_pszTaskResetReason = reason;
	ClearAgentIntent( reason );
	ClearCombat( reason );
	m_flCombatZoomCheckAt = -1.0f;
	ResetWeaponSelection( reason );
	ResetGrenadeThrow();
	if ( !m_Autonomy.initialized )
		AgPB_LocalInitializePersonality( m_Autonomy,
			static_cast<AgPBLocalPersonality>( RandomInt( 0, 2 ) ), static_cast<std::uint32_t>( RandomInt( 1, 0x7fffffff ) ) );
	ResetZE();
	ClearRoute();
	m_Tasks.Reset();
	m_PendingRadio = {};
	m_RadioReply = {};
	m_uObservedTaskToken = m_uRouteTaskToken = 0;
	m_flNextTaskPlan = m_flTaskActionStarted = 0.0f;
	ResetTaskUse();
	m_bHasVelOverride = false;
	m_bPendingJumpLaunch = false;
	m_vVelOverride.Init();
}

void CAgPB::SuspendTaskActions( float now )
{
	ClearCombat( "frozen" );
	ResetWeaponSelection( "frozen" );
	ClearBreakable();
	ResetTaskUse();
	ResetRouteProgress( now );
	// A terminal arrival needs one uninterrupted unfrozen settling interval.
	m_flRouteSettleSince = -1.0f;
	m_bHasVelOverride = false;
	m_bPendingJumpLaunch = false;
	m_vVelOverride.Init();
}

void CAgPB::StopRoute()
{
	m_bAutonomous = m_bRoam = false;
	ResetTaskSystem( "stop" );
}

void CAgPB::SetAutonomous( bool enable )
{
	m_bAutonomous = enable;
	m_bRoam = false;
	ResetTaskSystem( "autonomy" );
}

bool CAgPB::StartRoute( int goal, char *error, size_t maxlen )
{
	StopRoute();
	if ( !BuildRoute( goal, error, maxlen ) ) return false;
	AgPBTask task;
	task.id = AgPBTaskId::MoveToPosition;
	task.desire = AgPBTaskPriority::MoveToPosition;
	task.waypoint = goal;
	task.canResume = true;
	m_uRouteTaskToken = m_Tasks.Push( task );
	return true;
}

void CAgPB::CompleteCurrentTask( const char *reason, bool failed )
{
	const AgPBTask task = m_Tasks.Current();
	RouteReport( "task %s %s: %s", AgPBTaskName( task.id ), failed ? "failed" : "complete", reason );
	ClearRoute();
	m_Tasks.Complete( task.token );
	m_flNextTaskPlan = ( gpGlobals != NULL ? gpGlobals->curtime : 0.0f ) + ( failed ? 1.0f : 0.1f );
	ResetTaskUse();
}

edict_t *CAgPB::FindOwnedWeapon( const char *classname ) const
{
	const BotNetVar *weapons = FindNetVar( "m_hMyWeapons" );
	void *base = NetVarBase();
	if ( base == NULL || !NetVar_IsHandleArray( weapons ) ) return NULL;
	for ( int i = 0; i < weapons->elements; ++i )
	{
		edict_t *weapon = HandleToEdict( NetVar_GetArrayHandle( base, *weapons, i ) );
		const char *name = weapon != NULL && !weapon->IsFree() ? weapon->GetClassName() : NULL;
		if ( name != NULL && Q_stricmp( name, classname ) == 0 ) return weapon;
	}
	return NULL;
}

void CAgPB::UpdateTasks( CGlobalVars *globals, CBotCmd &cmd )
{
	if ( AgPB_IsRoundFrozen() || ( GetNetVarInt( "m_fFlags" ) & FL_FROZEN ) != 0 )
	{
		SuspendTaskActions( globals->curtime ); return;
	}
	m_Tasks.Expire( globals->curtime );
	if ( m_uRouteTaskToken != 0 && m_Tasks.State( m_uRouteTaskToken ) == AgPBTaskState::Missing ) ClearRoute();
	AgPBTask task = m_Tasks.Current();
	if ( task.id != AgPBTaskId::DestroyBreakable && m_uBreakTaskToken != 0 ) ClearBreakable();
	if ( task.id != AgPBTaskId::DestroyBreakable && m_uRouteTaskToken != task.token &&
	     ( HasRoute() || m_bRouteArrived ) ) ClearRoute();
	if ( task.token != m_uObservedTaskToken )
	{
		m_uObservedTaskToken = task.token;
		m_flTaskActionStarted = task.id == AgPBTaskId::Idle ? 0.0f : globals->curtime;
		ResetTaskUse();
		RouteReport( "task -> %s (wp=%d, priority=%.0f)", AgPBTaskName( task.id ), task.waypoint, task.desire );
	}
	if ( task.id == AgPBTaskId::DestroyBreakable )
	{
		if ( !UpdateBreakable( globals, cmd ) ) CompleteCurrentTask( "breakable state released" );
		return;
	}
	if ( task.id == AgPBTaskId::Idle )
	{
		if ( globals->curtime >= m_flNextTaskPlan )
		{
			m_flNextTaskPlan = globals->curtime + 0.5f;
			if ( m_bRoam && StartRandomRoute() )
			{
				AgPBTask move; move.id = AgPBTaskId::MoveToPosition;
				move.desire = AgPBTaskPriority::MoveToPosition; move.waypoint = m_iGoalWaypoint;
				m_uRouteTaskToken = m_Tasks.Push( move );
			}
			else m_flNextTaskPlan = globals->curtime + 1.0f;
		}
		return;
	}
	if ( task.id == AgPBTaskId::MoveToPosition || task.id == AgPBTaskId::AgentIntention )
	{
		const bool agent = task.id == AgPBTaskId::AgentIntention;
		if ( agent && m_AgentIntent.arrived ) return;
		if ( !HasRoute() && !m_bRouteArrived )
		{
			char error[192];
			if ( !BuildRoute( task.waypoint, error, sizeof( error ) ) )
			{
				if ( agent )
				{
					RouteReport( "agent route failed: %s", error );
					ClearAgentIntent( "route-failed" );
				}
				else CompleteCurrentTask( error, true );
				return;
			}
			m_uRouteTaskToken = task.token;
		}
		if ( HasRoute() ) UpdateRoute( globals, cmd );
		if ( !HasRoute() && m_Tasks.Current().token == task.token )
		{
			const bool arrived = m_bRouteArrived;
			if ( agent )
			{
				if ( arrived && m_AgentIntent.camp )
				{
					m_AgentIntent.arrived = true;
					RouteReport( "agent camp reached waypoint #%d; lease expires at %.3f", task.waypoint, m_AgentIntent.deadline );
				}
				else ClearAgentIntent( arrived ? "reached" : "route-failed" );
				return;
			}
			CompleteCurrentTask( arrived ? "waypoint reached" : "manual route failed", !arrived );
		}
	}
}

void CAgPB::ReportTasks() const
{
	const AgPBZRRole role = m_pInfo != NULL ? AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) : AgPBZRRole::Unknown;
	const char *name = role == AgPBZRRole::Human ? "human" : role == AgPBZRRole::Zombie ? "zombie" : "unknown";
	RouteReport( "ze role=%s goal=%d holding=%d retreat=%d pursuit=%d pursuit-userid=%d sight-userid=%d sight-visible=%d",
		name, m_ZE.goal, IsZEHoldingPosition() ? 1 : 0, m_ZE.retreating ? 1 : 0,
		m_ZE.pursuing ? 1 : 0, m_ZE.pursuit.userId, m_ZE.sight.userId,
		role == AgPBZRRole::Zombie ? ( m_ZE.enemyVisible ? 1 : 0 ) : -1 );
	RouteReport( "ze crossing transport=%d active=%d completed=%d rider=%d checkpoint=%d waiting=%d objective=%d wait-exit=%d",
		m_ZE.escapeTransport, m_ZE.escaping ? 1 : 0, m_ZE.escaped ? 1 : 0, SupportedTransportWaypoint(),
		m_ZE.escapeCheckpoint, m_ZE.escapeWaiting ? 1 : 0, m_ZE.escapeObjective, m_ZE.escapeWaitExit );
	if ( role == AgPBZRRole::Human && m_ZE.escaping )
		RouteReport( "ze formation=%s gap=%.0f covering=%d", m_ZE.rear.assigned ? "rear" : "front",
			m_ZE.rear.gap, m_ZE.rear.holding ? 1 : 0 );
	if ( m_ZE.helicopterWaitStandChosen )
	{
		const Vector &stand = m_ZE.helicopterWaitStand;
		RouteReport( "ze wait: waypoint=%d transport=%d stand=(%.2f %.2f %.2f)",
			m_ZE.goal, m_ZE.escapeTransport, stand.x, stand.y, stand.z );
	}
	RouteReport( "autonomy=%s tasks=%d route-owner=%llu control=%s", m_bAutonomous ? "on" : "off",
		m_Tasks.Count(), (unsigned long long)m_uRouteTaskToken, m_AgentIntent.token != 0 ? "agent" : "local" );
	for ( int i = 0; i < m_Tasks.Count(); ++i )
	{
		const AgPBTask *task = m_Tasks.At( i );
		RouteReport( "  %s %s wp=%d priority=%.0f deadline=%.1f token=%llu parent=%llu entity=%d",
			m_Tasks.State( task->token ) == AgPBTaskState::Active ? "active" : "suspended",
			AgPBTaskName( task->id ), task->waypoint, task->desire, task->deadline,
			(unsigned long long)task->token, (unsigned long long)task->parentToken, task->hasEntity ? NetVar_HandleEntry( (uintp)task->entityHandle ) : -1 );
	}
}
