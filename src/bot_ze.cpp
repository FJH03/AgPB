// AgPB ZE behavior. MITNC-1.0-only.
// Behavioral reference: CS-EBOT 2333562 source/ssm/default.cpp,
// source/navigate.cpp (FindGoalHuman/FindGoalZombie) and source/combat.cpp
// (both Copyright (c) 2003-2009 Yet Another POD-Bot Development Team)
// for FindFriendsAndEnemiens/CheckReachable. Source commands, ZR identity,
// sight memory, route ownership and waypoint scoring are implemented for AgPB.
#include <algorithm>
#include <cmath>
#include <vector>
#include <const.h>
#include <engine/IEngineTrace.h>
#include <engine/ICollideable.h>
#include <gametrace.h>
#include <in_buttons.h>
#include <mathlib/mathlib.h>
#include <vstdlib/random.h>

#include "bot.h"
#include "movement_control.h"
#include "obstacle.h"
#include "route_control.h"
#include "transport.h"
#include "waypoint.h"
#include "ze_escape_plan.h"
#include "ze_melee.h"
#include "ze_pursuit.h"

extern bool AgPB_IsRoundFrozen();
extern CGlobalVars *gpGlobals;

namespace
{
constexpr float SightInterval = 0.20f;
constexpr float SightMemory = 5.0f;
constexpr float ThreatRange = 224.0f;
constexpr float RouteThreatLead = 48.0f;
constexpr float CheckpointEntryRange = 80.0f;

float ThreatDistance( const Vector &position, const Vector &threat )
{
	const Vector delta = position - threat;
	return delta.Length2D() + 0.75f * std::abs( delta.z );
}

bool ZEThreatCanIntercept( const AgPBPath *node, const Vector &origin, const Vector &threat )
{
	return node != NULL &&
		ThreatDistance( node->origin, threat ) + RouteThreatLead < ThreatDistance( node->origin, origin );
}

float PlayerHullSeparation( const Vector &delta, float distance )
{
	const float largestAxis = MAX( std::abs( delta.x ), std::abs( delta.y ) );
	return largestAxis > 0.0f ? distance * ( 2.0f * AgPB_HULL_RADIUS + 2.0f ) / largestAxis : 0.0f;
}

bool SafeTerminal( const AgPBPath *node )
{
	return node != NULL && node->origin.IsValid() &&
		( node->flags & ( AgPB_WP_LADDER | AgPB_WP_LIFT | AgPB_WP_TRANSPORT ) ) == 0;
}

// Only authored, team-dependent facts are shared. Live support, path seeds,
// transports, threats and actual route choices remain per bot.
struct ZERouteIndex
{
	unsigned int revision = 0;
	int team = -1;
	std::vector<int> terminals, crossings, carriers, opening, checkpoints, stages;
	AgPBZE::RouteDistances distances;
};

ZERouteIndex &TeamRouteIndex( const CAgPBWaypoints &wp, int team )
{
	static ZERouteIndex human, zombie;
	ZERouteIndex &index = team == AgPB_TEAM_T ? zombie : human;
	if ( index.team == team && index.revision == wp.Revision() ) return index;
	index = ZERouteIndex();
	index.revision = wp.Revision();
	index.team = team;
	auto &incoming = index.distances.incoming;
	incoming.resize( wp.Count() );
	for ( int i = 0; i < wp.Count(); ++i )
	{
		if ( !wp.IsPassable( i, team ) ) continue;
		const AgPBPath *node = wp.Get( i );
		if ( wp.GetTransport( i ) ) index.carriers.push_back( i );
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			const int to = node->index[slot];
			if ( to < 0 || ( node->connectionFlags[slot] & ( AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) ) ||
			     !wp.IsPassable( to, team ) ) continue;
			const float length = ( wp.Get( to )->origin - node->origin ).Length();
			incoming[to].push_back( { i, MAX( 1.0f, length ) } );
		}
		if ( !SafeTerminal( node ) ) continue;
		if ( node->flags & AgPB_WP_GOAL ) index.terminals.push_back( i );
		if ( node->flags & AgPB_WP_CROSSING ) index.crossings.push_back( i );
		if ( team != AgPB_TEAM_CT ) continue;
		if ( node->flags & AgPB_WP_HUMAN_START )
			( node->mesh ? index.checkpoints : index.opening ).push_back( i );
		else if ( node->mesh ) index.stages.push_back( i );
	}
	return index;
}

int TeleportExit( const CAgPBWaypoints &waypoints, int gate, int team )
{
	const AgPBPath *entrance = waypoints.Get( gate );
	for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
	{
		const int to = entrance->index[slot];
		const AgPBPath *exit = waypoints.Get( to );
		if ( entrance->connectionFlags[slot] != 0 || !SafeTerminal( exit ) ||
		     !waypoints.IsPassable( to, team ) || waypoints.IsConnected( to, gate ) ) continue;
		if ( std::abs( exit->origin.z - entrance->origin.z ) > AgPB_HullStandHeight() ) return to;
	}
	return -1;
}

bool IsHelicopterWaitStation( const CAgPBWaypoints &waypoints, int station, int transport )
{
	const AgPBPath *carrier = waypoints.Get( transport );
	unsigned int flags = 0;
	return carrier != NULL && waypoints.GetTransport( transport ) != NULL &&
		( carrier->flags & AgPB_WP_HELICOPTER ) != 0 && waypoints.IsConnected( station, transport, &flags ) &&
		( flags & AgPB_PATH_JUMP ) != 0;
}

class CZEWaitVisibilityFilter : public CTraceFilter
{
public:
	explicit CZEWaitVisibilityFilter( int clients ) : m_Clients( clients ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int ) override
	{
		if ( entity == NULL ) return false;
		const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
		const int index = NetVar_HandleEntry( handle );
		return !NetVar_HandleIsValid( handle ) || index == 0 || index > m_Clients;
	}
private:
	int m_Clients;
};
}

IPlayerInfo *CAgPB::ZEPlayer( edict_t *entity, AgPBZRRole role, int expectedUserId ) const
{
	if ( role == AgPBZRRole::Unknown || entity == NULL || entity->IsFree() || m_Ctx.pPlayerInfoManager == NULL ) return NULL;
	IPlayerInfo *info = m_Ctx.pPlayerInfoManager->GetPlayerInfo( entity );
	if ( info == NULL || !info->IsConnected() || !info->IsPlayer() || info->IsHLTV() || info->IsReplay() ||
	     info->IsObserver() || info->IsDead() || info->GetHealth() <= 0 ||
	     AgPB_ReadNetVarInt( entity, "m_lifeState", LIFE_DEAD ) != LIFE_ALIVE ) return NULL;
	const int userId = info->GetUserID();
	if ( userId <= 0 || ( expectedUserId > 0 && userId != expectedUserId ) ||
	     AgPB_ZRRoleForUserId( userId ) != role ) return NULL;
	return info;
}

void CAgPB::ResetZE()
{
	if ( m_ZE.task != 0 )
	{
		if ( m_uRouteTaskToken == m_ZE.task ) ClearRoute();
		m_Tasks.RemoveToken( m_ZE.task );
	}
	m_ZE = ZEState();
}

bool CAgPB::IsZEHoldingPosition() const
{
	return m_ZE.role == AgPBZRRole::Human && m_ZE.holding && m_ZE.task != 0 &&
		m_Tasks.State( m_ZE.task ) == AgPBTaskState::Active;
}

bool CAgPB::AdoptZERoute( int goal, const CUtlVector<int> &path, float now, bool retreat,
	int allowedTransport, uintp item, AgPBTaskId interaction )
{
	AdoptRoute( goal, path );
	m_Tasks.RemoveToken( m_ZE.task );
	AgPBTask task;
	task.hasEntity = NetVar_HandleIsValid( item );
	if ( task.hasEntity ) task.entityHandle = item;
	task.id = task.hasEntity ? interaction : AgPBTaskId::MoveToPosition;
	task.desire = task.id == AgPBTaskId::ActivateButton ? AgPBTaskPriority::ActivateButton :
		( task.hasEntity ? AgPBTaskPriority::DeliverItem : AgPBTaskPriority::MoveToPosition );
	task.waypoint = goal;
	const bool escaping = allowedTransport != AgPB_AnyTransport;
	// A timed crossing can outlast the chase deadline.
	// Transport, obstruction and progress recovery still own their own timeouts.
	task.deadline = escaping ? 0.0f : now + 60.0f;
	task.canResume = true;
	m_ZE.task = m_Tasks.Push( task );
	if ( m_ZE.task == 0 ) { ClearRoute(); return false; }
	m_uRouteTaskToken = m_ZE.task;
	m_iRouteAllowedTransport = allowedTransport;
	m_ZE.goal = goal;
	if ( task.id != AgPBTaskId::DeliverItem ) m_ZE.delivery.item = (uintp)INVALID_EHANDLE_INDEX;
	if ( task.id != AgPBTaskId::ActivateButton ) m_ZE.switches.button = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.lostChase = false;
	m_ZE.returnStep = -1;
	if ( m_ZE.newChaseEntry && m_ZE.role == AgPBZRRole::Zombie )
	{
		// Respawn locations are spread around the authored entry. Join
		// a forward walk only if the whole grounded approach is clear.
		m_ZE.newChaseEntry = false;
		const CAgPBWaypoints &wp = BotWaypoints();
		const Vector here = m_pInfo->GetAbsOrigin();
		int join = 0;
		for ( int i = 0; i < MIN( path.Count(), 4 ); ++i )
		{
			const AgPBPath *node = wp.Get( path[i] );
			unsigned int flags = 0;
			if ( !node || node->mesh || ( node->flags & ~AgPB_WP_HUMAN_START ) ||
			     std::abs( node->origin.z - here.z ) > 18.0f ||
			     ( node->origin - here ).Length2DSqr() > 512.0f * 512.0f ||
			     ( i && ( !wp.IsConnected( path[i-1], path[i], &flags ) || flags ) ) ) break;
			join = i;
		}
		if ( join && CanWalkToTaskPosition( wp.Get( path[join] )->origin, false ) )
			m_vecRoute.RemoveMultiple( 0, join );
	}
	m_ZE.retreating = retreat;
	m_ZE.shortcut = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.holding = false;
	m_ZE.escaping = escaping;
	m_ZE.guardWait = ZEGuardWait();
	m_ZE.gateApproach = false;
	m_ZE.escapeWaiting = false;
	m_ZE.escapeTransport = -1;
	m_ZE.escapeWaitExit = -1;
	m_ZE.crossingBrush = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.control = ZEControl();
	m_ZE.rear.Release( now );
	m_ZE.rear.assigned = false;
	m_ZE.helicopterWaitStandChosen = false;
	RouteReport( "ze %s: waypoint #%d", retreat ? "retreat" : "move", goal );
	return true;
}

bool CAgPB::PlanZEZombieSearch( float now )
{
	// With no enemy to follow, search the route humans need to take.
	if ( !PlanZEObjectiveRoute( now, NULL ) ) return false;
	m_ZE.pursuing = false;
	m_ZE.pursuit = ZESighting();
	return true;
}

// A wide CAMP on the approach to a marked crossing is authored waiting
// space. Keep the route and its checkpoint intact until the door is clear.
bool CAgPB::WaitAtZEGuardPoint( CGlobalVars *globals, CBotCmd &cmd )
{
	const CAgPBWaypoints &wp = BotWaypoints();
	const AgPBPath *gate = wp.Get( m_ZE.goal );
	if ( !gate || !( gate->flags & AgPB_WP_CROSSING ) || m_ZE.escapeWaitExit >= 0 ||
	     m_ZE.control.detour || NetVar_HandleIsValid( m_ZE.control.target ) ) return false;
	const int hop = RouteNode( m_iRouteIndex );
	const float now = globals->curtime;
	const Vector here = m_pInfo->GetAbsOrigin();
	ZEGuardWait &wait = m_ZE.guardWait;
	const auto probe = [&]( const AgPBPath &exit ) {
		float distance;
		return AgPB_RouteDoor( m_Ctx, m_pEdict, gate->origin, exit.origin,
			Vector( -20, -20, 1 ), Vector( 20, 20, AgPB_HullStandHeight() ), false, distance );
	};
	const bool shelter = gate->mesh && ( gate->flags & AgPB_WP_CAMP ) && gate->radius >= 128;
	if ( shelter )
	{
		if ( wait.cleared == m_ZE.goal || std::abs( here.z - gate->origin.z ) > 32.0f ) return false;
		if ( !NetVar_HandleIsValid( wait.sweep ) )
		{
			if ( ( here - gate->origin ).Length2D() > gate->radius + 80.0f ) return false;
			wait.sweep = AgPB_ShelterSweep( m_Ctx, gate->origin, gate->radius );
			if ( !NetVar_HandleIsValid( wait.sweep ) ) return false;
			if ( hop != m_ZE.goal && !AgPB_OutsideSweep( m_Ctx, wait.sweep, here ) )
			{
				wait.sweep = (uintp)INVALID_EHANDLE_INDEX;
				return false;
			}
			wait.camp = m_ZE.goal;
		}
		if ( AgPB_SweepPassed( m_Ctx, wait.sweep ) )
		{
			RouteReport( "ze shelter released: waypoint=%d", m_ZE.goal );
			wait = ZEGuardWait();
			wait.cleared = m_ZE.goal;
			return false;
		}
	}
	else if ( wait.camp < 0 )
	{
		if ( hop != m_ZE.goal && RouteNode( m_iRouteIndex + 1 ) != m_ZE.goal ) return false;
		if ( now < wait.probeAt ) return false;
		wait.probeAt = now + SightInterval;
		int camp = -1, exit = -1;
		for ( int i = 0; i < AgPB_WP_MAX_PATH_INDEX; ++i )
		{
			const int id = gate->index[i];
			const AgPBPath *p = wp.Get( id );
			if ( !p || gate->connectionFlags[i] || !wp.IsPassable( id, WaypointTeam() ) ) continue;
			if ( p->flags == AgPB_WP_CAMP && p->radius >= 128 )
			{
				unsigned int back = 0;
				if ( camp >= 0 || !wp.IsConnected( id, m_ZE.goal, &back ) || back ) return false;
				camp = id;
			}
			else if ( p->flags & AgPB_WP_FALLCHECK )
			{
				if ( exit >= 0 ) return false;
				exit = id;
			}
		}
		const AgPBPath *area = wp.Get( camp );
		if ( !area || exit < 0 || ( hop != camp && hop != m_ZE.goal ) ||
		     std::abs( area->origin.z - here.z ) > 18.0f ||
		     ( here - area->origin ).Length2D() > area->radius + 64.0f ||
		     ( gate->origin - area->origin ).Length2D() < area->radius + AgPB_HULL_RADIUS ) return false;
		const uintp door = probe( *wp.Get( exit ) );
		if ( !AgPB_TimedDoorTrigger( m_Ctx, m_pEdict, HandleToEdict( door ), gate->origin, wait.trigger ) )
			return false;
		wait.door = door;
		wait.cleared = -1;
		wait.camp = camp;
		wait.exit = exit;
	}
	const AgPBPath *area = wp.Get( wait.camp ), *exit = wp.Get( wait.exit );
	if ( !area || ( !shelter && !exit ) || std::abs( here.z - area->origin.z ) > 32.0f ||
	     ( here - area->origin ).Length2D() > area->radius + 128.0f )
	{
		wait = ZEGuardWait();
		return false;
	}
	if ( !shelter && now >= wait.probeAt )
	{
		wait.probeAt = now + SightInterval;
		// A gap between moving leaves can briefly fit a player. Check the
		// whole walking hull, its footing and the door angle over time.
		edict_t *door = HandleToEdict( wait.door );
		ICollideable *shape = door ? door->GetCollideable() : NULL;
		const bool moving = shape && shape->GetCollisionAngles() != wait.angles;
		if ( shape ) wait.angles = shape->GetCollisionAngles();
		const bool clear = !moving && !NetVar_HandleIsValid( probe( *exit ) ) &&
			wp.LinkHasGroundSupport( m_ZE.goal, wait.exit, 0 );
		const float stagger = wait.slot >= 0 ? ( AgPBZE::DoorSlots - 1 - wait.slot ) * 0.05f : 0;
		if ( AgPBZE::DoorReady( clear, now, wait.clearSince, stagger ) )
		{
			RouteReport( "ze door clear: waypoint=%d exit=%d", m_ZE.goal, wait.exit );
			wait = ZEGuardWait();
			wait.cleared = m_ZE.goal;
			wait.probeAt = now + SightInterval;
			return false;
		}
		// Recheck on this slot's departure tick instead of rounding all
		// departures up to the next shared visibility scan.
		if ( clear ) wait.probeAt = MIN( wait.probeAt, wait.clearSince + AgPBZE::DoorDelay( stagger ) );
	}

	ResetRouteProgress( now );
	m_flRouteSettleSince = -1.0f;
	const bool crouch = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	const float step = GetNetVarFloat( "m_flStepSize", 18.0f );
	Vector forward = shelter ? Vector( 0, 1, 0 ) : gate->origin - area->origin;
	forward.z = 0;
	VectorNormalize( forward );
	const Vector side( -forward.y, forward.x, 0 );
	const auto position = [&]( int slot ) {
		const auto offset = AgPBZE::DoorStand( slot, area->radius );
		return area->origin + forward * offset.depth + side * offset.lateral;
	};
	edict_t *trigger = HandleToEdict( wait.trigger );
	const bool pending = trigger && trigger->GetCollideable() &&
		( trigger->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER );
	if ( !pending ) wait.leadUntil = 0;
	if ( wait.leadUntil > 0 && now >= wait.leadUntil )
	{
		wait.leadUntil = 0;
		wait.retryAt = now + 1.0f;
	}
	if ( wait.leadUntil == 0 && ( pending || wait.slot < 0 ) && now >= wait.retryAt )
	{
		wait.retryAt = now + SightInterval;
		bool taken[AgPBZE::DoorSlots] = {};
		bool leader = false;
		CAgPBManager &bots = AgPB_Bots();
		for ( int i = 0; i < bots.Count(); ++i )
		{
			const CAgPB *peer = bots.Get( i );
			if ( peer == this || !peer->IsAlive() || peer->m_ZE.role != AgPBZRRole::Human ||
			     peer->m_ZE.goal != m_ZE.goal || !peer->HasRoute() ) continue;
			const ZEGuardWait &other = peer->m_ZE.guardWait;
			if ( other.camp != wait.camp ) continue;
			if ( other.leadUntil > now ) leader = true;
			if ( other.slot >= 0 ) taken[other.slot] = true;
		}
		const auto walk = [&]( const Vector &a, const Vector &b ) {
			return AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, a, b, crouch, step );
		};
		if ( pending && !leader && walk( here, gate->origin ) )
		{
			wait.leadUntil = now + 4.0f;
			wait.slot = -1;
			RouteReport( "ze door touch: waypoint=%d camp=%d", m_ZE.goal, wait.camp );
		}
		else if ( wait.slot < 0 )
		{
			// Check one candidate per scan. Do not keep trying the same
			// obstructed spot, or allocate a second bot to an occupied slot.
			int best = -1;
			float cost = AgPBZE::Unreachable;
			for ( int i = 0; i < AgPBZE::DoorSlots; ++i )
			{
				if ( taken[i] || ( wait.rejected & ( 1u << i ) ) ) continue;
				const Vector stand = position( i );
				float spacing = area->radius * area->radius;
				for ( int j = 0; j < AgPBZE::DoorSlots; ++j )
					if ( taken[j] ) spacing = MIN( spacing, ( stand - position( j ) ).Length2DSqr() );
				const float score = ( stand - here ).Length2DSqr() - 3.0f * spacing;
				if ( score < cost ) { cost = score; best = i; }
			}
			if ( best < 0 ) wait.rejected = 0;
			else if ( ( !shelter || AgPB_OutsideSweep( m_Ctx, wait.sweep, position( best ) ) ) &&
			          walk( here, position( best ) ) && walk( position( best ), gate->origin ) )
			{
				wait.slot = best;
				RouteReport( "ze %s guard: waypoint=%d camp=%d slot=%d", shelter ? "shelter" : "door", m_ZE.goal, wait.camp, best );
			}
			else wait.rejected |= 1u << best;
		}
	}
	if ( wait.leadUntil > now )
		MoveToZEStand( globals, cmd, gate->origin, crouch, step );
	else if ( wait.slot >= 0 )
		MoveToZEStand( globals, cmd, position( wait.slot ), crouch, step );
	else if ( shelter || DotProduct( here - area->origin, forward ) > 0.7f * area->radius )
		MoveToZEStand( globals, cmd, area->origin, crouch, step );
	return true;
}

bool CAgPB::ZEClosingOnThreat( const Vector &wish, float now ) const
{
	if ( now >= m_ZE.nearestUntil ) return false;
	const Vector delta = m_ZE.nearestThreat - m_pInfo->GetAbsOrigin();
	return AgPBZE::ApproachesPursuer( wish.x, wish.y, delta.x, delta.y );
}

// An assigned CAMP is only a preference. Physical contact with the actual
// portal takes precedence over an old approach hop or an urgent retreat.
bool CAgPB::WaitInsideZEPortal( CGlobalVars *globals, CBotCmd &cmd, edict_t *visible, bool scan )
{
	ZEGuardWait &wait = m_ZE.guardWait;
	if ( m_ZE.escapeWaitExit < 0 || NetVar_HandleIsValid( m_ZE.shortcut ) ||
	     !NetVar_HandleIsValid( wait.portal ) || m_ZE.control.detour ) return false;
	edict_t *portal = HandleToEdict( wait.portal );
	ICollideable *trigger = portal ? portal->GetCollideable() : NULL;
	const AgPBPath *entry = BotWaypoints().Get( m_ZE.escapeObjective );
	if ( !trigger || !entry ) { wait.inside = false; return false; }
	const Vector here = m_pInfo->GetAbsOrigin();
	const float now = globals->curtime;
	if ( !wait.inside )
	{
		Vector local;
		VectorITransform( here, trigger->CollisionToWorldTransform(), local );
		const Vector margin( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS, AgPB_HullStandHeight() );
		if ( !local.WithinAABox( trigger->OBBMins() - margin, trigger->OBBMaxs() + margin ) ) return false;
	}
	const bool duck = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	const bool centered = AgPB_InsideTeleport( m_Ctx, trigger, here, here );
	if ( !centered )
	{
		Ray_t hull;
		hull.Init( here, here, Vector( -16, -16, 1 ),
		           Vector( 16, 16, duck ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) );
		trace_t hit;
		m_Ctx.pTrace->ClipRayToCollideable( hull, MASK_ALL, trigger, &hit );
		if ( !hit.DidHit() ) { wait.inside = false; return false; }
	}
	if ( !wait.inside )
	{
		wait.inside = true;
		m_ZE.rear.Release( now );
		if ( m_ZE.control.gate != wait.portal ) m_ZE.control = ZEControl();
		m_ZE.relief.until = 0;
		if ( m_ZE.goal == m_ZE.escapeObjective && HasRoute() ) AssignZECamp( now );
		RouteReport( "ze portal guard: entrance=%d stand=%d exit=%d", m_ZE.escapeObjective, m_ZE.goal, m_ZE.escapeWaitExit );
	}
	ResetRouteProgress( now );
	m_flRouteSettleSince = -1;
	// A linked control may still be required to enable this very portal.
	// Do not volunteer for an unrelated obstruction beyond it.
	if ( !( trigger->GetSolidFlags() & FSOLID_TRIGGER ) && HasRoute() &&
	     ( scan || NetVar_HandleIsValid( m_ZE.control.target ) ) && !m_uBreakTaskToken )
	{
		const bool action = UpdateZEControl( now, cmd, duck, scan );
		if ( m_uBreakTaskToken ) { UpdateBreakable( globals, cmd ); return true; }
		if ( action )
		{
			if ( !( cmd.buttons & IN_USE ) ) UpdateZECombatOverlay( globals, cmd, visible );
			return true;
		}
	}
	const AgPBPath *stand = BotWaypoints().Get( m_ZE.goal );
	Vector destination = entry->origin;
	if ( centered )
	{
		destination = stand ? stand->origin : entry->origin;
		if ( ZEClosingOnThreat( destination - here, now ) ||
		     !AgPB_InsideTeleport( m_Ctx, trigger, here, destination ) ) destination = here;
	}
	MoveToZEStand( globals, cmd, destination, duck, GetNetVarFloat( "m_flStepSize", 18.0f ) );
	UpdateZECombatOverlay( globals, cmd, visible );
	return true;
}

// Choose a free stand on the final approach, after the initial infections.
// Follow only authored two-way walking links inside this teleporter.
void CAgPB::AssignZECamp( float now )
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int gate = m_ZE.escapeObjective;
	ICollideable *trigger = AgPB_TeleportAt( m_Ctx, waypoints.Get( gate )->origin );
	if ( trigger == NULL ) return;
	const int count = waypoints.Count();
	const int team = WaypointTeam();
	const int blocked = now < m_ZE.blockedUntil ? m_ZE.blockedGoal : -1;
	std::vector<int> occupied;
	CAgPBManager &bots = AgPB_Bots();
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *peer = bots.Get( i );
		if ( peer == this || !peer->IsAlive() || peer->m_ZE.role != AgPBZRRole::Human ||
		     peer->m_ZE.task == 0 || peer->m_ZE.escapeObjective != gate || peer->m_ZE.goal < 0 ) continue;
		occupied.push_back( peer->m_ZE.goal );
	}

	std::vector<int> parent( count, -1 ), queue{ gate };
	parent[gate] = gate;
	int best = gate;
	float bestSpacing = -1.0f;
	for ( size_t head = 0; head < queue.size(); ++head )
	{
		const int from = queue[head];
		const AgPBPath *node = waypoints.Get( from );
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			const int to = node->index[slot];
			const AgPBPath *camp = waypoints.Get( to );
			unsigned int back = 0;
			if ( !SafeTerminal( camp ) || parent[to] >= 0 || to == blocked ||
			     ( camp->flags & AgPB_WP_CAMP ) == 0 || !waypoints.IsPassable( to, team ) ||
			     node->connectionFlags[slot] != 0 || !waypoints.IsConnected( to, from, &back ) || back != 0 ||
			     !AgPB_InsideTeleport( m_Ctx, trigger, node->origin, camp->origin ) ) continue;
			parent[to] = from;
			queue.push_back( to );
			if ( ZEClosingOnThreat( camp->origin - m_pInfo->GetAbsOrigin(), now ) ) continue;
			float spacing = AgPBZE::Unreachable;
			for ( int other : occupied )
			{
				const AgPBPath *reserved = waypoints.Get( other );
				if ( reserved != NULL ) spacing = MIN( spacing, ( camp->origin - reserved->origin ).Length2DSqr() );
			}
			if ( spacing <= 0.0f || spacing <= bestSpacing ) continue;
			best = to;
			bestSpacing = spacing;
		}
	}
	if ( best == gate ) return;
	std::vector<int> leg;
	for ( int point = best; point != gate; point = parent[point] ) leg.push_back( point );
	for ( auto i = leg.rbegin(); i != leg.rend(); ++i ) m_vecRoute.AddToTail( *i );
	m_Tasks.Current().waypoint = best;
	m_ZE.goal = m_iGoalWaypoint = best;
	RouteReport( "ze defense: gate=%d camp=%d exit=%d", gate, best, m_ZE.escapeWaitExit );
}

// Take one common snapshot. Only bots following the same local escape leg can
// cover one another. A player already opening the route stays in the lead.
void CAgPB::AssignZERearGuard( const CUtlVector<CAgPB *> &bots, float now )
{
	std::vector<AgPBZE::Marcher> team;
	// Completed teammates and defenders standing inside a portal no longer
	// have a marching route. They still give the stragglers a rally signal.
	std::vector<bool> reached( BotWaypoints().Count(), false );
	const bool active = !AgPB_IsRoundFrozen() && !AgPB_ZRIsBeforeFirstInfection();
	const CAgPBWaypoints &wp = BotWaypoints();
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB &bot = *bots[i];
		const ZEState &ze = bot.m_ZE;
		if ( !active || !bot.m_bAutonomous || bot.m_AgentIntent.token || !bot.IsAlive() ||
		     ze.role != AgPBZRRole::Human ) continue;
		const int user = bot.m_pInfo->GetUserID();
		if ( AgPB_ZRRoleForUserId( user ) != AgPBZRRole::Human ) continue;
		for ( int j = 0; j < ze.escapeCrossings.Count(); ++j )
			if ( wp.IsValid( ze.escapeCrossings[j] ) ) reached[ze.escapeCrossings[j]] = true;
		if ( wp.IsValid( ze.escapeCheckpoint ) ) reached[ze.escapeCheckpoint] = true;
		if ( bot.m_Transport.phase == TransportPhase::Ride && wp.IsValid( bot.m_Transport.waypoint ) )
			reached[bot.m_Transport.waypoint] = true;
		if ( wp.IsValid( ze.escapeObjective ) && ( ze.guardWait.camp >= 0 || ze.guardWait.inside ) )
			reached[ze.escapeObjective] = true;
		if ( !ze.escaping || ze.escaped || ze.retreating || !wp.IsValid( ze.escapeObjective ) ||
		     ze.goal < 0 || !ze.task || bot.m_uRouteTaskToken != ze.task || !bot.HasRoute() ||
		     ze.control.detour || bot.m_Grenade.phase != GrenadePhase::Idle ) continue;
		const Vector here = bot.m_pInfo->GetAbsOrigin();
		if ( !here.IsValid() ) continue;
		Vector last = here, forward( 0, 0, 0 );
		float remaining = 0;
		const int end = AgPBZE::GuardApproachCount( bot.m_vecRoute.Base(), bot.RouteCount(),
			ze.escapeTransport, ze.escapeWaiting );
		for ( int j = bot.m_iRouteIndex; j < end; ++j )
		{
			const AgPBPath *node = wp.Get( bot.RouteNode( j ) );
			if ( !node ) { remaining = 0; break; }
			if ( remaining < 64.0f ) forward = node->origin - here;
			remaining += ( node->origin - last ).Length();
			last = node->origin;
		}
		if ( remaining <= 0 || !IsFinite( remaining ) ) continue;
		forward.z = 0;
		VectorNormalize( forward );
		const bool available = bot.m_uBreakTaskToken == 0 && bot.m_Tasks.Current().token == ze.task &&
			!NetVar_HandleIsValid( ze.control.target ) && bot.ZEGuardGround();
		// Different stands inside the same portal still cover one approach.
		const int goal = ze.escapeTransport >= 0 ? ze.escapeTransport :
			( ze.escapeWaitExit >= 0 ? ze.escapeObjective : ze.goal );
		team.push_back( { i, user, ze.escapeObjective, goal, here.x, here.y, here.z,
		                  remaining, forward.x, forward.y, available, ze.rear.assigned,
		                  ze.rear.UnderPressure( now ) } );
	}
	AgPBZE::AssignRearGuard( team );
	for ( int i = 0; i < bots.Count(); ++i )
	{
		ZEState &ze = bots[i]->m_ZE;
		ze.rear.assigned = false;
		ze.rear.regroup = ( wp.IsValid( ze.escapeObjective ) && reached[ze.escapeObjective] ) ||
			( wp.IsValid( ze.escapeTransport ) && reached[ze.escapeTransport] );
		ze.rear.gap = 0;
	}
	for ( const auto &member : team )
	{
		auto &rear = bots[member.index]->m_ZE.rear;
		rear.assigned = member.rear;
		rear.gap = member.gap;
	}
	for ( int i = 0; i < bots.Count(); ++i )
		if ( !bots[i]->m_ZE.rear.assigned ) bots[i]->m_ZE.rear.Release( now );
}

bool CAgPB::ZEGuardGround( bool *canHold ) const
{
	if ( !HasRoute() || !m_ZE.escaping || ( canHold && m_ZE.retreating ) || m_ZE.control.detour ||
	     m_Ladder.Active() || m_bPendingJumpLaunch || m_bRouteLegAirborne ||
	     m_Transport.waypoint >= 0 || m_flStuckRecoveryUntil > 0 ||
	     ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ||
	     GetNetVarInt( "movetype" ) != MOVETYPE_WALK || GetNetVarInt( "m_nWaterLevel" ) > 0 ) return false;
	const CAgPBWaypoints &wp = BotWaypoints();
	const AgPBPath *goal = wp.Get( m_ZE.goal );
	if ( !goal ) return false;
	// Cover the last approach on the move instead of dropping the gun or
	// stopping outside a portal or boarding point.
	if ( canHold )
	{
		const int end = AgPBZE::GuardApproachCount( m_vecRoute.Base(), RouteCount(),
			m_ZE.escapeTransport, m_ZE.escapeWaiting );
		const AgPBPath *stop = end > m_iRouteIndex ? wp.Get( RouteNode( end - 1 ) ) : NULL;
		const float approach = m_ZE.escapeTransport >= 0 ? 384.0f : 144.0f;
		*canHold = stop && !m_ZE.nearLanding && m_ZE.escapeWaitExit < 0 &&
			( stop->origin - m_pInfo->GetAbsOrigin() ).LengthSqr() >= approach * approach;
	}
	const int current = RouteNode( m_iRouteIndex );
	const AgPBPath *node = wp.Get( current );
	const unsigned int precise = AgPB_WP_LIFT | AgPB_WP_LADDER | AgPB_WP_TRANSPORT | AgPB_WP_USEBUTTON |
		AgPB_WP_FALLRISK | AgPB_WP_FALLCHECK | AgPB_WP_JUMP | AgPB_WP_CROUCH;
	if ( !node || ( node->flags & precise ) ) return false;
	if ( node->flags & AgPB_WP_CAMP )
	{
		if ( m_ZE.escapeWaitExit < 0 ) return false;
		if ( canHold ) *canHold = false;
	}
	unsigned int in = 0, out = 0;
	if ( m_iRouteIndex > 0 ) wp.IsConnected( RouteNode( m_iRouteIndex - 1 ), current, &in );
	if ( m_iRouteIndex + 1 < RouteCount() ) wp.IsConnected( current, RouteNode( m_iRouteIndex + 1 ), &out );
	return !( ( in | out ) & ( AgPB_PATH_JUMP | AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) );
}

void CAgPB::WatchZEApproach( CGlobalVars *globals, CBotCmd &cmd ) const
{
	const Vector here = m_pInfo->GetAbsOrigin();
	const CAgPBWaypoints &wp = BotWaypoints();
	const AgPBPath *next = wp.Get( RouteNode( m_iRouteIndex ) );
	if ( !next ) return;
	Vector back = here - next->origin;
	const AgPBPath *previous = wp.Get( RouteNode( m_iRouteIndex - 1 ) );
	if ( previous && ( previous->origin - here ).Length2DSqr() >= 32.0f * 32.0f )
		back = previous->origin - here;
	if ( m_ZE.guardWait.camp >= 0 )
	{
		const AgPBPath *camp = wp.Get( m_ZE.guardWait.camp ), *gate = wp.Get( m_ZE.goal );
		if ( camp && gate && camp != gate ) back = camp->origin - gate->origin;
	}
	if ( m_ZE.escapeWaitExit >= 0 && ( m_ZE.guardWait.inside || ( next->flags & AgPB_WP_CAMP ) ) )
		AngleVectors( QAngle( 0, m_ZE.sweepYaw, 0 ), &back );
	if ( m_ZE.sight.seenAt >= 0 && globals->curtime - m_ZE.sight.seenAt < 1.0f )
		back = m_ZE.sight.origin - here;
	if ( back.Length2DSqr() < 1.0f ) return;
	QAngle facing;
	VectorAngles( Vector( back.x, back.y, 0 ), facing );
	const auto view = AgPBMovement::ApproachView( GetNetVarFloat( "m_angEyeAngles[0]" ),
		GetNetVarFloat( "m_angEyeAngles[1]" ), 0, facing.y, globals->interval_per_tick );
	cmd.viewangles.Init( view.pitch, view.yaw, 0 );
}

bool CAgPB::CanHoldZEGateShot( float now ) const
{
	return m_ZE.gateApproach && !m_ZE.control.detour && !m_ZE.nearLanding &&
		NetVar_HandleIsValid( m_ZE.control.gate ) && now >= m_ZE.rear.breakerDangerUntil &&
		( m_ZE.control.from - m_pInfo->GetAbsOrigin() ).LengthSqr() <= 144.0f * 144.0f;
}

bool CAgPB::CoverZEBreakers( const AgPBObstacle &wall, float now, bool linked ) const
{
	if ( !wall.found || m_ZE.role != AgPBZRRole::Human || !m_bAutonomous ) return false;
	const bool pursued = now < m_ZE.rear.dangerUntil;
	const bool imminent = now < m_ZE.rear.breakerDangerUntil;
	if ( !linked && pursued && ( imminent || m_ZE.nearLanding || wall.waypoint < 0 || !wall.durableBrush ) )
		return true;
	const bool protectedShot = linked && pursued && CanHoldZEGateShot( now );
	const bool moving = linked && ( m_ZE.nearLanding || ( pursued && !protectedShot ) );
	if ( wall.handle == m_ZE.ignoredBreakHandle && now < m_ZE.breakRetryAt ) return true;
	const Vector here = m_pInfo->GetAbsOrigin();
	int humans = 0, busy = 0, assigned = 0;
	bool pressure = false;
	CAgPBManager &bots = AgPB_Bots();
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *peer = bots.Get( i );
		if ( peer->m_ZE.role != AgPBZRRole::Human || !peer->m_bAutonomous || !peer->IsAlive() ) continue;
		const Vector member = peer->m_pInfo->GetAbsOrigin();
		const float distanceSqr = ( member - here ).LengthSqr();
		if ( moving && peer != this && peer->m_uBreakTaskToken && peer->m_uBreakHandle == wall.handle &&
		     peer->m_iBreakShots > 0 && !peer->m_ZE.nearLanding && now >= peer->m_ZE.rear.dangerUntil &&
		     distanceSqr <= 1024.0f * 1024.0f && std::abs( member.z - here.z ) <= 128 ) return true;
		if ( distanceSqr > 768.0f * 768.0f || std::abs( member.z - here.z ) > 128.0f ) continue;
		++humans;
		if ( peer->m_ZE.rear.UnderPressure( now ) ) pressure = true;
		if ( peer != this && peer->m_uBreakTaskToken != 0 )
		{
			const bool same = peer->m_uBreakHandle == wall.handle;
			const bool exposed = peer->m_ZE.nearLanding ||
				( now < peer->m_ZE.rear.dangerUntil && !peer->CanHoldZEGateShot( now ) );
			// Keep the original shooter moving and firing through the
			// replacement's weapon switch until at least one confirmed shot.
			if ( same && moving && !exposed && m_uBreakTaskToken ) continue;
			// A safe teammate can take the slot of an exposed shooter.
			if ( !( linked && same && !moving && exposed ) )
			{
				++busy;
				if ( same ) ++assigned;
			}
		}
		const ZESighting &seen = peer->m_ZE.sight;
		if ( seen.seenAt < 0.0f || now - seen.seenAt > 2.0f * SightInterval ) continue;
		const float distance = ( seen.origin - member ).LengthSqr();
		if ( peer == this && distance <= ThreatRange * ThreatRange ) return true;
		if ( distance <= 512.0f * 512.0f ) pressure = true;
	}
	// A swept, non-explosive wall on this walk is already the obstruction.
	// A guard may take the free slot if no other shooter has the angle.
	const bool guard = m_ZE.rear.assigned && !m_uBreakTaskToken;
	if ( !linked && ( pursued || ( guard && pressure ) ) )
	{
		if ( !AgPBZE::CanSparePathShooter( humans, busy, assigned, wall.pathDistance, m_ZE.nearLanding, imminent ) ||
		     wall.waypoint < 0 || !wall.durableBrush || wall.explosiveCandidate || !wall.entity ||
		     !AgPB_BlocksWalkHull( wall.entity->GetCollideable() ) || !ZEGuardGround() || !ZEFirearmReady( now ) )
			return true;
	}
	else if ( guard && ( assigned > 0 || ( pressure && moving ) ) ) return true;
	if ( protectedShot && ( humans < 3 || assigned > 0 ) ) return true;
	const int health = wall.healthKnown && !wall.explosiveCandidate ? wall.health : 0;
	const bool firing = linked && m_uBreakTaskToken && m_uBreakHandle == wall.handle && m_iBreakShots > 0;
	return busy >= AgPBZE::BreakerLimit( humans, pressure ) ||
		assigned >= AgPBZE::BreakerCount( health, humans, pressure, firing );
}

// Only offer an actual shot. A request never moves another bot, and does
// not count as a replacement until the recipient starts its own task.
void CAgPB::OfferZEShot( float now )
{
	if ( !m_uBreakTaskToken || m_uBreakHandle != m_ZE.crossingBrush ||
	     m_ZE.escapeObjective < 0 || now < m_ZE.offerAt ) return;
	m_ZE.offerAt = now + SightInterval;
	edict_t *target = HandleToEdict( m_uBreakHandle );
	if ( !target ) return;
	const Vector here = m_pInfo->GetAbsOrigin();
	const bool recent = m_ZE.sight.seenAt >= 0 && now - m_ZE.sight.seenAt <= 2 * SightInterval;
	CAgPBManager &bots = AgPB_Bots();
	AgPBZE::ReliefCandidates candidates;
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *peer = bots.Get( i );
		const ZEState &ze = peer->m_ZE;
		if ( peer == this || !peer->m_bAutonomous || peer->m_AgentIntent.token ||
		     ze.role != AgPBZRRole::Human || ze.escapeObjective != m_ZE.escapeObjective ||
		     ze.nearLanding || now < ze.rear.dangerUntil || !peer->IsAlive() ) continue;
		if ( ( peer->m_uBreakTaskToken && peer->m_uBreakHandle == m_uBreakHandle ) ||
		     ( ze.relief.until > now && ze.relief.target == m_uBreakHandle ) ) return;
		if ( !ze.escaping || !peer->HasRoute() || peer->m_uBreakTaskToken || ze.relief.until > now ||
		     ze.control.detour || NetVar_HandleIsValid( ze.control.target ) ||
		     peer->m_Grenade.phase != GrenadePhase::Idle || peer->m_Ladder.Active() ||
		     peer->m_bPendingJumpLaunch || peer->m_bRouteLegAirborne ||
		     ( ze.ignoredBreakHandle == m_uBreakHandle && now < ze.breakRetryAt ) ||
		     !peer->ZEFirearmReady( now ) ) continue;
		const Vector pos = peer->m_pInfo->GetAbsOrigin();
		if ( !pos.IsValid() ) continue;
		candidates.Consider( i, ( pos - here ).LengthSqr(), pos.z - here.z,
			recent ? ( m_ZE.sight.origin - pos ).Length2DSqr() : AgPBZE::Unreachable );
	}
	for ( int index : { candidates.first, candidates.second } )
	{
		if ( index < 0 ) break;
		CAgPB *peer = bots.Get( index );
		Vector offset = peer->GetNetVarVector( "m_vecViewOffset" );
		if ( !offset.IsValid() || offset.z <= 0 )
			offset.Init( 0, 0, ( peer->GetNetVarInt( "m_fFlags" ) & FL_DUCKING ?
				AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) - 4 );
		if ( !AgPB_ObstacleAimClear( m_Ctx, peer->m_pEdict, target, peer->m_pInfo->GetAbsOrigin() + offset,
		     m_vBreakHit ) ) continue;
		ZEState &ze = peer->m_ZE;
		ze.relief = m_ZE.control;
		ze.relief.detour = false;
		ze.relief.target = m_uBreakHandle;
		ze.relief.until = now + SightInterval;
		ze.reliefAim = m_vBreakHit;
		ze.reliefObjective = m_ZE.escapeObjective;
		return;
	}
}

void CAgPB::TakeZEShot( float now, bool duck )
{
	const ZEControl request = m_ZE.relief;
	m_ZE.relief.until = 0;
	if ( m_ZE.nearLanding || now < m_ZE.rear.dangerUntil || m_ZE.control.detour ||
	     m_ZE.escapeObjective != m_ZE.reliefObjective || NetVar_HandleIsValid( m_ZE.control.target ) ) return;
	if ( NetVar_HandleIsValid( request.gate ) &&
	     !AgPB_GateClosed( m_Ctx, HandleToEdict( request.gate ), request.from, request.to, duck, request.missingFloor ) ) return;
	AgPBObstacle wall;
	AgPB_ClassifyObstacle( m_Ctx, HandleToEdict( request.target ), wall, INT_MAX, m_pEdict );
	if ( !wall.durableBrush || wall.handle != request.target ) return;
	wall.aimPosition = m_ZE.reliefAim;
	Vector offset = GetNetVarVector( "m_vecViewOffset" );
	if ( !offset.IsValid() || offset.z <= 0 )
		offset.Init( 0, 0, ( duck ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) - 4 );
	wall.visible = AgPB_ObstacleAimClear( m_Ctx, m_pEdict, wall.entity,
		m_pInfo->GetAbsOrigin() + offset, wall.aimPosition );
	if ( !wall.visible || !ZEFirearmReady( now ) || CoverZEBreakers( wall, now, true ) ||
	     !BeginBreakable( wall, now, duck ) ) return;
	m_ZE.rear.Release( now );
	m_ZE.rear.assigned = false;
	m_ZE.crossingBrush = wall.handle;
	m_ZE.control.walkFire = m_ZE.gateApproach && request.walkFire;
	m_ZE.control.gate = request.gate;
	m_ZE.control.missingFloor = request.missingFloor;
	m_ZE.control.from = request.from;
	m_ZE.control.to = request.to;
	RouteReport( "ze relief shooter: ent=%d", NetVar_HandleEntry( wall.handle ) );
}

void CAgPB::YieldZEBreakable( float now, const char *reason )
{
	if ( m_uBreakHandle == m_ZE.crossingBrush && m_uBreakTaskToken )
		RouteReport( "ze shot released: ent=%d reason=%s hp=%d clip=%d shots=%d landing=%d pursued=%d",
			NetVar_HandleEntry( m_uBreakHandle ), reason, m_iBreakBestHealth, m_iBreakClip,
			m_iBreakShots, int( m_ZE.nearLanding ), int( now < m_ZE.rear.dangerUntil ) );
	m_ZE.ignoredBreakHandle = m_uBreakHandle;
	m_ZE.breakRetryAt = now + 0.8f;
	ClearBreakable();
	ResetRouteProgress( now );
}

bool CAgPB::PlanZEObjectiveRoute( float now, const Vector *threat )
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int team = WaypointTeam();
	const Vector origin = m_pInfo->GetAbsOrigin();
	const bool searching = m_ZE.role == AgPBZRRole::Zombie;
	const int count = waypoints.Count();
	ZERouteIndex &index = TeamRouteIndex( waypoints, team );
	const auto &terminals = index.terminals;
	const auto &carriers = index.carriers;
	const auto &crossings = index.crossings;
	const auto &stages = index.stages;
	const bool opening = !searching && m_ZE.escapeCheckpoint < 0 && m_ZE.escapeCrossings.Count() == 0 &&
		!m_ZE.escapeLocalChosen && AgPB_ZRIsBeforeFirstInfection();
	int resume = -1;
	float resumeDistance = AgPBZE::Unreachable;
	if ( !m_ZE.escapeCrossings.Count() )
	{
		for ( int i : index.checkpoints )
		{
			const Vector delta = origin - waypoints.Get( i )->origin;
			if ( AgPBZE::AtLandmark( delta.Length2DSqr(), delta.z, AgPB_HullStandHeight() ) &&
			     delta.LengthSqr() < resumeDistance )
			{
				resume = i;
				resumeDistance = delta.LengthSqr();
			}
		}
	}
	if ( terminals.empty() && ( searching || carriers.empty() || m_ZE.escapeCheckpoint >= 0 ) ) return false;

	if ( resume >= 0 )
	{
		m_ZE.escapeCrossings.AddToTail( resume );
		m_ZE.escapeLocalGoal = -1;
		m_ZE.escapeLocalChosen = true;
		m_ZE.escapeCheckpoint = resume;
	}
	int completed = 0;
	for ( int i = 0; !stages.empty() && i < m_ZE.escapeCrossings.Count(); ++i )
	{
		const AgPBPath *passed = waypoints.Get( m_ZE.escapeCrossings[i] );
		if ( passed != NULL ) completed = MAX( completed, (int)passed->mesh );
	}
	const int stageGoal = AgPBZE::NextStageGoal( stages, completed,
		[&]( int point ) { return waypoints.Get( point )->mesh; } );

	const auto &incoming = index.distances.incoming;
	const std::vector<float> empty;
	const bool rank = !terminals.empty() && ( stageGoal < 0 || opening || m_ZE.escapeLocalGoal >= 0 );
	const auto &remaining = rank ? index.distances.Remaining( terminals, stageGoal ) : empty;
	int checkpoint = m_ZE.escapeCheckpoint;
	if ( searching )
	{
		// A fight or infection can put the zombie on a different branch.
		// Measure onward progress from its physically accessible entry.
		const AgPBPath *last = waypoints.Get( checkpoint );
		if ( last == NULL || ( last->origin - origin ).LengthSqr() > CheckpointEntryRange * CheckpointEntryRange )
			checkpoint = FindZERouteEntry();
		const AgPBPath *entryNode = waypoints.Get( checkpoint );
		if ( entryNode != NULL && ( entryNode->flags & AgPB_WP_GOAL ) != 0 )
		{
			const Vector delta = entryNode->origin - origin;
			if ( AgPBTerminal::PositionInside( delta.x, delta.y, delta.z, entryNode->radius,
			     ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) != 0 ) )
				return true;
			// The goal is the nearest entry but its physical endpoint is still ahead.
			checkpoint = -1;
		}
	}
	const float checkpointDistance = !remaining.empty() && waypoints.IsValid( checkpoint ) ?
		remaining[checkpoint] : AgPBZE::Unreachable;
	const AgPBPath *reached = waypoints.Get( checkpoint );
	// Reuse the actual last checkpoint when still next to it. A nearby waypoint
	// on the other side of a gate is not a new route entry just because it is closer.
	const float checkpointRange = reached != NULL && IsZEHelicopterWaitGoal( checkpoint ) ?
		MAX( CheckpointEntryRange, ZEHelicopterWaitRange( *reached ) ) : CheckpointEntryRange;
	const int entry = reached != NULL && ( origin - reached->origin ).LengthSqr() <= checkpointRange * checkpointRange ?
		checkpoint : -1;
	const auto distanceAfter = [&]( int goal ) { return remaining.empty() ? 0.0f : remaining[goal]; };
	const auto canAdvance = [&]( int goal ) {
		return waypoints.IsPassable( goal, team ) && SafeTerminal( waypoints.Get( goal ) ) &&
			( goal != m_ZE.blockedGoal || now >= m_ZE.blockedUntil ) &&
			AgPBZE::Advances( distanceAfter( goal ), checkpointDistance );
	};
	const int blocked = now < m_ZE.blockedUntil ? m_ZE.blockedGoal : -1;
	const auto needsCrossing = [&]( int point ) {
		if ( stageGoal >= 0 ) return point == stageGoal;
		const AgPBPath *node = waypoints.Get( point );
		return !terminals.empty() && SafeTerminal( node ) && ( node->flags & AgPB_WP_CROSSING ) != 0 &&
			( searching || node->mesh == 0 ) && !m_ZE.escapeCrossings.HasElement( point );
	};
	const auto canChooseObjective = [&]( int point ) {
		return waypoints.IsValid( point ) && canAdvance( point ) &&
			( needsCrossing( point ) || ( waypoints.Get( point )->flags & AgPB_WP_GOAL ) != 0 );
	};

	// CS-EBOT 2333562 FindGoalHuman chooses a target before FindPath applies
	// its per-bot seed. A ZE target is an authored gate or evacuation end.
	// Authored distance ranks those targets even while a later carrier is away.
	int objective = stageGoal >= 0 ? stageGoal : m_ZE.escapeObjective;
	if ( stageGoal < 0 && !canChooseObjective( objective ) )
	{
		objective = -1;
		if ( !terminals.empty() )
		{
			const int start = entry >= 0 ? entry : FindZERouteEntry();
			const auto nearest = [&]( const std::vector<int> &targets ) {
				if ( waypoints.IsValid( start ) )
					return AgPBZE::NearestObjective( incoming, start, targets, canChooseObjective );
				int best = -1;
				float closest = AgPBZE::Unreachable;
				for ( int point : targets )
				{
					if ( !canChooseObjective( point ) ) continue;
					const float distance = ( waypoints.Get( point )->origin - origin ).Length();
					if ( distance >= closest ) continue;
					best = point;
					closest = distance;
				}
				return best;
			};
			objective = nearest( crossings );
			if ( objective < 0 ) objective = nearest( terminals );
		}
	}
	m_ZE.escapeObjective = objective;
	// An excluded destination cannot justify an unrelated partial route.
	if ( !searching && stageGoal >= 0 && blocked == stageGoal ) return false;

	std::vector<bool> atDeparture( count, false );
	for ( int carrier : carriers )
	{
		atDeparture[carrier] = AgPB_TransportAtDeparture( m_Ctx, carrier );
		if ( atDeparture[carrier] && !m_ZE.escapeDepartures.HasElement( carrier ) )
			m_ZE.escapeDepartures.AddToTail( carrier );
	}
	const auto transfer = [&]( int from, int to ) {
		return ( waypoints.Get( from )->flags & AgPB_WP_CROSSING ) && TeleportExit( waypoints, from, team ) == to;
	};
	const auto safeApproach = [&]( const CUtlVector<int> &path, int next = -1 ) {
		if ( !searching && ( stageGoal >= 0 || next >= 0 ) &&
		     !AgPBZE::WalksBeforeTransfer( path.Base(), path.Count(), next, transfer ) ) return false;
		for ( int i = 0; threat != NULL && i < MIN( path.Count(), 2 ); ++i )
			if ( ZEThreatCanIntercept( waypoints.Get( path[i] ), origin, *threat ) ) return false;
		return true;
	};
	const auto findLeg = [&]( int goal, CUtlVector<int> &path, int allowedTransport, float *approach, bool useSeed = true ) {
		char error[160];
		return FindRouteCandidate( goal, path, error, sizeof( error ), blocked, allowedTransport, entry, approach, useSeed );
	};
	const auto routePrefix = [&]( const CUtlVector<int> &path ) {
		return AgPBZE::FirstRouteLeg( path.Base(), path.Count(),
			[&]( int point ) { return waypoints.GetTransport( point ) != NULL; }, needsCrossing );
	};
	// A landmark keeps each player's offset. Join the same authored walk
	// ahead of the group instead of making everyone visit the landing center.
	const auto leaveLanding = [&]( CUtlVector<int> &path ) {
		if ( searching || !m_ZE.nearLanding || checkpoint < 0 || threat || path.Count() < 2 ) return;
		const AgPBPath *first = waypoints.Get( path[0] );
		if ( first->flags || first->mesh ) return;
		for ( int i = 1; i < MIN( path.Count(), 4 ); ++i )
		{
			const AgPBPath *next = waypoints.Get( path[i] );
			unsigned int leg = 0;
			if ( next->flags || next->mesh || !waypoints.IsConnected( path[i-1], path[i], &leg ) || leg ||
			     std::abs( next->origin.z - origin.z ) > 18.0f ||
			     ( next->origin - origin ).Length2DSqr() > 896.0f * 896.0f ) return;
			if ( AgPB_RouteIO().NearZombieLanding( next->origin.x, next->origin.y, next->origin.z ) ) continue;
			if ( CanWalkToTaskPosition( next->origin, false ) ) path.RemoveMultiple( 0, i );
			return;
		}
	};
	const auto adoptLeg = [&]( CUtlVector<int> &path, int waitCarrier, int waitCandidates ) {
		const auto prefix = routePrefix( path );
		if ( prefix.count <= 0 ) return false;
		const int goal = path[prefix.count - 1];
		if ( !SafeTerminal( waypoints.Get( goal ) ) || goal == blocked ) return false;
		const bool waiting = waitCarrier >= 0 && !prefix.crossing && prefix.transport < 0;
		const int transport = waiting ? waitCarrier : prefix.transport;
		path.RemoveMultipleFromTail( path.Count() - prefix.count );
		const int allowedTransport = waiting ? AgPB_NoTransport : transport;
		const bool crossing = prefix.crossing && ( waypoints.Get( goal )->flags & AgPB_WP_CROSSING ) != 0;
		const int exit = !searching && crossing && transport < 0 ? TeleportExit( waypoints, goal, team ) : -1;
		ICollideable *trigger = exit >= 0 ? AgPB_TeleportAt( m_Ctx, waypoints.Get( goal )->origin ) : NULL;
		// A missing portal must never turn an ordered transfer into a walk.
		// Disabled triggers still have a brush. Retry until it exists.
		if ( stageGoal == goal && exit >= 0 && trigger == NULL ) return false;
		if ( trigger != NULL ) objective = goal;
		leaveLanding( path );
		if ( !AdoptZERoute( goal, path, now, threat != NULL, allowedTransport ) ) return false;
		if ( trigger != NULL )
		{
			m_ZE.escapeObjective = objective;
			m_ZE.escapeWaitExit = exit;
			if ( trigger->GetEntityHandle() )
				m_ZE.guardWait.portal = NetVar_HandleValue( trigger->GetEntityHandle()->GetRefEHandle() );
			m_ZE.planAt = now;
			const AgPBPath *approach = path.Count() > 1 ? waypoints.Get( path[path.Count() - 2] ) : NULL;
			const Vector back = ( approach != NULL ? approach->origin : origin ) - waypoints.Get( objective )->origin;
			QAngle facing;
			VectorAngles( back, facing );
			m_ZE.sweepYaw = facing.y;
			RouteReport( "ze teleport wait: entrance=%d exit=%d", objective, exit );
		}
		m_ZE.escapeTransport = transport;
		m_ZE.escapeWaiting = waiting;
		RouteReport( "ze %s: transport=%d destination=%d objective=%d local=%d", searching ? "search evacuation route" :
			( waiting ? "approach embarkation" : ( prefix.crossing ? "approach checkpoint" : "crossing" ) ),
			transport, goal, objective, m_ZE.escapeLocalGoal );
		if ( waiting && !searching )
			RouteReport( "ze embarkation selected: candidates=%d transport=%d destination=%d",
				waitCandidates, transport, goal );
		return true;
	};
	const auto leadsOnward = [&]( int goal ) {
		if ( !canAdvance( goal ) ) return false;
		if ( objective < 0 || stageGoal >= 0 ) return true;
		return index.distances.To( objective, goal ) < AgPBZE::Unreachable;
	};

	const auto beforeCrossing = [&]( const CUtlVector<int> &path ) {
		for ( int i = 0; i < path.Count(); ++i )
			if ( path[i] == objective || needsCrossing( path[i] ) ) return false;
		return true;
	};

	// CS-EBOT 2333562 FindGoalHuman samples authored ZMHMCAMP points before
	// infection. In ZE, reaching the chosen point resumes the evacuation stage.
	// A live team portal may drop players directly into the next shelter.
	// Walk to an existing marked entrance. Its destination is never used
	// as a walked edge or credited before a real position change.
	const AgPBPath *shelter = waypoints.Get( stageGoal );
	if ( !searching && !threat && reached && shelter && reached != shelter &&
	     ( reached->flags & AgPB_WP_CAMP ) && ( shelter->flags & AgPB_WP_CAMP ) )
	{
		const auto &io = AgPB_RouteIO();
		int entrance = -1;
		uintp trigger = (uintp)INVALID_EHANDLE_INDEX;
		float best = ( origin - shelter->origin ).Length2D() - 512.0f;
		for ( const auto &portal : io.shortcuts )
		{
			const auto &dest = io.entities[portal.destination].origin;
			const Vector delta = Vector( dest.x, dest.y, dest.z ) - shelter->origin;
			if ( delta.Length2D() > shelter->radius || std::abs( delta.z ) > AgPB_HullStandHeight() ) continue;
			edict_t *entity = AgPB_MapInstance( m_Ctx, portal.source );
			ICollideable *shape = entity ? entity->GetCollideable() : NULL;
			if ( !shape || !( shape->GetSolidFlags() & FSOLID_TRIGGER ) ) continue;
			const Vector center = shape->GetCollisionOrigin();
			const int stand = waypoints.FindNearest( center, 112.0f );
			const AgPBPath *point = waypoints.Get( stand );
			if ( !point || stand == blocked || point->mesh || !( point->flags & AgPB_WP_CROSSING ) ) continue;
			const float distance = ( point->origin - origin ).Length2D();
			if ( distance >= best || ( center - point->origin ).Length2DSqr() > 32 * 32 ) continue;
			Ray_t ray;
			// A low overhead volume may clear the standing hull by a few units.
			ray.Init( point->origin, point->origin + Vector( 0, 0, 32 ),
			          Vector( -16, -16, 1 ), Vector( 16, 16, AgPB_HullStandHeight() ) );
			trace_t hit;
			m_Ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, shape, &hit );
			if ( !hit.DidHit() ) continue;
			entrance = stand;
			trigger = AgPB_RefEHandle( entity );
			best = distance;
		}
		CUtlVector<int> shortcut;
		float cost = 0;
		if ( entrance >= 0 && findLeg( entrance, shortcut, AgPB_NoTransport, &cost ) &&
		     cost + 256 < ( origin - shelter->origin ).Length2D() && beforeCrossing( shortcut ) &&
		     AdoptZERoute( entrance, shortcut, now, false, AgPB_NoTransport ) )
		{
			m_ZE.escapeObjective = entrance;
			m_ZE.escapeWaitExit = stageGoal;
			m_ZE.shortcut = trigger;
			RouteReport( "ze return portal: entrance=%d shelter=%d", entrance, stageGoal );
			return true;
		}
	}

	if ( opening && resume < 0 && objective >= 0 )
	{
		int candidates = 0;
		for ( int goal : index.opening )
		{
			if ( !leadsOnward( goal ) ) continue;
			CUtlVector<int> path;
			if ( !findLeg( goal, path, AgPB_AnyTransport, NULL, false ) ||
			     !beforeCrossing( path ) || !safeApproach( path ) ) continue;
			if ( ++candidates == 1 || RandomInt( 1, candidates ) == 1 ) m_ZE.escapeLocalGoal = goal;
		}
		if ( candidates > 0 )
		{
			m_ZE.escapeLocalChosen = true;
			RouteReport( "ze opening target: objective=%d local=%d candidates=%d",
				objective, m_ZE.escapeLocalGoal, candidates );
		}
	}
	if ( m_ZE.escapeLocalGoal >= 0 )
	{
		CUtlVector<int> path;
		if ( leadsOnward( m_ZE.escapeLocalGoal ) &&
		     findLeg( m_ZE.escapeLocalGoal, path, AgPB_AnyTransport, NULL ) &&
		     beforeCrossing( path ) && safeApproach( path ) && adoptLeg( path, -1, 0 ) ) return true;
		m_ZE.escapeLocalGoal = -1;
	}
	// A selected rescue branch becomes a constraint once its carrier is ready.
	const int pickup = m_ZE.escapeTransport;
	const int allowed = m_ZE.escapeWaiting && waypoints.IsValid( pickup ) && atDeparture[pickup] ?
		pickup : AgPB_AnyTransport;
	CUtlVector<int> direct;
	AgPBBlockedApproach approach( index.distances );
	char error[160];
	const bool pathOpen = objective >= 0 && FindRouteCandidate( objective, direct, error, sizeof( error ),
		blocked, allowed, entry, NULL, true, searching ? NULL : &approach );
	if ( pathOpen && safeApproach( direct ) && adoptLeg( direct, -1, 0 ) ) return true;
	if ( !pathOpen && approach.path.Count() && safeApproach( approach.path, approach.next ) &&
	     beforeCrossing( approach.path ) && routePrefix( approach.path ).transport < 0 )
	{
		// A solid gate can also invalidate a FALLCHECK sample. Only a
		// live gate with a passage dependency justifies this partial leg.
		const int stop = approach.path.Tail();
		const Vector start = waypoints.Get( stop )->origin, end = waypoints.Get( approach.next )->origin;
		unsigned int leg = 0;
		if ( !waypoints.IsConnected( stop, approach.next, &leg ) ) return false;
		const bool jump = ( leg & AgPB_PATH_JUMP ) != 0;
		Vector from = start, to = end;
		float distance;
		edict_t *gate = jump ? NULL : AgPB_BlockedGate( m_Ctx, m_pEdict, start, &end, 1,
			( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0, from, to, distance, true );
		const bool missingFloor = !gate;
		if ( missingFloor )
		{
			// A jump needs a landing, not ground under the arc.
			gate = AgPB_MissingFloor( m_Ctx, jump ? end : start, end );
			from = start;
			to = end;
		}
		if ( gate ) leaveLanding( approach.path );
		if ( gate && AdoptZERoute( stop, approach.path, now, threat != NULL, AgPB_NoTransport ) )
		{
			m_ZE.gateApproach = true;
			m_ZE.control.missingFloor = missingFloor;
			m_ZE.control.gate = AgPB_RefEHandle( gate );
			m_ZE.control.from = from;
			m_ZE.control.to = to;
			RouteReport( "ze gate approach: entry=%d stop=%d next=%d gate=%d objective=%d floor=%d", approach.path[0],
				stop, approach.next, NetVar_HandleEntry( m_ZE.control.gate ), objective, int( missingFloor ) );
			return true;
		}
	}
	if ( stageGoal >= 0 )
	{
		// A moving objective can have several authored stops in the same
		// stage. Follow them in file order only until the way ahead opens.
		if ( !pathOpen && threat == NULL && blocked != stageGoal && reached != NULL &&
		     ( reached->flags & AgPB_WP_HUMAN_START ) == 0 && completed > 0 )
		{
			for ( int stop : stages )
			{
				if ( waypoints.Get( stop )->mesh != completed || m_ZE.escapeCrossings.HasElement( stop ) ) continue;
				CUtlVector<int> detour;
				if ( findLeg( stop, detour, AgPB_NoTransport, NULL ) && adoptLeg( detour, -1, 0 ) ) return true;
			}
		}
		// Never skip a closed gate to choose a later boat or evacuation point.
		return false;
	}

	// A timed carrier can make the objective unreachable for now. Keep its
	// authored forward crossings and embarkation points as staging locations.
	AgPBZE::CrossingRoute selected;
	CUtlVector<int> selectedPath;
	const auto consider = [&]( const CUtlVector<int> &path, int goal, int transport, float approach, float onward,
	                             AgPBZE::CrossingRoute &best, CUtlVector<int> &bestPath ) {
		if ( !safeApproach( path ) ) return false;
		const AgPBZE::CrossingRoute candidate = { goal, transport, approach, onward };
		if ( !candidate.PreferredTo( best ) ) return false;
		best = candidate;
		bestPath = path;
		return true;
	};
	std::vector<bool> destinations( count, false );
	for ( int terminal : terminals ) destinations[terminal] = true;
	std::vector<int> futureCarriers;
	for ( int carrier : carriers )
	{
		const AgPBPath *transport = waypoints.Get( carrier );
		const bool ready = atDeparture[carrier];
		CUtlVector<int> boarding;
		float boardingCost = AgPBZE::Unreachable;
		if ( ready ) findLeg( carrier, boarding, carrier, &boardingCost );
		bool advances = false;
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			const int goal = transport->index[slot];
			if ( ( transport->connectionFlags[slot] & ( AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) ) != 0 ||
			     !leadsOnward( goal ) ) continue;
			advances = true;
			destinations[goal] = true;
			if ( boarding.Count() > 0 && consider( boarding, goal, carrier, boardingCost, distanceAfter( goal ), selected, selectedPath ) )
				selectedPath.AddToTail( goal );
		}
		if ( ready || !advances || remaining.empty() ) continue;
		// Some rescue carriers start the round parked at their arrival pose.
		if ( m_ZE.escapeDepartures.HasElement( carrier ) && AgPB_TransportAtArrival( m_Ctx, carrier ) ) continue;
		futureCarriers.push_back( carrier );
	}
	for ( int goal = 0; goal < count; ++goal )
	{
		if ( !destinations[goal] || !leadsOnward( goal ) ) continue;
		CUtlVector<int> fixed;
		float approachCost;
		if ( findLeg( goal, fixed, AgPB_NoTransport, &approachCost ) )
			consider( fixed, goal, -1, approachCost, distanceAfter( goal ), selected, selectedPath );
	}
	const bool waiting = selected.goal < 0;
	int waitCandidates = 0;
	if ( waiting )
	{
		for ( int carrier : futureCarriers )
		{
			AgPBZE::CrossingRoute carrierWait;
			CUtlVector<int> carrierPath;
			for ( const AgPBZE::StageLink &link : incoming[carrier] )
			{
				const int embark = link.from;
				if ( !SafeTerminal( waypoints.Get( embark ) ) ||
				     ( searching && embark != checkpoint && !canAdvance( embark ) ) ||
				     embark == blocked ) continue;
				CUtlVector<int> approach;
				float approachCost;
				if ( findLeg( embark, approach, AgPB_NoTransport, &approachCost ) )
					consider( approach, embark, carrier, approachCost, distanceAfter( embark ), carrierWait, carrierPath );
			}
			if ( carrierWait.goal < 0 ) continue;
			++waitCandidates;
			// Pick one approach per carrier before sampling the available approaches.
			const bool choose = searching ? carrierWait.PreferredTo( selected ) :
				( waitCandidates == 1 || RandomInt( 1, waitCandidates ) == 1 );
			if ( !choose ) continue;
			selected = carrierWait;
			selectedPath.Swap( carrierPath );
		}
		if ( selected.goal < 0 || ( IsZEHoldingPosition() && m_ZE.goal == selected.goal ) ) return false;
		if ( searching && selected.goal == m_ZE.escapeCheckpoint && selected.goal == entry && m_ZE.escapeWaiting )
			return true;
	}
	return adoptLeg( selectedPath, waiting ? selected.transport : -1, waitCandidates );
}

bool CAgPB::IsZEHelicopterWaitGoal( int waypoint ) const
{
	return m_ZE.role == AgPBZRRole::Human && m_ZE.escapeWaiting && waypoint == m_ZE.goal &&
		IsHelicopterWaitStation( BotWaypoints(), waypoint, m_ZE.escapeTransport );
}

float CAgPB::ZEHelicopterWaitRange( const AgPBPath &station ) const
{
	const float radius = (float)station.radius;
	return m_ZE.helicopterWaitStandChosen ?
		MAX( radius, ( m_ZE.helicopterWaitStand - station.origin ).Length2D() + AgPBTerminal::MinRadius ) : radius;
}

void CAgPB::UpdateZEHelicopterWaitStand( CGlobalVars *globals, CBotCmd &cmd, const AgPBPath &station )
{
	const Vector here = m_pInfo->GetAbsOrigin();
	const bool crouch = NavigationRequiresCrouch( station.flags ) || ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	const float radius = (float)station.radius;
	if ( radius <= 0.0f || m_Ctx.pTrace == NULL || GetNetVarInt( "movetype", MOVETYPE_NONE ) != MOVETYPE_WALK ||
	     GetNetVarInt( "m_nWaterLevel" ) >= 2 ) return;
	if ( !m_ZE.helicopterWaitStandChosen )
	{
		// CS-EBOT 2333562 FindFriendsAndEnemiens counts each visible peer
		// that sets a new nearest waypoint distance in client order.
		CAgPBWaypoints &waypoints = BotWaypoints();
		CUtlVector<float> distances;
		CUtlVector<short> parents;
		waypoints.ComputeDistances( m_ZE.goal, distances, parents );
		const Vector eyes = here + GetNetVarVector( "m_vecViewOffset" );
		CZEWaitVisibilityFilter filter( globals->maxClients );
		int friends = 0;
		float nearest = AgPB_WP_DIST_INF;
		for ( int slot = 1; slot <= globals->maxClients; ++slot )
		{
			edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
			IPlayerInfo *peer = entity != m_pEdict ? ZEPlayer( entity, AgPBZRRole::Human ) : NULL;
			if ( peer == NULL || ( AgPB_ReadNetVarInt( entity, "m_fFlags" ) & FL_NOTARGET ) != 0 ) continue;
			const Vector position = peer->GetAbsOrigin();
			if ( !position.IsValid() ) continue;
			const int index = waypoints.FindNearest( position );
			const AgPBPath *point = waypoints.Get( index );
			if ( point == NULL || index >= distances.Count() ) continue;
			const float distance = distances[index] < AgPB_WP_DIST_INF ? distances[index] :
				( point->origin - station.origin ).Length();
			const Vector peerEyes = position + AgPB_ReadNetVarVector( entity, "m_vecViewOffset" );
			if ( distance >= nearest || !eyes.IsValid() || !peerEyes.IsValid() ) continue;
			Ray_t ray;
			ray.Init( eyes, peerEyes );
			trace_t hit;
			m_Ctx.pTrace->TraceRay( ray, MASK_VISIBLE, &filter, &hit );
			if ( hit.DidHit() ) continue;
			++friends;
			nearest = distance;
		}
		// SetWaypointOrigin samples the terminal's two axes once on entry.
		Vector point = station.origin;
		point.x += RandomFloat( -radius, radius );
		point.y += RandomFloat( -radius, radius );
		if ( friends > 0 )
		{
			const float crowdRadius = (float)( friends * friends );
			point.x += RandomFloat( -crowdRadius, crowdRadius );
			point.y += RandomFloat( -crowdRadius, crowdRadius );
		}
		const bool valid = AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, here, point, crouch, stepSize ) &&
			AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, point, station.origin, crouch, stepSize );
		m_ZE.helicopterWaitStand = valid ? point : station.origin;
		m_ZE.helicopterWaitStandChosen = true;
		const Vector &stand = m_ZE.helicopterWaitStand;
		RouteReport( "ze helicopter wait: waypoint=#%d stand=(%.2f %.2f %.2f) friends=%d fallback=%d",
			m_ZE.goal, stand.x, stand.y, stand.z, friends, valid ? 0 : 1 );
	}

	MoveToZEStand( globals, cmd, m_ZE.helicopterWaitStand, crouch, stepSize );
}

void CAgPB::MoveToZEStand( CGlobalVars *globals, CBotCmd &cmd, const Vector &stand, bool crouch, float stepSize )
{
	const Vector here = m_pInfo->GetAbsOrigin();
	const Vector delta = stand - here;
	const bool inside = AgPBTerminal::ControlPositionInside( delta.x, delta.y, delta.z, AgPBTerminal::MinRadius, true );
	const float distance = delta.Length2D();
	if ( !inside && distance > 0.01f )
	{
		const Vector step = here + delta * ( MIN( distance, AgPB_HULL_RADIUS ) / distance );
		if ( !AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, here, step, crouch, stepSize ) ) return;
	}
	const Vector velocity = GetNetVarVector( "m_vecVelocity" );
	static ConVarRef acceleration( "sv_accelerate" ), friction( "sv_friction" ), stopSpeed( "sv_stopspeed" );
	const AgPBTerminal::Wish wish = AgPBTerminal::ComputeWish( delta.x, delta.y, velocity.x, velocity.y,
		globals->interval_per_tick, acceleration.IsValid() ? acceleration.GetFloat() : 5.0f,
		friction.IsValid() ? friction.GetFloat() : 4.0f, stopSpeed.IsValid() ? stopSpeed.GetFloat() : 100.0f, 130.0f, inside );
	const AgPBMovement::LocalWish local = AgPBMovement::WorldToLocal( wish.x, wish.y, cmd.viewangles.y );
	cmd.forwardmove = local.forward;
	cmd.sidemove = local.side;
	if ( crouch ) cmd.buttons |= IN_DUCK;
}

int CAgPB::ZEClientWaypoint( edict_t *entity, const Vector &position ) const
{
	// CS-EBOT 2333562 UpdateClientData keeps a usable current bot waypoint
	// and otherwise looks up the entity's nearest waypoint.
	CAgPBWaypoints &waypoints = BotWaypoints();
	CAgPBManager &bots = AgPB_Bots();
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *bot = bots.Get( i );
		if ( bot->Edict() != entity ) continue;
		const int carrier = bot->SupportedTransportWaypoint();
		if ( carrier >= 0 ) return carrier;
		const int index = bot->RouteNode( bot->m_iRouteIndex );
		const AgPBPath *node = waypoints.Get( index );
		if ( node != NULL && bot->m_flStuckRecoveryUntil <= 0.0f &&
		     bot->CanWalkToTaskPosition( node->origin, NavigationRequiresCrouch( node->flags ) ||
			( bot->GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0 ) ) return index;
		const int reachable = bot->FindZERouteEntry();
		if ( reachable >= 0 ) return reachable;
		break;
	}
	return waypoints.FindNearest( position );
}

bool CAgPB::PlanZEZombie( float now, const ZESighting *target, int targetWaypoint )
{
	if ( target == NULL ) return PlanZEZombieSearch( now );
	if ( !BotWaypoints().IsPassable( targetWaypoint, WaypointTeam() ) ||
	     ( targetWaypoint == m_ZE.blockedGoal && now < m_ZE.blockedUntil ) ) return false;
	if ( !m_ZE.pursuing || targetWaypoint != m_ZE.goal || !HasRoute() || m_uRouteTaskToken != m_ZE.task )
	{
		char error[160];
		CUtlVector<int> path;
		if ( !FindRouteCandidate( targetWaypoint, path, error, sizeof( error ), -1, AgPB_AnyTransport, -1, NULL, true ) )
		{
			if ( !HasRoute() && now >= m_ZE.chaseReportAt )
			{
				const Vector here = m_pInfo->GetAbsOrigin();
				RouteReport( "ze chase failed at %.0f %.0f %.0f: %s", here.x, here.y, here.z, error );
				m_ZE.chaseReportAt = now + 2.0f;
			}
			return false;
		}

		const int previous = RouteNode( m_iRouteIndex - 1 ), current = RouteNode( m_iRouteIndex );
		const int shared = AgPBZEPursuit::SharedHop( previous, current, path.Base(), path.Count() );
		AgPBTask &move = m_Tasks.Current();
		const CAgPBWaypoints &wp = BotWaypoints();
		// Spotting the first human during a search must not send us back
		// to an entry we have already passed.
		const bool onFoot = m_ZE.pursuing || ( m_ZE.escaping && m_ZE.escapeTransport < 0 && !m_ZE.escapeWaiting );
		if ( shared >= 0 && onFoot && m_ZE.task && move.token == m_ZE.task &&
		     m_uRouteTaskToken == m_ZE.task && move.id == AgPBTaskId::MoveToPosition &&
		     SafeTerminal( wp.Get( current ) ) && m_flStuckRecoveryUntil <= 0.0f &&
		     m_iRouteIndex + path.Count() - shared <= wp.Count() &&
		     ( previous >= 0 || shared == 0 || CanWalkToTaskPosition( wp.Get( current )->origin, false ) ) )
		{
			// The same live hop retains its movement, progress timer and
			// task ownership. A real fork still gets the newly planned entry.
			m_vecRoute.RemoveMultipleFromTail( m_vecRoute.Count() - m_iRouteIndex - 1 );
			for ( int i = shared + 1; i < path.Count(); ++i ) m_vecRoute.AddToTail( path[i] );
			m_ZE.goal = m_iGoalWaypoint = move.waypoint = targetWaypoint;
			m_ZE.escaping = false;
			m_iRouteAllowedTransport = AgPB_AnyTransport;
			m_flRouteSettleSince = -1.0f;
			m_Tasks.RenewDeadline( m_ZE.task, now + 60.0f );
		}
		else if ( !AdoptZERoute( targetWaypoint, path, now, false ) ) return false;
	}
	m_ZE.pursuing = true;
	m_ZE.pursuit = *target;
	return true;
}

bool CAgPB::ZEGroundMove( const Vector &step, CBotCmd &cmd ) const
{
	if ( GetNetVarInt( "movetype", MOVETYPE_NONE ) != MOVETYPE_WALK ||
	     GetNetVarInt( "m_nWaterLevel" ) >= 2 ) return false;
	const Vector here = m_pInfo->GetAbsOrigin();
	const Vector delta = step - here;
	const float length = delta.Length2D();
	if ( !delta.IsValid() || length < 6.0f || length > 240.0f || std::abs( delta.z ) > 32.0f ) return false;
	const bool crouch = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	if ( !CanWalkToTaskPosition( step, crouch ) ) return false;
	QAngle yaw;
	VectorAngles( Vector( delta.x, delta.y, 0.0f ), yaw );
	cmd.viewangles.Init( 0.0f, yaw.y, 0.0f );
	cmd.forwardmove = clamp( length * 6.0f, 105.0f, 250.0f );
	if ( crouch ) cmd.buttons |= IN_DUCK;
	return true;
}

// Only a known gate can justify leaving the current escape leg. The graph
// describes possible causes; it cannot assert a button fired or a door moved.
bool CAgPB::UpdateZEControl( float now, CBotCmd &cmd, bool duck, bool scan )
{
	ZEControl &active = m_ZE.control;
	const bool assigned = NetVar_HandleIsValid( active.target );
	if ( !assigned && !scan ) return false;
	CAgPBWaypoints &waypoints = BotWaypoints();
	const Vector here = m_pInfo->GetAbsOrigin();
	const float height = duck ? AgPB_HullDuckHeight() : AgPB_HullStandHeight();
	Vector eyeOffset = GetNetVarVector( "m_vecViewOffset" );
	if ( eyeOffset.z <= 0 || !eyeOffset.IsValid() ) eyeOffset.Init( 0, 0, height - 4 );
	const Vector eye = here + eyeOffset;
	edict_t *gate = NULL;
	float gateDistance = AgPBZE::Unreachable;
	Vector ahead[12];
	int count = 0;
	Vector from = here, to = here;
	// Forecast from eye height along the actual turns. At normal running
	// speed two samples leave time for one scan interval and braking.
	const auto losingShot = [&]( const AgPBObstacle &wall ) {
		Vector start = here;
		float travelled = 0;
		float sample = 64.0f;
		for ( int i = 0; i < count && sample <= 112.0f; ++i )
		{
			Vector direction = ahead[i] - start;
			const float length = VectorNormalize( direction );
			while ( sample <= travelled + length && sample <= 112.0f && sample < gateDistance )
			{
				const Vector future = start + direction * ( sample - travelled ) + eyeOffset;
				if ( !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, wall.entity, future, wall.center, true ) &&
				     ( wall.aimPosition == wall.center ||
				       !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, wall.entity, future, wall.aimPosition, true ) ) )
					return true;
				sample += 48.0f;
			}
			travelled += length;
			start = ahead[i];
		}
		return false;
	};
	const auto finish = [&]() {
		if ( active.detour )
		{
			// This leg never counts as a crossing, transport or checkpoint.
			ClearRoute();
			m_ZE.planAt = now;
		}
		else active = ZEControl();
	};
	if ( assigned )
	{
		gate = HandleToEdict( active.gate );
		from = active.from;
		to = active.to;
		if ( now >= active.until || !HandleToEdict( active.target ) ||
		     !AgPB_GateClosed( m_Ctx, gate, active.from, active.to, duck, active.missingFloor ) )
		{
			finish();
			return false;
		}
		if ( active.detour && !scan && RouteNode( m_iRouteIndex + 1 ) >= 0 ) return false;
	}
	else if ( m_ZE.guardWait.inside )
	{
		gate = HandleToEdict( m_ZE.guardWait.portal );
		if ( !gate ) return false;
		gateDistance = 0;
	}
	else
	{
		for ( int i = m_iRouteIndex; i < RouteCount() && count < ARRAYSIZE( ahead ); ++i )
		{
			const AgPBPath *node = waypoints.Get( RouteNode( i ) );
			unsigned int leg = 0;
			if ( i > 0 ) waypoints.IsConnected( RouteNode( i - 1 ), RouteNode( i ), &leg );
			if ( !SafeTerminal( node ) || ( leg & ( AgPB_PATH_JUMP | AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) ) ) break;
			ahead[count] = node->origin;
			if ( i == m_iRouteIndex && i == m_iWalkOffsetIndex ) ahead[count] += m_vWalkOffset;
			++count;
		}
		if ( m_uBreakTaskToken )
		{
			// A moving shooter rechecks only its own line on slow think.
			// Keep the route command until the last safe angle or the gate.
			AgPBObstacle shot;
			shot.entity = HandleToEdict( m_uBreakHandle );
			shot.center = shot.aimPosition = m_vBreakHit;
			gateDistance = ( active.from - here ).Length();
			active.walkFire = shot.entity && gateDistance > 144.0f && !losingShot( shot );
			return false;
		}
		gate = AgPB_BlockedGate( m_Ctx, m_pEdict, here, ahead, MIN( count, 4 ), duck, from, to, gateDistance );
		const bool pending = m_ZE.gateApproach && NetVar_HandleIsValid( active.gate );
		if ( gate && pending && AgPB_RefEHandle( gate ) != active.gate )
			active = ZEControl();
		if ( !gate && pending )
		{
			gate = HandleToEdict( active.gate );
			if ( !AgPB_GateClosed( m_Ctx, gate, active.from, active.to, duck, active.missingFloor ) )
			{
				active = ZEControl();
				return false;
			}
			from = active.from;
			to = active.to;
			gateDistance = ( from - here ).Length();
		}
		const AgPBPath *entrance = waypoints.Get( m_ZE.escapeObjective );
		if ( !gate && entrance && m_ZE.escapeWaitExit >= 0 &&
		     ( here - entrance->origin ).LengthSqr() < 512.0f * 512.0f )
		{
			ICollideable *trigger = AgPB_TeleportAt( m_Ctx, entrance->origin );
			if ( trigger && trigger->GetEntityHandle() && !( trigger->GetSolidFlags() & FSOLID_TRIGGER ) )
			{
				gate = HandleToEdict( NetVar_HandleValue( trigger->GetEntityHandle()->GetRefEHandle() ) );
				if ( gate ) gateDistance = ( entrance->origin - here ).Length();
			}
		}
	}

	std::vector<AgPBRouteControl> options;
	const bool missingFloor = gate && active.missingFloor;
	AgPB_RouteControls( m_Ctx, m_pEdict, eye, gate, options, missingFloor );
	const AgPBPath *goal = waypoints.Get( m_ZE.goal );
	const bool atCrossing = goal && ( goal->flags & AgPB_WP_CROSSING ) &&
		( goal->origin - here ).LengthSqr() <= 144.0f * 144.0f;
	const bool closeGate = gate && ( assigned || gateDistance <= 144.0f );
	const bool blockedRoute = m_ZE.gateApproach && gate && AgPB_RefEHandle( gate ) == active.gate;
	std::vector<AgPBRouteSpan> spans;
	const auto laterGate = [&]( int source, AgPBRouteSpan &blocked ) -> edict_t * {
		if ( spans.empty() )
		{
			const auto &stages = TeamRouteIndex( waypoints, WaypointTeam() ).stages;
			spans.reserve( count + stages.size() );
			for ( int i = 0; i < count; ++i )
				spans.push_back( { i ? ahead[i-1] : here, ahead[i] } );
			const AgPBPath *stage = waypoints.Get( m_ZE.escapeObjective );
			if ( stage && stage->mesh )
			{
				for ( int i : stages )
				{
					const AgPBPath *node = waypoints.Get( i );
					if ( node->mesh > stage->mesh ) spans.push_back( { node->origin, node->origin } );
				}
			}
		}
		return AgPB_StageGate( m_Ctx, source, spans, duck, blocked );
	};
	const AgPBRouteControl *best = NULL;
	bool walkFire = false;
	edict_t *shotGate = NULL;
	AgPBRouteSpan shotSpan{ here, here };
	float cost = AgPBZE::Unreachable;
	for ( const auto &control : options )
	{
		const AgPBObstacle &wall = control.target;
		if ( assigned && wall.handle != active.target ) continue;
		if ( !assigned && now < m_ZE.retryControlAt && wall.handle == m_ZE.skippedControl ) continue;
		const bool shoot = control.action == AgPBIO::Action::Shoot;
		if ( blockedRoute && shoot && wall.visible ) active.shotGate = true;
		if ( m_ZE.rear.assigned && ( !shoot || !wall.visible ) ) continue;
		if ( shoot && CoverZEBreakers( wall, now, wall.visible ) ) continue;
		edict_t *later = NULL;
		bool moving = false;
		AgPBRouteSpan span{ here, here };
		if ( shoot && wall.visible )
		{
			const bool ready = closeGate || ( !gate && atCrossing );
			const bool pursued = now < m_ZE.rear.dangerUntil && !( blockedRoute && CanHoldZEGateShot( now ) );
			const auto decision = AgPBZE::PlanControlShot( ready, ( !ready || pursued ) && losingShot( wall ),
				m_ZE.nearLanding, pursued, count > 0 && !active.detour, blockedRoute );
			if ( decision == AgPBZE::ControlShot::Advance ) continue;
			moving = decision == AgPBZE::ControlShot::Moving;
			if ( !gate )
			{
				// The switch itself may be at the assigned crossing (including
				// overhead). Otherwise require a live blocker on a later stage.
				const bool local = goal && ( goal->flags & AgPB_WP_CROSSING ) &&
					( wall.center - goal->origin ).Length2DSqr() <= 192.0f * 192.0f;
				if ( !local && !( later = laterGate( control.source, span ) ) ) continue;
			}
		}
		else if ( ( !closeGate && !assigned ) || now < m_ZE.rear.dangerUntil ) continue;
		if ( !assigned && ( !shoot || !wall.visible ) )
		{
			// Leave other members free to press the remaining counter inputs.
			bool taken = false;
			CAgPBManager &bots = AgPB_Bots();
			for ( int i = 0; i < bots.Count(); ++i )
			{
				const CAgPB *peer = bots.Get( i );
				if ( peer != this && peer->m_ZE.role == AgPBZRRole::Human && peer->IsAlive() &&
				     peer->m_ZE.control.target == wall.handle && peer->m_ZE.control.until > now )
				{ taken = true; break; }
			}
			if ( taken ) continue;
		}
		if ( !gate && !wall.visible ) continue;
		if ( !assigned && ( !shoot || !wall.visible ) && now < m_ZE.controlScanAt ) continue;
		const float score = wall.pathDistance + control.steps * 64.0f -
			( shoot && wall.visible ? 8192.0f : 0.0f );
		if ( score < cost )
		{
			cost = score;
			best = &control;
			walkFire = moving;
			shotGate = later;
			shotSpan = span;
		}
	}
	if ( !best )
	{
		if ( assigned ) finish();
		return false;
	}
	const AgPBObstacle &wall = best->target;
	const bool shoot = best->action == AgPBIO::Action::Shoot;
	if ( shoot && wall.visible )
	{
		if ( !HasRoute() )
		{
			const int point = waypoints.IsValid( m_ZE.goal ) ? m_ZE.goal : FindZERouteEntry();
			if ( point < 0 ) return false;
			const int waitExit = m_ZE.escapeWaitExit;
			CUtlVector<int> stay;
			stay.AddToTail( point );
			if ( !AdoptZERoute( point, stay, now, false, AgPB_NoTransport ) ) return false;
			m_ZE.escapeWaitExit = waitExit;
			active.detour = true;
		}
		if ( BeginBreakable( wall, now, duck ) )
		{
			m_ZE.crossingBrush = wall.handle;
			active.walkFire = blockedRoute && walkFire;
			active.missingFloor = missingFloor;
			if ( shotGate )
			{
				active.gate = AgPB_RefEHandle( shotGate );
				active.from = shotSpan.from;
				active.to = shotSpan.to;
			}
			else if ( gate )
			{
				active.gate = AgPB_RefEHandle( gate );
				active.from = from;
				active.to = to;
			}
		}
		return false;
	}
	if ( !gate ) return false;

	const bool use = best->action == AgPBIO::Action::Use;
	const bool portal = !V_stricmp( gate->GetClassName(), "trigger_teleport" );
	const auto select = [&]( bool detour, float duration ) {
		active.target = wall.handle;
		active.missingFloor = missingFloor;
		active.gate = AgPB_RefEHandle( gate );
		active.from = from;
		active.to = to;
		active.until = now + duration;
		active.detour = detour;
	};
	if ( !shoot && wall.pathDistance < 240.0f )
	{
		bool touched = false;
		Vector delta = wall.aimPosition - here;
		delta.z = 0;
		const float distance = VectorNormalize( delta );
		const bool solidTouch = !use && AgPB_BlocksWalkHull( wall.entity->GetCollideable() );
		if ( !use )
		{
			Ray_t hull;
			hull.Init( here, solidTouch ? here + delta * 2.0f : here,
			           Vector( -16, -16, 1 ), Vector( 16, 16, height - 1 ) );
			trace_t contact;
			m_Ctx.pTrace->ClipRayToCollideable( hull, MASK_ALL, wall.entity->GetCollideable(), &contact );
			touched = contact.DidHit();
		}
		const bool inReach = use && wall.visible && wall.pathDistance <= 64.0f;
		const float walk = use ? distance - 36.0f : solidTouch ? distance - 18.0f : distance + 8.0f;
		if ( m_ZE.guardWait.inside && !inReach && ( !touched || solidTouch ) )
		{
			// A stale touch or push must not pull defenders back through
			// the edge. An outside opener can still operate this control.
			const Vector step = delta * MAX( walk, 48.0f );
			if ( !portal || ZEClosingOnThreat( step, now ) ||
			     !AgPB_InsideTeleport( m_Ctx, gate->GetCollideable(), here, here + step ) )
			{
				if ( assigned ) finish();
				return false;
			}
		}
		if ( touched || inReach )
		{
			if ( use )
			{
				VectorAngles( wall.aimPosition - eye, cmd.viewangles );
				cmd.viewangles.x = clamp( AngleNormalize( cmd.viewangles.x ), -89.0f, 89.0f );
				cmd.buttons |= IN_USE;
			}
			else if ( solidTouch )
			{
				VectorAngles( delta, cmd.viewangles );
				cmd.forwardmove = 110.0f;
			}
			AgPB_AttemptedControl( wall.handle, best->delay );
			RouteReport( "ze %s: ent=%d gate=%d steps=%d counter=%d delay=%.2f",
				use ? "use" : "touch", NetVar_HandleEntry( wall.handle ), NetVar_HandleEntry( AgPB_RefEHandle( gate ) ),
				best->steps, best->counter, best->delay );
			ResetRouteProgress( now );
			finish();
			return true;
		}
		// A solid touch door needs a final push into the face. Never ask
		// the ground validator for a destination inside a solid brush.
		if ( solidTouch && distance <= 27.0f && distance > 0 )
		{
			VectorAngles( delta, cmd.viewangles );
			cmd.forwardmove = 110.0f;
			if ( !assigned ) select( false, 1.0f );
			return true;
		}
		if ( walk >= 6.0f && ZEGroundMove( here + delta * walk, cmd ) )
		{
			if ( !assigned ) select( false, 3.0f );
			ResetRouteProgress( now );
			return true;
		}
	}

	// Do not displace a waiting defender across a portal. For a closed solid
	// gate use only authored reachable approaches on this side of the gate.
	if ( assigned || portal || !HasRoute() ) return false;
	m_ZE.controlScanAt = now + 1.0f;
	const int team = WaypointTeam();
	const int entry = FindZERouteEntry();
	if ( entry < 0 ) return false;
	// A close point may be on a different floor or behind the very gate
	// we want to open. Rank by geometry, then try alternate reachable spots.
	struct Spot { float cost; int index; };
	std::vector<Spot> candidates;
	const Vector aim = shoot ? wall.center : wall.aimPosition;
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( i );
		if ( i == entry || !SafeTerminal( node ) || !waypoints.IsPassable( i, team ) ||
		     ( node->flags & AgPB_WP_GOAL ) || node->mesh != 0 ) continue;
		if ( shoot && AgPB_RouteIO().NearZombieLanding( node->origin.x, node->origin.y, node->origin.z ) ) continue;
		const Vector offset = aim - node->origin;
		if ( shoot ? offset.LengthSqr() > 1536.0f * 1536.0f :
		     ( offset.Length2DSqr() > 210.0f * 210.0f || offset.z < -24 || offset.z > height + 60 ) ) continue;
		if ( TeleportExit( waypoints, i, team ) >= 0 ) continue;
		candidates.push_back( { shoot ? ( node->origin - here ).LengthSqr() : offset.LengthSqr(), i } );
	}
	std::sort( candidates.begin(), candidates.end(), []( const Spot &a, const Spot &b ) { return a.cost < b.cost; } );
	int attempts = 0;
	for ( const Spot &spot : candidates )
	{
		const Vector stand = waypoints.Get( spot.index )->origin;
		if ( shoot && !AgPB_ObstacleAimClear( m_Ctx, m_pEdict, wall.entity, stand + eyeOffset, aim ) ) continue;
		if ( use && !AgPB_UseAimClear( m_Ctx, m_pEdict, wall.entity, stand + eyeOffset, aim ) ) continue;
		if ( ++attempts > 6 ) break;
		CUtlVector<int> path;
		char error[160];
		if ( !FindRouteCandidate( spot.index, path, error, sizeof( error ), -1, AgPB_NoTransport, entry, NULL, true ) )
			continue;
		Vector previous = here;
		float distance = 0;
		bool safe = true;
		for ( int i = 0; i < path.Count(); ++i )
		{
			const AgPBPath *node = waypoints.Get( path[i] );
			if ( !node || ( i > 0 && ( node->mesh || TeleportExit( waypoints, path[i], team ) >= 0 ) ) ||
			     AgPB_GateClosed( m_Ctx, gate, previous, node->origin, duck ) )
			{
				safe = false;
				break;
			}
			distance += ( previous - node->origin ).Length();
			previous = node->origin;
		}
		if ( !safe ) continue;
		if ( !AdoptZERoute( spot.index, path, now, false, AgPB_NoTransport ) ) return false;
		select( true, 4.0f + distance / 100.0f );
		RouteReport( "ze control approach: ent=%d gate=%d waypoint=%d", NetVar_HandleEntry( active.target ),
		             NetVar_HandleEntry( active.gate ), spot.index );
		return false;
	}
	m_ZE.skippedControl = wall.handle;
	m_ZE.retryControlAt = now + 4.0f;
	return false;
}

bool CAgPB::ZEThreatCanReach( edict_t *threat, const Vector &position ) const
{
	IPlayerInfo *source = ZEPlayer( threat, AgPBZRRole::Zombie );
	if ( source == NULL ) return false;
	const Vector origin = m_pInfo->GetAbsOrigin();
	const Vector delta = position - origin;
	const float length = delta.Length2D();
	const bool nearFloor = std::abs( delta.z ) <= 24.0f;
	if ( length > ThreatRange || std::abs( delta.z ) > AgPB_HullStandHeight() ) return false;
	const float separation = MAX( 40.0f, PlayerHullSeparation( delta, length ) );
	if ( nearFloor && length < separation + 6.0f ) return true;
	const bool crouch = ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	if ( nearFloor && length > separation &&
	     CanWalkToTaskPosition( origin + delta * ( 1.0f - separation / length ), crouch ) ) return true;
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int start = waypoints.FindNearest( position, 96.0f );
	const int goal = waypoints.FindNearest( origin, 96.0f );
	const int team = AgPB_WaypointTeam( AgPBZRRole::Zombie );
	CUtlVector<int> path;
	if ( !waypoints.IsPassable( start, team ) || !waypoints.IsPassable( goal, team ) ||
	     !waypoints.FindPath( start, goal, path, team ) ) return false;
	float route = ( position - waypoints.Get( start )->origin ).Length() + ( origin - waypoints.Get( goal )->origin ).Length();
	for ( int i = 1; i < path.Count(); ++i )
		route += ( waypoints.Get( path[i] )->origin - waypoints.Get( path[i - 1] )->origin ).Length();
	return route <= ThreatRange + 80.0f;
}

void CAgPB::UpdateZECombatOverlay( CGlobalVars *globals, CBotCmd &cmd, edict_t *target )
{
	Vector forward, right;
	AngleVectors( QAngle( 0.0f, cmd.viewangles.y, 0.0f ), &forward, &right, NULL );
	Vector worldWish = forward * cmd.forwardmove + right * cmd.sidemove;
	// Turning to fire must not turn an old walking hop into a charge.
	// Only adjust ordinary escape steps. Never steer a jump, use or guard slot.
	if ( m_ZE.escaping && !m_ZE.guardWait.inside && m_ZE.guardWait.camp < 0 &&
	     !( cmd.buttons & ( IN_JUMP | IN_USE ) ) && !m_uBreakTaskToken &&
	     !NetVar_HandleIsValid( m_ZE.control.target ) && !NetVar_HandleIsValid( m_ZE.delivery.item ) &&
	     !NetVar_HandleIsValid( m_ZE.switches.button ) && ZEClosingOnThreat( worldWish, globals->curtime ) &&
	     ZEGuardGround() )
	{
		Vector toward = m_ZE.nearestThreat - m_pInfo->GetAbsOrigin();
		toward.z = 0;
		const float distance = VectorNormalize( toward );
		worldWish -= toward * DotProduct( toward, worldWish );
		if ( distance < ThreatRange ) worldWish -= toward * 160.0f;
		if ( !CanCombatStep( worldWish, ( cmd.buttons & IN_DUCK ) != 0, globals->interval_per_tick ) )
			worldWish.Init();
	}
	if ( !target && ( m_ZE.guardWait.camp >= 0 || m_ZE.guardWait.inside || ( m_ZE.rear.assigned && ZEGuardGround() ) ) )
		WatchZEApproach( globals, cmd );
	UpdateZECombat( globals, cmd, target, m_ZE.role );
	const AgPBMovement::LocalWish move = AgPBMovement::WorldToLocal( worldWish.x, worldWish.y, cmd.viewangles.y );
	cmd.forwardmove = move.forward;
	cmd.sidemove = move.side;
}

void CAgPB::ReleaseZEGoal( float now )
{
	if ( m_ZE.task != 0 )
	{
		if ( m_uRouteTaskToken == m_ZE.task ) ClearRoute();
		m_Tasks.RemoveToken( m_ZE.task );
	}
	m_ZE.task = 0;
	m_ZE.delivery = ZEDelivery();
	m_ZE.shortcut = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.switches.button = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.goal = -1;
	m_ZE.pursuit = ZESighting();
	m_ZE.retreating = m_ZE.holding = m_ZE.pursuing = false;
	m_ZE.escaping = false;
	m_ZE.guardWait = ZEGuardWait();
	m_ZE.gateApproach = false;
	m_ZE.escapeWaiting = false;
	m_ZE.escapeTransport = -1;
	m_ZE.escapeWaitExit = -1;
	m_ZE.crossingBrush = (uintp)INVALID_EHANDLE_INDEX;
	m_ZE.control = ZEControl();
	m_ZE.rear.Release( now );
	m_ZE.rear.assigned = false;
	m_ZE.helicopterWaitStandChosen = false;
}

void CAgPB::UpdateZE( CGlobalVars *globals, CBotCmd &cmd )
{
	if ( globals == NULL || !IsAlive() || m_Ctx.pEngine == NULL ) return;
	const int carriedBy = SupportedTransportWaypoint();
	const bool riding = carriedBy >= 0;
	const bool transportLeg = HasCommittedTransportLeg( carriedBy );
	const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
	if ( role != m_ZE.role )
	{
		const bool keepProgress = role != AgPBZRRole::Zombie && m_ZE.role != AgPBZRRole::Zombie;
		const int checkpoint = keepProgress ? m_ZE.escapeCheckpoint : -1;
		const int objective = keepProgress ? m_ZE.escapeObjective : -1;
		const int local = keepProgress ? m_ZE.escapeLocalGoal : -1;
		const bool localChosen = keepProgress && m_ZE.escapeLocalChosen;
		const bool escaped = keepProgress && m_ZE.escaped;
		CUtlVector<int> crossings;
		if ( keepProgress ) crossings.Swap( m_ZE.escapeCrossings );
		// Keep only the physical transfer to shore when the role changes.
		const bool continueCrossing = transportLeg && m_ZE.task != 0 && m_uRouteTaskToken == m_ZE.task;
		const auto task = continueCrossing ? m_ZE.task : 0;
		if ( continueCrossing )
		{
			const int afterExit = m_iRouteIndex + 2;
			if ( m_vecRoute.Count() > afterExit ) m_vecRoute.RemoveMultipleFromTail( m_vecRoute.Count() - afterExit );
			m_iGoalWaypoint = m_vecRoute.Tail();
			m_ZE.task = 0;
		}
		ResetZE();
		ClearCombat( "ze-role-change" );
		ResetWeaponSelection( "ze-role-change" );
		m_ZE.role = role;
		m_ZE.newChaseEntry = role == AgPBZRRole::Zombie;
		m_ZE.escapeCheckpoint = checkpoint;
		m_ZE.escapeObjective = objective;
		m_ZE.escapeLocalGoal = local;
		m_ZE.escapeLocalChosen = localChosen;
		m_ZE.escaped = escaped;
		m_ZE.escapeCrossings.Swap( crossings );
		if ( continueCrossing )
		{
			m_ZE.task = task;
			m_ZE.goal = m_iGoalWaypoint;
			m_ZE.escaping = role == AgPBZRRole::Human;
		}
	}
	if ( role == AgPBZRRole::Unknown ) return;
	const int team = AgPB_WaypointTeam( role );
	const float now = globals->curtime;
	const int flags = GetNetVarInt( "m_fFlags" );
	if ( AgPB_IsRoundFrozen() || ( flags & FL_FROZEN ) != 0 )
	{
		SuspendTaskActions( now );
		return;
	}
	const auto hold = [&]( int waypoint ) {
		AgPBTask task;
		task.id = AgPBTaskId::Pause;
		task.desire = AgPBTaskPriority::Pause;
		task.waypoint = waypoint;
		m_ZE.task = m_Tasks.Push( task );
		m_ZE.goal = waypoint;
		m_ZE.holding = m_ZE.task != 0;
	};
	CAgPBWaypoints &waypoints = BotWaypoints();
	m_Tasks.Expire( now );
	if ( m_ZE.task != 0 && ( m_Tasks.State( m_ZE.task ) == AgPBTaskState::Missing ||
	     ( !transportLeg && m_ZE.goal >= 0 && !waypoints.IsPassable( m_ZE.goal, team ) ) ) )
		ReleaseZEGoal( now );

	const Vector origin = m_pInfo->GetAbsOrigin();
	if ( !origin.IsValid() ) return;
	const Vector previousOrigin = m_ZE.lastOrigin;
	const bool relocated = AgPBZEPursuit::Relocated( now - m_ZE.lastOriginTime,
		( origin - previousOrigin ).LengthSqr(), riding );
	m_ZE.lastOrigin = origin;
	m_ZE.lastOriginTime = now;
	if ( role == AgPBZRRole::Zombie )
	{
		if ( relocated )
		{
			// Both a mother respawn and an AFK teleport can take place
			// after the new role was reported. The old floor is gone.
			RouteReport( "ze zombie relocated: old-hop=%d goal=%d", RouteNode( m_iRouteIndex ), m_ZE.goal );
			ReleaseZEGoal( now );
			m_ZE.sight = ZESighting();
			m_ZE.escapeCheckpoint = m_ZE.escapeObjective = m_ZE.blockedGoal = -1;
			m_ZE.escapeCrossings.RemoveAll();
			m_ZE.escapeDepartures.RemoveAll();
			m_ZE.newChaseEntry = true;
			m_ZE.trailCount = 0;
			m_ZE.returnStep = -1;
			m_ZE.lostChase = false;
			m_ZE.planAt = m_ZE.scanAt = now;
		}
		// ZR can immobilize a player without FL_FROZEN. Keep tracking
		// teleports but don't time out a walk the server has suspended.
		if ( !riding && GetNetVarInt( "movetype", MOVETYPE_WALK ) == MOVETYPE_NONE )
		{
			ResetRouteProgress( now );
			m_flRouteSettleSince = -1.0f;
			m_ZE.planAt = m_ZE.scanAt = now;
			return;
		}
		// A knockback can take us behind a corner with no direct entry
		// to the graph. Keep a bounded history of actual foot positions.
		if ( riding || transportLeg ) m_ZE.trailCount = 0;
		else if ( HasRoute() && ( flags & FL_ONGROUND ) && !m_Ladder.Active() &&
		          ( !m_ZE.trailCount || ( origin - m_ZE.chaseTrail[m_ZE.trailCount-1] ).LengthSqr() >= 48.0f * 48.0f ) )
		{
			if ( m_ZE.trailCount == ARRAYSIZE( m_ZE.chaseTrail ) )
			{
				--m_ZE.trailCount;
				for ( int i = 0; i < m_ZE.trailCount; ++i ) m_ZE.chaseTrail[i] = m_ZE.chaseTrail[i+1];
			}
			m_ZE.chaseTrail[m_ZE.trailCount++] = origin;
		}
	}
	const AgPBPath *gate = waypoints.Get( m_ZE.escapeObjective );
	int landing = m_ZE.escapeWaitExit;
	// Map I/O moves everybody touching the portal, including a bot that
	// couldn't adopt the approach. Never credit an exit by proximity alone.
	if ( relocated && landing < 0 && role == AgPBZRRole::Human && gate && gate->mesh &&
	     ( gate->flags & AgPB_WP_CROSSING ) && !transportLeg &&
	     AgPBZE::AtLandmark( ( previousOrigin - gate->origin ).Length2DSqr(),
	                         previousOrigin.z - gate->origin.z, AgPB_HullStandHeight() ) )
	{
		const int candidate = TeleportExit( waypoints, m_ZE.escapeObjective, team );
		ICollideable *portal = candidate >= 0 ? AgPB_TeleportAt( m_Ctx, gate->origin ) : NULL;
		if ( portal && ( portal->GetSolidFlags() & FSOLID_TRIGGER ) &&
		     AgPB_InsideTeleport( m_Ctx, portal, previousOrigin, previousOrigin ) )
			landing = candidate;
	}
	const AgPBPath *exit = waypoints.Get( landing );
	if ( exit != NULL && gate != NULL &&
	     AgPBZE::AtLandmark( ( origin - exit->origin ).Length2DSqr(), origin.z - exit->origin.z,
	                         AgPB_HullStandHeight() ) &&
	     ( origin - exit->origin ).LengthSqr() < ( origin - gate->origin ).LengthSqr() )
	{
		// Landmark teleports preserve the displacement from the entrance.
		// Drop the old route even if the map moved us before we settled.
		if ( m_ZE.escapeWaitExit < 0 )
			RouteReport( "ze teleport recovered: entrance=%d exit=%d", m_ZE.escapeObjective, landing );
		if ( !m_ZE.escapeCrossings.HasElement( m_ZE.escapeObjective ) )
			m_ZE.escapeCrossings.AddToTail( m_ZE.escapeObjective );
		ReleaseZEGoal( now );
		m_ZE.sight = ZESighting();
		m_ZE.nearestUntil = 0;
		m_ZE.reachableThreat = false;
		m_ZE.rear = AgPBZE::RearGuard();
		m_ZE.relief = ZEControl();
		m_ZE.scanAt = m_ZE.threatCheckAt = now;
		ClearCombat( "ze-portal" );
		m_ZE.escapeCheckpoint = landing;
		m_ZE.escapeObjective = -1;
		m_ZE.planAt = now;
		RouteReport( "ze teleport crossed: exit=%d", landing );
	}
	else if ( NetVar_HandleIsValid( m_ZE.shortcut ) )
	{
		edict_t *portal = HandleToEdict( m_ZE.shortcut );
		if ( !portal || !portal->GetCollideable() ||
		     !( portal->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) )
		{
			ReleaseZEGoal( now );
			m_ZE.escapeObjective = -1;
			m_ZE.planAt = now;
		}
		else if ( gate && ( flags & FL_ONGROUND ) && ( origin - gate->origin ).LengthSqr() < 24 * 24 &&
		          m_ZE.goal == m_ZE.escapeObjective && !m_uBreakTaskToken )
		{
			// Jump only under a live overhead trigger. The landing check
			// above still requires the map to move us to the destination.
			Ray_t reach;
			reach.Init( origin, origin + Vector( 0, 0, 32 ),
			            Vector( -16, -16, 1 ), Vector( 16, 16, AgPB_HullStandHeight() ) );
			trace_t touch;
			m_Ctx.pTrace->ClipRayToCollideable( reach, MASK_ALL, portal->GetCollideable(), &touch );
			if ( touch.DidHit() && !touch.startsolid )
			{
				cmd.buttons |= IN_JUMP;
				return;
			}
		}
	}

	// UpdateRoute can advance to a different authored leg during this command.
	const auto movementOwnsCommand = [&]() {
		if ( !HasRoute() ) return false;
		const AgPBPath *node = waypoints.Get( RouteNode( m_iRouteIndex ) );
		unsigned int leg = 0, nextLeg = 0;
		if ( m_iRouteIndex > 0 ) waypoints.IsConnected( RouteNode( m_iRouteIndex - 1 ), RouteNode( m_iRouteIndex ), &leg );
		waypoints.IsConnected( RouteNode( m_iRouteIndex ), RouteNode( m_iRouteIndex + 1 ), &nextLeg );
		return m_Tasks.Current().id == AgPBTaskId::DestroyBreakable || m_Ladder.Active() || m_bPendingJumpLaunch ||
			( flags & FL_ONGROUND ) == 0 || GetNetVarInt( "movetype" ) == MOVETYPE_LADDER ||
			( ( leg | nextLeg ) & AgPB_PATH_JUMP ) != 0 ||
			( node != NULL && ( node->flags & ( AgPB_WP_LADDER | AgPB_WP_LIFT | AgPB_WP_TRANSPORT ) ) != 0 );
	};
	const bool committedRoute = riding || transportLeg || movementOwnsCommand();
	const bool human = role == AgPBZRRole::Human;
	m_ZE.nearLanding = human && AgPB_RouteIO().NearZombieLanding( origin.x, origin.y, origin.z );
	// A jump-marked approach is still reversible on the dock. An actual
	// boarded rider, airborne transition or disembark already being settled
	// must finish under the transport controller.
	const bool boardingCommitted = riding || ( flags & FL_ONGROUND ) == 0 ||
		m_bPendingJumpLaunch || m_bRouteLegAirborne || m_Ladder.Active() ||
		m_Transport.phase == TransportPhase::Disembarking;
	if ( m_ZE.escaping && m_ZE.escapeTransport >= 0 && !m_ZE.escapeWaiting &&
	     AgPBZE::CanChangeDeparture( m_vecRoute.Find( m_ZE.escapeTransport ), m_iRouteIndex, boardingCommitted ) &&
	     !AgPB_TransportAtDeparture( m_Ctx, m_ZE.escapeTransport ) )
	{
		RouteReport( "ze missed departure: transport=%d", m_ZE.escapeTransport );
		ReleaseZEGoal( now );
		m_ZE.planAt = now;
	}
	if ( riding && !HasRoute() )
	{
		const AgPBPath *node = waypoints.Get( carriedBy );
		if ( node != NULL )
		{
			for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
			{
				const int goal = node->index[slot];
				if ( ( node->connectionFlags[slot] & ( AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) ) != 0 ||
				     !waypoints.IsPassable( goal, team ) || !SafeTerminal( waypoints.Get( goal ) ) ) continue;
				CUtlVector<int> path;
				path.AddToTail( carriedBy );
				path.AddToTail( goal );
				if ( AdoptZERoute( goal, path, now, false, human ? carriedBy : AgPB_AnyTransport ) && human )
					m_ZE.escapeTransport = carriedBy;
				break;
			}
		}
	}
	const AgPBPath *routeNode = waypoints.Get( RouteNode( m_iRouteIndex ) );
	const AgPBZRRole opponent = human ? AgPBZRRole::Zombie : AgPBZRRole::Human;

	edict_t *visible = NULL;
	bool followPursuit = !human && m_ZE.pursuing && HasRoute();
	if ( followPursuit )
	{
		edict_t *target = HandleToEdict( m_ZE.pursuit.handle );
		followPursuit = ZEPlayer( target, opponent, m_ZE.pursuit.userId ) != NULL &&
			( AgPB_ReadNetVarInt( target, "m_fFlags" ) & FL_NOTARGET ) == 0;
		if ( !followPursuit && !committedRoute )
		{
			ReleaseZEGoal( now );
			m_ZE.planAt = m_ZE.scanAt = now;
		}
	}
	const ZESighting lastSight = m_ZE.sight;
	edict_t *last = HandleToEdict( lastSight.handle );
	IPlayerInfo *lastInfo = ZEPlayer( last, opponent, lastSight.userId );
	const bool validLast = lastInfo != NULL && ( AgPB_ReadNetVarInt( last, "m_fFlags" ) & FL_NOTARGET ) == 0;
	Vector aimPoint;
	// Evaluate every visible pursuer, independently of distributed target
	// selection. Keep moving briefly through an occlusion or a target switch.
	const auto checkPursuer = [&]( edict_t *enemy, const Vector &position ) {
		Vector toward = position - origin;
		toward.z = 0;
		const float distance = VectorNormalize( toward );
		// The assigned gun target is not always the closest pursuer.
		if ( distance <= 384.0f && std::abs( position.z - origin.z ) <= AgPB_HullStandHeight() &&
		     ( now >= m_ZE.nearestUntil || distance * distance <= ( m_ZE.nearestThreat - origin ).Length2DSqr() ) )
		{
			m_ZE.nearestThreat = position;
			m_ZE.nearestUntil = now + SightInterval + globals->interval_per_tick;
		}
		const Vector velocity = AgPB_ReadNetVarVector( enemy, "m_vecVelocity" );
		const float closing = velocity.IsValid() ? -DotProduct( toward, velocity ) : 0.0f;
		if ( AgPBZE::RearThreatClose( distance, closing ) ) m_ZE.rear.dangerUntil = now + 1.25f;
		if ( AgPBZE::BreakerThreatClose( distance, closing ) ) m_ZE.rear.breakerDangerUntil = now + 0.6f;
	};
	const auto observeLast = [&]() {
		if ( !validLast || !lastInfo->GetAbsOrigin().IsValid() || !ZEAimPoint( last, aimPoint ) ) return;
		visible = last;
		m_ZE.sight = { lastSight.handle, lastSight.userId, lastInfo->GetAbsOrigin(), now };
		if ( human ) checkPursuer( last, m_ZE.sight.origin );
	};
	if ( !human )
	{
		if ( validLast ) observeLast();
		else m_ZE.sight = ZESighting();
	}
	// CS-EBOT's slow think can select a nearer visible enemy during a chase.
	// With default wall hack disabled an unobserved client cannot start one.
	const bool scan = now >= m_ZE.scanAt;
	if ( scan )
	{
		m_ZE.scanAt = now + ( human ? SightInterval : RandomFloat( 0.4f, 0.6f ) );
		m_ZE.nearestUntil = 0;
		int nearbyZombies = 0;
		float bestDistance = AgPB_WP_DIST_INF;
		CUtlVector<float> routeDistances;
		int firstTarget = -1;
		Vector routeOrigin = origin;
		const auto targetDistance = [&]( int index ) {
			return index < routeDistances.Count() && routeDistances[index] < AgPB_WP_DIST_INF ?
				routeDistances[index] : ( waypoints.Get( index )->origin - routeOrigin ).Length();
		};
		for ( int slot = 1; slot <= globals->maxClients; ++slot )
		{
			edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
			if ( entity == m_pEdict ) continue;
			IPlayerInfo *info = ZEPlayer( entity, opponent );
			if ( info == NULL || !info->GetAbsOrigin().IsValid() ||
			     ( AgPB_ReadNetVarInt( entity, "m_fFlags" ) & FL_NOTARGET ) != 0 ) continue;
			const uintp handle = AgPB_RefEHandle( entity );
			const ZESighting candidate = { handle, info->GetUserID(), info->GetAbsOrigin(), now };
			float distance = ( candidate.origin - origin ).LengthSqr();
			if ( human && distance >= 2400.0f * 2400.0f ) continue;
			if ( !NetVar_HandleIsValid( handle ) || ( entity != visible && !ZEAimPoint( entity, aimPoint ) ) ) continue;
			if ( human )
			{
				checkPursuer( entity, candidate.origin );
				// Reserve extra guns before the group reaches knife range.
				// Reuse the visible-enemy scan, without additional traces.
				if ( distance <= 1024.0f * 1024.0f && std::abs( candidate.origin.z - origin.z ) <= 128.0f &&
				     ++nearbyZombies == 2 ) m_ZE.rear.crowdUntil = now + 1.25f;
				int shooters = 0;
				CAgPBManager &bots = AgPB_Bots();
				for ( int i = 0; i < bots.Count(); ++i )
				{
					const CAgPB *peer = bots.Get( i );
					if ( peer != this && peer->m_uCombatEnemy == handle && peer->m_ZE.role == AgPBZRRole::Human &&
					     peer->m_uBreakTaskToken == 0 && peer->IsAlive() ) ++shooters;
				}
				distance = AgPBZE::CoverTargetCost( distance, shooters );
			}
			else
			{
				const int index = ZEClientWaypoint( entity, candidate.origin );
				if ( !waypoints.IsValid( index ) || index == firstTarget ) continue;
				// Distance ranking is unnecessary until two distinct visible
				// destinations compete. Keep the first client on equal costs.
				if ( firstTarget < 0 )
				{
					firstTarget = index;
					visible = entity;
					m_ZE.sight = candidate;
					continue;
				}
				if ( bestDistance == AgPB_WP_DIST_INF )
				{
					int entry = RouteNode( m_iRouteIndex );
					if ( !waypoints.IsValid( entry ) ) entry = FindZERouteEntry();
					if ( !waypoints.IsValid( entry ) ) entry = waypoints.FindNearest( origin );
					if ( waypoints.IsValid( entry ) )
					{
						routeOrigin = waypoints.Get( entry )->origin;
						CUtlVector<short> parents;
						waypoints.ComputeDistances( entry, routeDistances, parents );
					}
					bestDistance = targetDistance( firstTarget );
				}
				distance = targetDistance( index );
			}
			if ( !AgPBZEPursuit::PreferVisibleTarget( distance, bestDistance ) ) continue;
			bestDistance = distance;
			visible = entity;
			m_ZE.sight = candidate;
		}
	}
	else if ( human ) observeLast();
	m_ZE.enemyVisible = !human && visible != NULL;
	const bool freshSight = m_ZE.sight.seenAt >= 0.0f && now - m_ZE.sight.seenAt < SightMemory;
	const bool remember = freshSight && ( visible != NULL || validLast );
	bool routeDriven = false;
	const AgPBPath *helicopterWaitStation = NULL;
	const bool swimming = GetNetVarInt( "movetype" ) == MOVETYPE_WALK &&
		GetNetVarInt( "m_nWaterLevel" ) >= 2;
	// A delivery is a temporary assignment. Its pickup and handoff points
	// must never advance the escape sequence or replace the rally point.
	if ( human && !committedRoute && !swimming && ( flags & FL_ONGROUND ) &&
	     !m_uBreakTaskToken && ( UpdateZEDelivery( globals, cmd, visible, scan ) ||
	     UpdateZEButtons( globals, cmd, visible, scan ) ) ) return;
	// Defend before selecting a retreat. A selected delivery or button
	// runner above retains its job, everyone else stays in the safe area.
	if ( human && !committedRoute && !swimming && ( flags & FL_ONGROUND ) &&
	     m_ZE.task && m_Tasks.Current().token == m_ZE.task )
	{
		if ( WaitInsideZEPortal( globals, cmd, visible, scan ) ) return;
		if ( HasRoute() && m_ZE.escaping && m_uRouteTaskToken == m_ZE.task &&
		     WaitAtZEGuardPoint( globals, cmd ) )
		{
			UpdateZECombatOverlay( globals, cmd, visible );
			return;
		}
	}
	if ( AgPBZEPursuit::CanPlanRoute( committedRoute, ( flags & FL_ONGROUND ) != 0, swimming ) )
	{
		if ( human )
		{
			const Vector *threat = remember ? &m_ZE.sight.origin : NULL;
			const float threatDistance = threat != NULL ? ThreatDistance( origin, *threat ) : 0.0f;
			if ( visible != NULL && ( now >= m_ZE.threatCheckAt || m_ZE.checkedThreat != m_ZE.sight.handle ||
			     std::abs( threatDistance - m_ZE.checkedThreatDistance ) >= 40.0f ) )
			{
				m_ZE.threatCheckAt = now + SightInterval;
				m_ZE.checkedThreat = m_ZE.sight.handle;
				m_ZE.checkedThreatDistance = threatDistance;
				m_ZE.reachableThreat = ZEThreatCanReach( visible, m_ZE.sight.origin );
			}
			const AgPBPath *heldPoint = IsZEHoldingPosition() ? waypoints.Get( m_ZE.goal ) : NULL;
			const bool helicopterWait = heldPoint != NULL && IsZEHelicopterWaitGoal( m_ZE.goal );
			float holdRange = helicopterWait ? MAX( 96.0f, ZEHelicopterWaitRange( *heldPoint ) ) : 96.0f;
			if ( heldPoint != NULL && m_ZE.escapeWaitExit >= 0 )
				holdRange = MAX( AgPBTerminal::MinRadius, (float)heldPoint->radius );
			if ( heldPoint != NULL && ( ( heldPoint->origin - origin ).Length2DSqr() > holdRange * holdRange ||
			     std::abs( heldPoint->origin.z - origin.z ) > 32.0f ) )
			{
				ReleaseZEGoal( now );
				m_ZE.planAt = now;
			}
			const bool waitForTeleport = m_ZE.escapeWaitExit >= 0 &&
				( IsZEHoldingPosition() || routeNode == gate || RouteNode( m_iRouteIndex ) == m_ZE.goal ||
				  ( routeNode != NULL && ( routeNode->flags & AgPB_WP_CAMP ) != 0 ) );
			const bool urgent = visible != NULL && m_ZE.reachableThreat;
			const bool unsafeLeg = urgent && (
				ZEThreatCanIntercept( routeNode, origin, m_ZE.sight.origin ) ||
				ZEThreatCanIntercept( waypoints.Get( RouteNode( m_iRouteIndex + 1 ) ), origin, m_ZE.sight.origin ) );
			const bool keepEscape = HasRoute() && m_ZE.escaping && !unsafeLeg;
			const bool seekRetreat = urgent && !keepEscape && ( !m_ZE.retreating || unsafeLeg );
			const bool waitingForTransport = m_ZE.escapeWaiting &&
				waypoints.GetTransport( m_ZE.escapeTransport ) != NULL;
			const bool boardingReady = waitingForTransport && now >= m_ZE.planAt &&
				AgPB_TransportAtDeparture( m_Ctx, m_ZE.escapeTransport );
			bool holdForPickup = false;
			if ( waitingForTransport && !boardingReady && !urgent && heldPoint != NULL && !HasRoute() &&
			     !m_ZE.escapeDepartures.HasElement( m_ZE.escapeTransport ) &&
			     waypoints.IsConnected( m_ZE.goal, m_ZE.escapeTransport ) )
			{
				const Vector delta = heldPoint->origin - origin;
				const float waitRange = helicopterWait ? ZEHelicopterWaitRange( *heldPoint ) : (float)heldPoint->radius;
				holdForPickup = AgPBTerminal::PositionInside( delta.x, delta.y, delta.z, waitRange,
					( flags & FL_ONGROUND ) != 0 );
				if ( holdForPickup && helicopterWait )
					helicopterWaitStation = heldPoint;
			}
			if ( holdForPickup && now >= m_ZE.planAt ) m_ZE.planAt = now + 0.2f;
			const bool seekEscape = !m_ZE.escaped && !waitForTeleport && !holdForPickup &&
				( !HasRoute() || ( !m_ZE.escaping && !m_ZE.retreating ) || boardingReady );
			const AgPBRadio retreatCall = m_pInfo->GetHealth() <= 40 ? AgPBRadio::NeedBackup : AgPBRadio::FallBack;
			bool retreatRoute = keepEscape || ( m_ZE.retreating && !unsafeLeg );
			if ( now >= m_ZE.planAt && ( seekRetreat || seekEscape ) )
			{
				const bool wasRetreating = m_ZE.retreating;
				m_ZE.planAt = now + ( urgent ? 0.45f : 1.8f );
				if ( !m_ZE.escaped && PlanZEObjectiveRoute( now, urgent ? threat : NULL ) ) retreatRoute = urgent;
				if ( m_ZE.retreating && retreatRoute && !wasRetreating ) SendRadio( retreatCall, now );
			}
			if ( urgent && !retreatRoute )
			{
				Vector away = origin - m_ZE.sight.origin;
				away.z = 0.0f;
				if ( VectorNormalize( away ) > 0.1f )
				{
					const Vector side( -away.y, away.x, 0.0f );
					if ( ZEGroundMove( origin + away * 160.0f, cmd ) ||
					     ZEGroundMove( origin + away * 95.0f + side * 95.0f, cmd ) ||
					     ZEGroundMove( origin + away * 95.0f - side * 95.0f, cmd ) )
					{
						ReleaseZEGoal( now );
						UpdateZECombatOverlay( globals, cmd, visible );
						return;
					}
				}
				if ( unsafeLeg ) ReleaseZEGoal( now );
			}
		}
		else
		{
			edict_t *tracked = HandleToEdict( m_ZE.sight.handle );
			IPlayerInfo *enemy = ZEPlayer( tracked, opponent, m_ZE.sight.userId );
			const bool canPlan = now >= m_ZE.planAt;
			if ( enemy == NULL && scan )
			{
				// EBot DefaultUpdate adopts the first living teammate's
				// currently visible target when its retained target is invalid.
				CAgPBManager &bots = AgPB_Bots();
				for ( int i = 0; i < bots.Count(); ++i )
				{
					const CAgPB *other = bots.Get( i );
					const ZESighting &sight = other->m_ZE.sight;
					edict_t *sharedTarget = HandleToEdict( sight.handle );
					if ( other == this || !other->m_ZE.enemyVisible || ZEPlayer( other->Edict(), role ) == NULL ||
					     sharedTarget == NULL || ( AgPB_ReadNetVarInt( sharedTarget, "m_fFlags" ) & FL_NOTARGET ) != 0 ) continue;
					enemy = ZEPlayer( sharedTarget, opponent, sight.userId );
					if ( enemy == NULL ) continue;
					tracked = sharedTarget;
					m_ZE.sight = sight;
					break;
				}
			}
			if ( visible != NULL && ( flags & FL_ONGROUND ) != 0 && !swimming &&
			     GetNetVarInt( "movetype", MOVETYPE_NONE ) == MOVETYPE_WALK )
			{
				const Vector delta = m_ZE.sight.origin - origin;
				const float distance = delta.Length2D();
				if ( distance > 0.01f && distance <= 260.0f && std::abs( delta.z ) < 32.0f )
				{
					const auto groundApproach = [&]( const Vector &direction ) {
						const float length = direction.Length2D();
						const float travel = MIN( length - PlayerHullSeparation( direction, length ), 240.0f );
						return travel >= 6.0f && ZEGroundMove( origin + direction * ( travel / length ), cmd );
					};
					const Vector targetVelocity = AgPB_ReadNetVarVector( visible, "m_vecVelocity" );
					const Vector projected = delta + Vector( targetVelocity.x, targetVelocity.y, 0.0f );
					const bool leading = targetVelocity.IsValid() &&
						AgPBZEMelee::LeadsForward( delta.x, delta.y, projected.x, projected.y ) && groundApproach( projected );
					const bool contact = distance <= PlayerHullSeparation( delta, distance ) + 6.0f;
					if ( leading || groundApproach( delta ) ||
					     ( contact && AgPB_HasGroundSupport( m_Ctx, origin, m_ZE.sight.origin ) ) )
					{
						// EBot MoveTo steers around the predicted own position. Always
						// keep the wish pointed into the target's hemisphere.
						Vector move = leading ? projected : delta;
						const Vector velocity = GetNetVarVector( "m_vecVelocity" );
						const Vector corrected = move - velocity * ( 2.0f * globals->interval_per_tick );
						if ( velocity.IsValid() && corrected.x * delta.x + corrected.y * delta.y > 0.0f ) move = corrected;
						QAngle heading;
						VectorAngles( Vector( move.x, move.y, 0.0f ), heading );
						cmd.viewangles.Init( 0.0f, heading.y, 0.0f );
						cmd.forwardmove = GetNetVarFloat( "m_flMaxspeed", 250.0f );
						cmd.sidemove = 0.0f;
						if ( ( flags & FL_DUCKING ) != 0 ) cmd.buttons |= IN_DUCK;
						if ( HasRoute() )
						{
							ResetRouteProgress( now );
							m_flRouteSettleSince = -1.0f;
						}
						UpdateZECombatOverlay( globals, cmd, visible );
						return;
					}
				}
			}
			if ( canPlan )
			{
				m_ZE.planAt = m_ZE.scanAt;
				const Vector enemyOrigin = enemy != NULL ? enemy->GetAbsOrigin() : vec3_origin;
				if ( enemy != NULL && enemyOrigin.IsValid() )
				{
					const bool targetChanged = !followPursuit || m_ZE.sight.handle != m_ZE.pursuit.handle ||
						m_ZE.sight.userId != m_ZE.pursuit.userId;
					const AgPBPath *goal = waypoints.Get( m_ZE.goal );
					const bool goalFellBehind = scan && goal != NULL && AgPBZEPursuit::GoalFellBehind(
						RouteNode( m_iRouteIndex + 1 ) >= 0, ( goal->origin - origin ).LengthSqr(),
						( goal->origin - enemyOrigin ).LengthSqr(), goal->radius );
					if ( !HasRoute() || targetChanged || goalFellBehind )
					{
						// Visibility acquires the identity. EBot's retained live
						// target continues at the client's current waypoint.
						ZESighting target = m_ZE.sight;
						target.origin = enemyOrigin;
						const int enemyWaypoint = ZEClientWaypoint( tracked, enemyOrigin );
						if ( waypoints.IsValid( enemyWaypoint ) )
						{
							if ( !PlanZEZombie( now, &target, enemyWaypoint ) && !HasRoute() )
								PlanZEZombieSearch( now );
						}
						else if ( !HasRoute() ) PlanZEZombie( now, NULL );
					}
				}
				else if ( !HasRoute() ) PlanZEZombie( now, NULL );
			}
			if ( !HasRoute() && m_ZE.lostChase && !swimming && m_ZE.trailCount )
			{
				// Recheck live hull and ground. Consume the visited section
				// only after reaching it. A new route takes priority every scan.
				if ( m_ZE.returnStep >= 0 && m_ZE.returnStep < m_ZE.trailCount )
				{
					const Vector &step = m_ZE.chaseTrail[m_ZE.returnStep];
					if ( ( step - origin ).Length2DSqr() < 24.0f * 24.0f )
					{
						m_ZE.trailCount = m_ZE.returnStep;
						m_ZE.returnStep = -1;
						m_ZE.planAt = now;
					}
					else if ( ZEGroundMove( step, cmd ) )
					{
						UpdateZECombatOverlay( globals, cmd, visible );
						return;
					}
					else m_ZE.returnStep = -1;
				}
				if ( canPlan )
				{
					for ( int i = 0; i < m_ZE.trailCount; ++i )
					{
						const Vector &step = m_ZE.chaseTrail[i];
						if ( ( step - origin ).Length2DSqr() < 24.0f * 24.0f || !ZEGroundMove( step, cmd ) ) continue;
						m_ZE.returnStep = i;
						RouteReport( "ze chase recovery: ground step=%d distance=%.0f", i, ( step - origin ).Length2D() );
						UpdateZECombatOverlay( globals, cmd, visible );
						return;
					}
				}
			}
		}
	}
	if ( human && m_ZE.relief.until > now && !committedRoute && !swimming && HasRoute() &&
	     m_ZE.escaping && m_Tasks.Current().token == m_ZE.task && !movementOwnsCommand() )
		TakeZEShot( now, ( flags & FL_DUCKING ) != 0 );
	if ( human && m_ZE.rear.assigned )
	{
		bool canHold = false;
		if ( committedRoute || movementOwnsCommand() || !ZEGuardGround( &canHold ) ||
		     m_Tasks.Current().token != m_ZE.task || m_uRouteTaskToken != m_ZE.task ||
		     NetVar_HandleIsValid( m_ZE.control.target ) )
		{
			m_ZE.rear.Release( now );
			m_ZE.rear.assigned = false;
		}
		else
		{
			if ( m_ZE.rear.Hold( now, canHold, visible != NULL, m_pInfo->GetUserID() ) )
			{
				// Keep ownership, hop and stage. The front can operate the
				// switch while this bot covers the approach with its firearm.
				ResetRouteProgress( now );
				UpdateZECombatOverlay( globals, cmd, visible );
				return;
			}
		}
	}
	if ( scan && human && m_ZE.control.walkFire && m_uBreakTaskToken &&
	     m_ZE.crossingBrush == m_uBreakHandle && !m_ZE.nearLanding && now >= m_ZE.rear.dangerUntil )
		UpdateZEControl( now, cmd, ( flags & FL_DUCKING ) != 0, scan );
	// Allow a safe guard to take an uncovered firing angle if the lead
	// cannot see the control. The breaker budget still applies.
	const bool guardShot = m_ZE.gateApproach && !m_ZE.nearLanding && now >= m_ZE.rear.dangerUntil;
	if ( human && ( !m_ZE.rear.assigned || guardShot ) && !committedRoute && !swimming && !movementOwnsCommand() &&
	     ( flags & FL_ONGROUND ) != 0 && ( m_ZE.escaping || ( IsZEHoldingPosition() && m_ZE.escapeWaitExit >= 0 ) ) &&
	     m_Tasks.Current().token == m_ZE.task &&
	     ( visible == NULL || !m_ZE.reachableThreat || now < m_ZE.rear.dangerUntil ) )
	{
		const bool controlCommand = UpdateZEControl( now, cmd, ( flags & FL_DUCKING ) != 0, scan );
		if ( !HasRoute() && m_ZE.control.detour ) ReleaseZEGoal( now );
		if ( controlCommand )
		{
			if ( !( cmd.buttons & IN_USE ) ) UpdateZECombatOverlay( globals, cmd, visible );
			return;
		}
	}
	if ( HasRoute() )
	{
		if ( human && m_ZE.escapeWaitExit >= 0 && m_ZE.goal == m_ZE.escapeObjective &&
		     RouteNode( m_iRouteIndex ) == m_ZE.goal && m_Tasks.Current().token == m_ZE.task &&
		     m_uRouteTaskToken == m_ZE.task && now >= m_ZE.planAt )
		{
			m_ZE.planAt = now + 0.5f;
			AssignZECamp( now );
		}
		const int arriving = m_ZE.goal;
		const bool escaping = m_ZE.escaping;
		const int waitTransport = m_ZE.escapeWaiting ? m_ZE.escapeTransport : -1;
		const int waitExit = m_ZE.escapeWaitExit;
		UpdateRoute( globals, cmd, scan );
		routeDriven = true;
		if ( NetVar_HandleIsValid( m_ZE.crossingBrush ) && m_uBreakTaskToken == 0 &&
		     ( HasRoute() || m_ZE.control.detour || !m_bRouteArrived ) )
		{
			// A side shot made on the escape route keeps the original leg.
			// Only a temporary firing position needs to be released.
			if ( m_ZE.control.detour || !HasRoute() )
			{
				ReleaseZEGoal( now );
				m_ZE.planAt = now;
				if ( waitExit >= 0 )
				{
					m_ZE.escapeWaitExit = waitExit;
					hold( arriving );
				}
			}
			else
			{
				m_ZE.crossingBrush = (uintp)INVALID_EHANDLE_INDEX;
				if ( !m_ZE.gateApproach ) m_ZE.control = ZEControl();
				else m_ZE.control.walkFire = false;
			}
		}
		else if ( !HasRoute() )
		{
			const bool approach = m_ZE.gateApproach;
			const bool throughDoor = m_bRouteArrived && m_ZE.guardWait.cleared == arriving && arriving >= 0;
			const bool controlLeg = m_ZE.control.detour || approach;
			const bool arrived = m_bRouteArrived && !controlLeg;
			if ( arrived && !human && m_ZE.pursuing ) m_ZE.planAt = now;
			ReleaseZEGoal( now );
			if ( arrived && ( human || escaping ) )
			{
				if ( waitExit >= 0 )
					m_ZE.escapeWaitExit = waitExit;
				else if ( escaping )
				{
					const AgPBPath *reached = waypoints.Get( arriving );
					m_ZE.escapeCheckpoint = arriving;
					if ( arriving == m_ZE.escapeLocalGoal )
						m_ZE.escapeLocalGoal = -1;
					m_ZE.escaped = human && SafeTerminal( reached ) && ( reached->flags & AgPB_WP_GOAL ) != 0;
					if ( SafeTerminal( reached ) && !m_ZE.escapeCrossings.HasElement( arriving ) &&
					     ( ( reached->flags & AgPB_WP_CROSSING ) != 0 || ( human && reached->mesh != 0 ) ) )
						m_ZE.escapeCrossings.AddToTail( arriving );
					m_ZE.escapeWaiting = waitTransport >= 0;
					m_ZE.escapeTransport = waitTransport;
					m_ZE.planAt = now;
					RouteReport( "ze %s: waypoint=%d transport=%d",
						m_ZE.escaped ? "terminal reached" : ( m_ZE.escapeWaiting ? "waiting at embarkation" : "checkpoint reached" ),
						arriving, waitTransport );
				}
				if ( human ) hold( arriving );
			}
			else if ( controlLeg ) m_ZE.planAt = approach && !throughDoor ? now + SightInterval : now;
			else if ( !arrived )
			{
				m_ZE.blockedGoal = arriving;
				// A knockback blocks this approach, not the human's destination.
				m_ZE.blockedUntil = now + ( human && arriving != m_ZE.escapeObjective ? 4.0f : SightInterval );
				if ( human && arriving == m_ZE.escapeObjective ) m_ZE.planAt = m_ZE.blockedUntil;
				if ( !human )
				{
					m_ZE.lostChase = true;
					m_ZE.planAt = now;
				}
			}
		}
	}
	if ( human && !HasRoute() && !IsZEHoldingPosition() ) hold( -1 );
	if ( IsZEHoldingPosition() )
	{
		const AgPBPath *node = waypoints.Get( m_ZE.goal );
		if ( node != NULL && ( node->flags & AgPB_WP_CROUCH ) != 0 ) cmd.buttons |= IN_DUCK;
		if ( visible == NULL && ( flags & FL_ONGROUND ) != 0 )
		{
			// Watch the approach while the teleporter is closed. A recent
			// sighting takes priority, without tracking an unseen player.
			if ( m_ZE.escapeWaitExit < 0 && now >= m_ZE.sweepAt )
			{
				m_ZE.sweepAt = now + RandomFloat( 2.0f, 4.0f );
				m_ZE.sweepYaw = cmd.viewangles.y + RandomFloat( -100.0f, 100.0f );
			}
			QAngle facing( 0.0f, m_ZE.sweepYaw, 0.0f );
			if ( remember ) VectorAngles( m_ZE.sight.origin - origin, facing );
			const AgPBMovement::View view = AgPBMovement::ApproachView(
				cmd.viewangles.x, cmd.viewangles.y, facing.x, facing.y, globals->interval_per_tick );
			cmd.viewangles.Init( view.pitch, view.yaw, 0.0f );
		}
	}
	if ( helicopterWaitStation != NULL && IsZEHoldingPosition() && !HasRoute() )
		UpdateZEHelicopterWaitStand( globals, cmd, *helicopterWaitStation );
	// CS-EBOT 2333562 runs UpdateLooking separately from FollowPath. ZE
	// humans can aim through ground approaches, including a jump run-up;
	// the actual takeoff, ladder and map action commands keep their view.
	const bool transportCommand = riding || DrivesTransportCommand( globals->tickcount );
	const bool breakableAction = m_Tasks.Current().id == AgPBTaskId::DestroyBreakable;
	const bool actionConflict = ( routeDriven && ( cmd.buttons & ( IN_ATTACK | IN_ATTACK2 | IN_JUMP | IN_USE ) ) != 0 ) ||
		( transportCommand && breakableAction );
	if ( human )
	{
		const AgPBPath *node = waypoints.Get( RouteNode( m_iRouteIndex ) );
		// Ground and dry AirMove use the same horizontal world wish. The
		// actual launch, ladder and deep-water controls still own their view.
		const bool preciseTraversal = m_Ladder.Active() || m_bPendingJumpLaunch ||
			GetNetVarInt( "m_nWaterLevel" ) >= 2 ||
			GetNetVarInt( "movetype" ) == MOVETYPE_LADDER ||
			( node != NULL && ( node->flags & ( AgPB_WP_LADDER | AgPB_WP_LIFT ) ) != 0 );
		if ( !preciseTraversal && !breakableAction && !actionConflict )
			UpdateZECombatOverlay( globals, cmd, visible );
		else
		{
			ObserveCombatShots();
			if ( NetVar_HandleIsValid( m_uCombatEnemy ) && AgPB_RefEHandle( visible ) != m_uCombatEnemy )
				ClearCombat( "ze-target-lost", true );
		}
		return;
	}
	if ( AgPBMovement::CombatCanOverlay( committedRoute || movementOwnsCommand(), transportCommand, actionConflict ) )
		UpdateZECombatOverlay( globals, cmd, visible );
	else if ( NetVar_HandleIsValid( m_uCombatEnemy ) ) ClearCombat( "ze-route-priority" );
}
