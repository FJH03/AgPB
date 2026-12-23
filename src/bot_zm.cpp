// AgPB ZM / ZE behavior. MITNC-1.0-only.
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
#include "zm_melee.h"
#include "zm_pursuit.h"

extern bool AgPB_IsRoundFrozen();

namespace
{
constexpr float SightInterval = 0.20f;
constexpr float SightMemory = 5.0f;
constexpr float ThreatRange = 224.0f;
constexpr float RetreatDistanceGain = 80.0f;
constexpr float RouteThreatLead = 48.0f;
constexpr float CheckpointEntryRange = 80.0f;

enum class ZMWaypointPriority { SupportedCamp, SafeCamp, Camp, Move };
struct ZMWaypointChoice
{
	int waypoint;
	float score;
	ZMWaypointPriority priority = ZMWaypointPriority::Move;
};

bool ZMPreferredWaypoint( const ZMWaypointChoice &left, const ZMWaypointChoice &right )
{
	if ( left.priority != right.priority ) return left.priority < right.priority;
	if ( left.score != right.score ) return left.score < right.score;
	return left.waypoint < right.waypoint;
}

float ThreatDistance( const Vector &position, const Vector &threat )
{
	const Vector delta = position - threat;
	return delta.Length2D() + 0.75f * std::abs( delta.z );
}

bool ZMThreatCanIntercept( const AgPBPath *node, const Vector &origin, const Vector &threat )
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

IPlayerInfo *CAgPB::ZMPlayer( edict_t *entity, AgPBZRRole role, int expectedUserId ) const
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

void CAgPB::ResetZombieMode()
{
	if ( m_ZM.task != 0 )
	{
		if ( m_uRouteTaskToken == m_ZM.task ) ClearRoute();
		m_Tasks.RemoveToken( m_ZM.task );
	}
	m_ZM = ZMState();
}

bool CAgPB::IsZMHoldingPosition() const
{
	return m_ZM.role == AgPBZRRole::Human && m_ZM.holding && m_ZM.task != 0 &&
		m_Tasks.State( m_ZM.task ) == AgPBTaskState::Active;
}

bool CAgPB::StartZMRoute( int goal, float now, bool camp, const Vector *escapeFrom )
{
	const bool retreat = escapeFrom != NULL;
	if ( !retreat && goal == m_ZM.goal && HasRoute() && m_uRouteTaskToken == m_ZM.task )
	{
		m_ZM.campGoal = camp;
		m_ZM.retreating = false;
		return true;
	}
	char error[160];
	CUtlVector<int> path;
	if ( !FindRouteCandidate( goal, path, error, sizeof( error ), -1, AgPB_AnyTransport, -1, NULL, true ) ) return false;
	if ( retreat )
	{
		const Vector origin = m_pInfo->GetAbsOrigin();
		for ( int i = 0; i < MIN( path.Count(), 2 ); ++i )
			if ( ZMThreatCanIntercept( BotWaypoints().Get( path[i] ), origin, *escapeFrom ) ) return false;
	}
	return AdoptZMRoute( goal, path, now, camp, retreat );
}

bool CAgPB::AdoptZMRoute( int goal, const CUtlVector<int> &path, float now, bool camp, bool retreat,
	int allowedTransport )
{
	AdoptRoute( goal, path );
	m_Tasks.RemoveToken( m_ZM.task );
	AgPBTask task;
	task.id = AgPBTaskId::MoveToPosition;
	task.desire = AgPBTaskPriority::MoveToPosition;
	task.waypoint = goal;
	const bool escaping = allowedTransport != AgPB_AnyTransport;
	// A timed crossing or a long fallback route can outlast the ZM move lease.
	// Transport, obstruction and progress recovery still own their own timeouts.
	task.deadline = escaping ? 0.0f : now + 60.0f;
	task.canResume = true;
	m_ZM.task = m_Tasks.Push( task );
	if ( m_ZM.task == 0 ) { ClearRoute(); return false; }
	m_uRouteTaskToken = m_ZM.task;
	m_iRouteAllowedTransport = allowedTransport;
	m_ZM.goal = goal;
	m_ZM.campGoal = camp;
	m_ZM.retreating = retreat;
	m_ZM.holding = false;
	m_ZM.escaping = escaping;
	m_ZM.escapeWaiting = false;
	m_ZM.escapeTransport = -1;
	m_ZM.helicopterWaitStandChosen = false;
	RouteReport( "zm %s: waypoint #%d", retreat ? "retreat" : camp ? "camp" : "move", goal );
	return true;
}

bool CAgPB::PlanZEZombieSearch( float now )
{
	// With no enemy to follow, search the route humans need to take.
	if ( !PlanZEObjectiveRoute( now, NULL ) ) return false;
	m_ZM.pursuing = false;
	m_ZM.pursuit = ZMSighting();
	return true;
}

bool CAgPB::PlanZEObjectiveRoute( float now, const Vector *threat )
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int team = WaypointTeam();
	const Vector origin = m_pInfo->GetAbsOrigin();
	const bool searching = m_ZM.role == AgPBZRRole::Zombie;
	const int count = waypoints.Count();
	std::vector<int> terminals, crossings, carriers, openingGoals;
	const bool chooseOpening = !searching && m_ZM.escapeCheckpoint < 0 &&
		!m_ZM.escapeLocalChosen && AgPB_ZRIsBeforeFirstInfection();
	std::vector<bool> destinations( count, false );
	for ( int i = 0; i < count; ++i )
	{
		if ( !waypoints.IsPassable( i, team ) ) continue;
		const AgPBPath *node = waypoints.Get( i );
		if ( SafeTerminal( node ) && ( node->flags & AgPB_WP_GOAL ) != 0 )
		{
			terminals.push_back( i );
			destinations[i] = true;
		}
		if ( SafeTerminal( node ) && ( node->flags & AgPB_WP_CROSSING ) != 0 ) crossings.push_back( i );
		if ( waypoints.GetTransport( i ) != NULL ) carriers.push_back( i );
		if ( chooseOpening && SafeTerminal( node ) && ( node->flags & AgPB_WP_ZMHMCAMP ) != 0 ) openingGoals.push_back( i );
	}
	if ( terminals.empty() && ( searching || carriers.empty() || m_ZM.escapeCheckpoint >= 0 ) ) return false;

	AgPBZE::IncomingLinks incoming;
	std::vector<float> remaining;
	if ( !terminals.empty() )
	{
		incoming.resize( count );
		const auto passable = [&]( int point ) {
			return waypoints.IsPassable( point, team ) &&
				( ( waypoints.Get( point )->flags & AgPB_WP_TRANSPORT ) == 0 || waypoints.GetTransport( point ) != NULL );
		};
		for ( int from = 0; from < count; ++from )
		{
			if ( !passable( from ) ) continue;
			const AgPBPath *node = waypoints.Get( from );
			for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
			{
				const int to = node->index[slot];
				if ( ( node->connectionFlags[slot] & ( AgPB_PATH_DOUBLE | AgPB_PATH_TRANSIT_EXIT ) ) != 0 || !passable( to ) ) continue;
				const float length = ( waypoints.Get( to )->origin - node->origin ).Length();
				incoming[to].push_back( { from, MAX( 1.0f, length ) } );
			}
		}
		remaining = AgPBZE::DistancesToTerminals( incoming, terminals );
	}
	int checkpoint = m_ZM.escapeCheckpoint;
	if ( searching )
	{
		// A fight or infection can put the zombie on a different branch.
		// Measure onward progress from its physically accessible entry.
		const AgPBPath *last = waypoints.Get( checkpoint );
		if ( last == NULL || ( last->origin - origin ).LengthSqr() > CheckpointEntryRange * CheckpointEntryRange )
			checkpoint = FindZMRouteEntry();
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
			( goal != m_ZM.blockedGoal || now >= m_ZM.blockedUntil ) &&
			AgPBZE::Advances( distanceAfter( goal ), checkpointDistance );
	};
	const int blocked = now < m_ZM.blockedUntil ? m_ZM.blockedGoal : -1;
	const auto needsCrossing = [&]( int point ) {
		const AgPBPath *node = waypoints.Get( point );
		return !terminals.empty() && SafeTerminal( node ) && ( node->flags & AgPB_WP_CROSSING ) != 0 &&
			!m_ZM.escapeCrossings.HasElement( point );
	};
	const auto canChooseObjective = [&]( int point ) {
		return waypoints.IsValid( point ) && canAdvance( point ) &&
			( needsCrossing( point ) || ( waypoints.Get( point )->flags & AgPB_WP_GOAL ) != 0 );
	};

	// CS-EBOT 2333562 FindGoalHuman chooses a target before FindPath applies
	// its per-bot seed. A ZE target is an authored gate or evacuation end.
	// Authored distance ranks those targets even while a later carrier is away.
	int objective = m_ZM.escapeObjective;
	if ( !canChooseObjective( objective ) )
	{
		objective = -1;
		if ( !terminals.empty() )
		{
			const int start = entry >= 0 ? entry : FindZMRouteEntry();
			const auto nearest = [&]( const std::vector<int> &targets ) {
				int best = -1;
				float closest = AgPBZE::Unreachable;
				for ( int point : targets )
				{
					if ( !canChooseObjective( point ) ) continue;
					const float distance = waypoints.IsValid( start ) ?
						AgPBZE::DistancesToTerminals( incoming, { point } )[start] :
						( waypoints.Get( point )->origin - origin ).Length();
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
	m_ZM.escapeObjective = objective;

	std::vector<bool> atDeparture( count, false );
	for ( int carrier : carriers )
	{
		atDeparture[carrier] = AgPB_TransportAtDeparture( m_Ctx, carrier );
		if ( atDeparture[carrier] && !m_ZM.escapeDepartures.HasElement( carrier ) )
			m_ZM.escapeDepartures.AddToTail( carrier );
	}
	const auto safeApproach = [&]( const CUtlVector<int> &path ) {
		for ( int i = 0; threat != NULL && i < MIN( path.Count(), 2 ); ++i )
			if ( ZMThreatCanIntercept( waypoints.Get( path[i] ), origin, *threat ) ) return false;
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
	const auto adoptLeg = [&]( CUtlVector<int> &path, int waitCarrier, int waitCandidates ) {
		const auto prefix = routePrefix( path );
		if ( prefix.count <= 0 ) return false;
		const int goal = path[prefix.count - 1];
		if ( !SafeTerminal( waypoints.Get( goal ) ) || goal == blocked ) return false;
		const bool waiting = waitCarrier >= 0 && !prefix.crossing && prefix.transport < 0;
		const int transport = waiting ? waitCarrier : prefix.transport;
		path.RemoveMultipleFromTail( path.Count() - prefix.count );
		const int allowedTransport = waiting ? AgPB_NoTransport : transport;
		if ( !AdoptZMRoute( goal, path, now, false, threat != NULL, allowedTransport ) ) return false;
		m_ZM.escapeTransport = transport;
		m_ZM.escapeWaiting = waiting;
		RouteReport( "ze %s: transport=%d destination=%d objective=%d local=%d", searching ? "search evacuation route" :
			( waiting ? "approach embarkation" : ( prefix.crossing ? "approach checkpoint" : "crossing" ) ),
			transport, goal, objective, m_ZM.escapeLocalGoal );
		if ( waiting && !searching )
			RouteReport( "ze embarkation selected: candidates=%d transport=%d destination=%d",
				waitCandidates, transport, goal );
		return true;
	};
	std::vector<float> towardObjective;
	const auto leadsOnward = [&]( int goal ) {
		if ( !canAdvance( goal ) ) return false;
		if ( objective < 0 ) return true;
		if ( towardObjective.empty() ) towardObjective = AgPBZE::DistancesToTerminals( incoming, { objective } );
		return towardObjective[goal] < AgPBZE::Unreachable;
	};

	const auto beforeCrossing = [&]( const CUtlVector<int> &path ) {
		for ( int i = 0; i < path.Count(); ++i )
			if ( path[i] == objective || needsCrossing( path[i] ) ) return false;
		return true;
	};

	// CS-EBOT 2333562 FindGoalHuman samples authored ZMHMCAMP points before
	// infection. In ZE, reaching the chosen point resumes the evacuation stage.
	if ( chooseOpening && objective >= 0 )
	{
		int candidates = 0;
		for ( int goal : openingGoals )
		{
			if ( !leadsOnward( goal ) ) continue;
			CUtlVector<int> path;
			if ( !findLeg( goal, path, AgPB_AnyTransport, NULL, false ) ||
			     !beforeCrossing( path ) || !safeApproach( path ) ) continue;
			if ( ++candidates == 1 || RandomInt( 1, candidates ) == 1 ) m_ZM.escapeLocalGoal = goal;
		}
		if ( candidates > 0 )
		{
			m_ZM.escapeLocalChosen = true;
			RouteReport( "ze opening target: objective=%d local=%d candidates=%d",
				objective, m_ZM.escapeLocalGoal, candidates );
		}
	}
	if ( m_ZM.escapeLocalGoal >= 0 )
	{
		CUtlVector<int> path;
		if ( leadsOnward( m_ZM.escapeLocalGoal ) &&
		     findLeg( m_ZM.escapeLocalGoal, path, AgPB_AnyTransport, NULL ) &&
		     beforeCrossing( path ) && safeApproach( path ) && adoptLeg( path, -1, 0 ) ) return true;
		m_ZM.escapeLocalGoal = -1;
	}
	if ( objective >= 0 )
	{
		// A selected rescue branch becomes a constraint once its carrier is ready.
		const int pickup = m_ZM.escapeTransport;
		const int allowed = m_ZM.escapeWaiting && waypoints.IsValid( pickup ) && atDeparture[pickup] ?
			pickup : AgPB_AnyTransport;
		CUtlVector<int> path;
		if ( findLeg( objective, path, allowed, NULL ) && safeApproach( path ) && adoptLeg( path, -1, 0 ) ) return true;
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
		if ( m_ZM.escapeDepartures.HasElement( carrier ) && AgPB_TransportAtArrival( m_Ctx, carrier ) ) continue;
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
		if ( selected.goal < 0 || ( IsZMHoldingPosition() && m_ZM.goal == selected.goal ) ) return false;
		if ( searching && selected.goal == m_ZM.escapeCheckpoint && selected.goal == entry && m_ZM.escapeWaiting )
			return true;
	}
	return adoptLeg( selectedPath, waiting ? selected.transport : -1, waitCandidates );
}

bool CAgPB::IsZEHelicopterWaitGoal( int waypoint ) const
{
	return m_ZM.role == AgPBZRRole::Human && m_ZM.escapeWaiting && waypoint == m_ZM.goal &&
		IsHelicopterWaitStation( BotWaypoints(), waypoint, m_ZM.escapeTransport );
}

float CAgPB::ZEHelicopterWaitRange( const AgPBPath &station ) const
{
	const float radius = (float)station.radius;
	return m_ZM.helicopterWaitStandChosen ?
		MAX( radius, ( m_ZM.helicopterWaitStand - station.origin ).Length2D() + AgPBTerminal::MinRadius ) : radius;
}

void CAgPB::UpdateZEHelicopterWaitStand( CGlobalVars *globals, CBotCmd &cmd, const AgPBPath &station )
{
	const Vector here = m_pInfo->GetAbsOrigin();
	const bool crouch = NavigationRequiresCrouch( station.flags ) || ( GetNetVarInt( "m_fFlags" ) & FL_DUCKING ) != 0;
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	const float radius = (float)station.radius;
	if ( radius <= 0.0f || m_Ctx.pTrace == NULL || GetNetVarInt( "movetype", MOVETYPE_NONE ) != MOVETYPE_WALK ||
	     GetNetVarInt( "m_nWaterLevel" ) >= 2 ) return;
	if ( !m_ZM.helicopterWaitStandChosen )
	{
		// CS-EBOT 2333562 FindFriendsAndEnemiens counts each visible peer
		// that sets a new nearest waypoint distance in client order.
		CAgPBWaypoints &waypoints = BotWaypoints();
		CUtlVector<float> distances;
		CUtlVector<short> parents;
		waypoints.ComputeDistances( m_ZM.goal, distances, parents );
		const Vector eyes = here + GetNetVarVector( "m_vecViewOffset" );
		CZEWaitVisibilityFilter filter( globals->maxClients );
		int friends = 0;
		float nearest = AgPB_WP_DIST_INF;
		for ( int slot = 1; slot <= globals->maxClients; ++slot )
		{
			edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
			IPlayerInfo *peer = entity != m_pEdict ? ZMPlayer( entity, AgPBZRRole::Human ) : NULL;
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
		m_ZM.helicopterWaitStand = valid ? point : station.origin;
		m_ZM.helicopterWaitStandChosen = true;
		const Vector &stand = m_ZM.helicopterWaitStand;
		RouteReport( "ze helicopter wait: waypoint=#%d stand=(%.2f %.2f %.2f) friends=%d fallback=%d",
			m_ZM.goal, stand.x, stand.y, stand.z, friends, valid ? 0 : 1 );
	}

	const Vector delta = m_ZM.helicopterWaitStand - here;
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

bool CAgPB::PlanZMHuman( CGlobalVars *globals, const Vector *threat, bool retreat )
{
	if ( retreat && threat == NULL ) return false;
	const float now = globals->curtime;
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int entry = FindZMRouteEntry();
	if ( entry < 0 ) return false;
	const int team = WaypointTeam();
	const Vector origin = m_pInfo->GetAbsOrigin();
	CUtlVector<float> distances;
	CUtlVector<short> parents;
	waypoints.ComputeDistances( entry, distances, parents, team );
	std::vector<Vector> allies;
	std::vector<int> reservations;
	for ( int slot = 1; slot <= globals->maxClients; ++slot )
	{
		edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
		IPlayerInfo *friendInfo = entity != m_pEdict ? ZMPlayer( entity, AgPBZRRole::Human ) : NULL;
		if ( friendInfo != NULL && friendInfo->GetAbsOrigin().IsValid() ) allies.push_back( friendInfo->GetAbsOrigin() );
	}
	CAgPBManager &bots = AgPB_Bots();
	for ( int i = 0; i < bots.Count(); ++i )
	{
		const CAgPB *bot = bots.Get( i );
		if ( bot == this || bot->m_ZM.role != AgPBZRRole::Human || !bot->m_ZM.campGoal ||
		     bot->m_ZM.task == 0 || bot->m_Tasks.State( bot->m_ZM.task ) == AgPBTaskState::Missing ||
		     ZMPlayer( bot->Edict(), AgPBZRRole::Human ) == NULL ) continue;
		const AgPBPath *node = waypoints.Get( bot->m_ZM.goal );
		if ( SafeTerminal( node ) ) reservations.push_back( bot->m_ZM.goal );
	}
	const float currentDanger = threat != NULL ? ThreatDistance( origin, *threat ) : 0.0f;
	const bool holdingFallback = !retreat && IsZMHoldingPosition() && !m_ZM.campGoal && m_ZM.goal >= 0;
	std::vector<ZMWaypointChoice> choices;
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( i );
		if ( !SafeTerminal( node ) || !waypoints.IsPassable( i, team ) || distances[i] >= AgPB_WP_DIST_INF ||
		     ( i == m_ZM.blockedGoal && now < m_ZM.blockedUntil ) ) continue;
		const bool camp = ( node->flags & AgPB_WP_CAMP ) != 0;
		const float dangerDistance = threat != NULL ? ThreatDistance( node->origin, *threat ) : 0.0f;
		if ( retreat && ( i == m_ZM.goal || dangerDistance < currentDanger + RetreatDistanceGain ||
		     distances[i] > 1800.0f ) ) continue;
		// Reserve each authored stand position for one bot. Nearby positions
		// can support one another while still accounting for crowding.
		if ( !retreat && camp && std::find( reservations.begin(), reservations.end(), i ) != reservations.end() ) continue;
		// Wait at a fallback and reconsider camps as the sighting changes.
		if ( holdingFallback && !camp ) continue;
		if ( !retreat && camp && threat != NULL &&
		     dangerDistance < MIN( currentDanger, ThreatRange + RetreatDistanceGain ) ) continue;
		if ( !camp && !retreat && ( i == entry || ( node->origin - origin ).LengthSqr() < 64.0f * 64.0f ) ) continue;
		float support = 0.0f, crowd = 0.0f;
		for ( const Vector &ally : allies )
		{
			const Vector offset = ally - node->origin;
			if ( std::abs( offset.z ) > 72.0f ) continue;
			const float distance = offset.Length2D();
			support += MAX( 0.0f, 1.0f - distance / 400.0f );
			if ( distance < 56.0f ) crowd += 1.0f;
		}
		for ( int reserved : reservations )
			if ( ( waypoints.Get( reserved )->origin - node->origin ).LengthSqr() < 64.0f * 64.0f ) crowd += 1.0f;
		if ( !camp && !retreat && support < 0.35f ) continue;
		float score = distances[i] - MIN( support, 2.0f ) * 125.0f + crowd * 350.0f;
		if ( threat != NULL )
		{
			score += 4.0f * MAX( 0.0f, 500.0f - dangerDistance );
			if ( retreat ) score -= MIN( dangerDistance, 800.0f ) * 0.50f;
			// A nearby danger on the first leg makes an otherwise safe-looking
			// endpoint unattractive while the survivor is withdrawing.
			int first = i;
			while ( parents[first] >= 0 && parents[first] != entry )
				first = parents[first];
			const AgPBPath *initial = waypoints.Get( first );
			if ( initial != NULL && ThreatDistance( initial->origin, *threat ) < currentDanger )
			{
				if ( retreat && ( initial->origin - origin ).Length2DSqr() > 24.0f * 24.0f ) continue;
				score += 600.0f;
			}
		}
		ZMWaypointPriority priority = ZMWaypointPriority::Move;
		if ( !retreat && camp )
		{
			const bool nearThreat = threat != NULL && dangerDistance < ThreatRange + RetreatDistanceGain;
			priority = nearThreat ? ZMWaypointPriority::Camp :
				( support >= 0.35f ? ZMWaypointPriority::SupportedCamp : ZMWaypointPriority::SafeCamp );
		}
		choices.push_back( { i, score, priority } );
	}
	std::sort( choices.begin(), choices.end(), ZMPreferredWaypoint );
	int moveTries = 0;
	for ( const ZMWaypointChoice &choice : choices )
	{
		const bool camp = choice.priority != ZMWaypointPriority::Move;
		if ( !camp && moveTries++ == 6 ) break;
		if ( StartZMRoute( choice.waypoint, now, camp, retreat ? threat : NULL ) ) return true;
	}
	return false;
}

int CAgPB::ZMClientWaypoint( edict_t *entity, const Vector &position ) const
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
		const int reachable = bot->FindZMRouteEntry();
		if ( reachable >= 0 ) return reachable;
		break;
	}
	return waypoints.FindNearest( position );
}

bool CAgPB::PlanZMZombie( float now, const ZMSighting *target, int targetWaypoint )
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	const int team = WaypointTeam();
	if ( target != NULL )
	{
		if ( !waypoints.IsPassable( targetWaypoint, team ) ||
		     ( targetWaypoint == m_ZM.blockedGoal && now < m_ZM.blockedUntil ) ||
		     !StartZMRoute( targetWaypoint, now, false ) ) return false;
		m_ZM.pursuing = true;
		m_ZM.pursuit = *target;
		return true;
	}
	if ( AgPB_GameMode() == AgPB_MODE_ZE && PlanZEZombieSearch( now ) ) return true;
	const int entry = FindZMRouteEntry();
	if ( entry < 0 ) return false;
	CUtlVector<float> distances;
	CUtlVector<short> parents;
	waypoints.ComputeDistances( entry, distances, parents, team );
	// CS-EBOT FindGoalZombie: prefer T-marked patrol points two times
	// out of three. AgPB filters both pools through the authored graph.
	const bool preferTerrorPoints = RandomInt( 1, 3 ) != 1;
	std::vector<ZMWaypointChoice> choices;
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBPath *node = waypoints.Get( i );
		if ( !SafeTerminal( node ) || !waypoints.IsPassable( i, team ) || distances[i] >= AgPB_WP_DIST_INF ||
		     ( i == m_ZM.blockedGoal && now < m_ZM.blockedUntil ) ) continue;
		if ( i == entry ) continue;
		const bool terrorPoint = ( node->flags & ( AgPB_WP_TERRORIST | AgPB_WP_CAMP ) ) == AgPB_WP_TERRORIST;
		const float score = RandomFloat( 0.0f, 1.0f ) + ( preferTerrorPoints && !terrorPoint ? 2.0f : 0.0f );
		choices.push_back( { i, score } );
	}
	std::sort( choices.begin(), choices.end(), ZMPreferredWaypoint );
	const std::size_t tries = MIN( choices.size(), static_cast<std::size_t>( 5 ) );
	for ( std::size_t i = 0; i < tries; ++i )
		if ( StartZMRoute( choices[i].waypoint, now, false ) )
		{
			m_ZM.pursuing = false;
			m_ZM.pursuit = ZMSighting();
			return true;
		}
	return false;
}

bool CAgPB::ZMGroundMove( const Vector &step, CBotCmd &cmd ) const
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

bool CAgPB::ZMThreatCanReach( edict_t *threat, const Vector &position ) const
{
	IPlayerInfo *source = ZMPlayer( threat, AgPBZRRole::Zombie );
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
	const int team = AgPB_WaypointTeam( AgPB_GameMode(), 0, AgPBZRRole::Zombie );
	CUtlVector<int> path;
	if ( !waypoints.IsPassable( start, team ) || !waypoints.IsPassable( goal, team ) ||
	     !waypoints.FindPath( start, goal, path, team ) ) return false;
	float route = ( position - waypoints.Get( start )->origin ).Length() + ( origin - waypoints.Get( goal )->origin ).Length();
	for ( int i = 1; i < path.Count(); ++i )
		route += ( waypoints.Get( path[i] )->origin - waypoints.Get( path[i - 1] )->origin ).Length();
	return route <= ThreatRange + 80.0f;
}

void CAgPB::UpdateZMCombatOverlay( CGlobalVars *globals, CBotCmd &cmd, edict_t *target )
{
	Vector forward, right;
	AngleVectors( QAngle( 0.0f, cmd.viewangles.y, 0.0f ), &forward, &right, NULL );
	const Vector worldWish = forward * cmd.forwardmove + right * cmd.sidemove;
	UpdateZMCombat( globals, cmd, target, m_ZM.role );
	const AgPBMovement::LocalWish move = AgPBMovement::WorldToLocal( worldWish.x, worldWish.y, cmd.viewangles.y );
	cmd.forwardmove = move.forward;
	cmd.sidemove = move.side;
}

void CAgPB::UpdateZombieMode( CGlobalVars *globals, CBotCmd &cmd )
{
	if ( globals == NULL || !IsAlive() || m_Ctx.pEngine == NULL ) return;
	const AgPBGameMode mode = AgPB_GameMode();
	const bool ze = mode == AgPB_MODE_ZE;
	const int carriedBy = SupportedTransportWaypoint();
	const bool riding = carriedBy >= 0;
	const bool transportLeg = HasCommittedTransportLeg( carriedBy );
	const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
	if ( role != m_ZM.role )
	{
		const bool keepProgress = ze && role != AgPBZRRole::Zombie && m_ZM.role != AgPBZRRole::Zombie;
		const int checkpoint = keepProgress ? m_ZM.escapeCheckpoint : -1;
		const int objective = keepProgress ? m_ZM.escapeObjective : -1;
		const int local = keepProgress ? m_ZM.escapeLocalGoal : -1;
		const bool localChosen = keepProgress && m_ZM.escapeLocalChosen;
		const bool escaped = keepProgress && m_ZM.escaped;
		CUtlVector<int> crossings;
		if ( keepProgress ) crossings.Swap( m_ZM.escapeCrossings );
		// Keep only the physical transfer to shore when the role changes.
		const bool continueCrossing = transportLeg && m_ZM.task != 0 && m_uRouteTaskToken == m_ZM.task;
		const auto task = continueCrossing ? m_ZM.task : 0;
		if ( continueCrossing )
		{
			const int afterExit = m_iRouteIndex + 2;
			if ( m_vecRoute.Count() > afterExit ) m_vecRoute.RemoveMultipleFromTail( m_vecRoute.Count() - afterExit );
			m_iGoalWaypoint = m_vecRoute.Tail();
			m_ZM.task = 0;
		}
		ResetZombieMode();
		ResetPlayerAvoidance();
		ClearCombat( "zm-role-change" );
		ResetWeaponSelection( "zm-role-change" );
		m_ZM.role = role;
		m_ZM.escapeCheckpoint = checkpoint;
		m_ZM.escapeObjective = objective;
		m_ZM.escapeLocalGoal = local;
		m_ZM.escapeLocalChosen = localChosen;
		m_ZM.escaped = escaped;
		m_ZM.escapeCrossings.Swap( crossings );
		if ( continueCrossing )
		{
			m_ZM.task = task;
			m_ZM.goal = m_iGoalWaypoint;
			m_ZM.escaping = ze && role == AgPBZRRole::Human;
		}
	}
	if ( role == AgPBZRRole::Unknown ) return;
	const int team = AgPB_WaypointTeam( mode, 0, role );
	const float now = globals->curtime;
	const int flags = GetNetVarInt( "m_fFlags" );
	if ( AgPB_IsRoundFrozen() || ( flags & FL_FROZEN ) != 0 )
	{
		SuspendTaskActions( now );
		return;
	}
	const auto releaseGoal = [&]() {
		if ( m_ZM.task != 0 )
		{
			if ( m_uRouteTaskToken == m_ZM.task ) ClearRoute();
			m_Tasks.RemoveToken( m_ZM.task );
		}
		m_ZM.task = 0;
		m_ZM.goal = -1;
		m_ZM.pursuit = ZMSighting();
		m_ZM.campGoal = m_ZM.retreating = m_ZM.holding = m_ZM.pursuing = false;
		m_ZM.escaping = false;
		m_ZM.escapeWaiting = false;
		m_ZM.escapeTransport = -1;
		m_ZM.helicopterWaitStandChosen = false;
	};
	const auto hold = [&]( int waypoint, bool camp ) {
		AgPBTask task;
		task.id = camp ? AgPBTaskId::Camp : AgPBTaskId::Pause;
		task.desire = camp ? AgPBTaskPriority::Camp : AgPBTaskPriority::Pause;
		task.waypoint = waypoint;
		m_ZM.task = m_Tasks.Push( task );
		m_ZM.goal = waypoint;
		m_ZM.campGoal = camp;
		m_ZM.holding = m_ZM.task != 0;
	};
	CAgPBWaypoints &waypoints = BotWaypoints();
	m_Tasks.Expire( now );
	if ( m_ZM.task != 0 )
	{
		const AgPBPath *goal = waypoints.Get( m_ZM.goal );
		if ( m_Tasks.State( m_ZM.task ) == AgPBTaskState::Missing ||
		     ( !transportLeg && m_ZM.goal >= 0 && !waypoints.IsPassable( m_ZM.goal, team ) ) ||
		     ( m_ZM.campGoal && ( goal == NULL || ( goal->flags & AgPB_WP_CAMP ) == 0 ) ) )
			releaseGoal();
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
	const bool zeEscape = ze && human;
	// A jump-marked approach is still reversible on the dock. An actual
	// boarded rider, airborne transition or disembark already being settled
	// must finish under the transport controller.
	const bool boardingCommitted = riding || ( flags & FL_ONGROUND ) == 0 ||
		m_bPendingJumpLaunch || m_bRouteLegAirborne || m_Ladder.Active() ||
		m_Transport.phase == TransportPhase::Disembarking;
	if ( ze && m_ZM.escaping && m_ZM.escapeTransport >= 0 && !m_ZM.escapeWaiting &&
	     AgPBZE::CanChangeDeparture( m_vecRoute.Find( m_ZM.escapeTransport ), m_iRouteIndex, boardingCommitted ) &&
	     !AgPB_TransportAtDeparture( m_Ctx, m_ZM.escapeTransport ) )
	{
		RouteReport( "ze missed departure: transport=%d", m_ZM.escapeTransport );
		releaseGoal();
		m_ZM.planAt = now;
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
				if ( AdoptZMRoute( goal, path, now, false, false, zeEscape ? carriedBy : AgPB_AnyTransport ) && zeEscape )
					m_ZM.escapeTransport = carriedBy;
				break;
			}
		}
	}
	const AgPBPath *routeNode = waypoints.Get( RouteNode( m_iRouteIndex ) );
	const AgPBZRRole opponent = human ? AgPBZRRole::Zombie : AgPBZRRole::Human;
	const Vector origin = m_pInfo->GetAbsOrigin();
	if ( !origin.IsValid() ) return;

	edict_t *visible = NULL;
	bool followPursuit = !human && m_ZM.pursuing && HasRoute();
	if ( followPursuit )
	{
		edict_t *target = HandleToEdict( m_ZM.pursuit.handle );
		followPursuit = ZMPlayer( target, opponent, m_ZM.pursuit.userId ) != NULL &&
			( AgPB_ReadNetVarInt( target, "m_fFlags" ) & FL_NOTARGET ) == 0;
		if ( !followPursuit && !committedRoute )
		{
			releaseGoal();
			m_ZM.planAt = m_ZM.scanAt = now;
		}
	}
	const ZMSighting lastSight = m_ZM.sight;
	edict_t *last = HandleToEdict( lastSight.handle );
	IPlayerInfo *lastInfo = ZMPlayer( last, opponent, lastSight.userId );
	const bool validLast = lastInfo != NULL && ( AgPB_ReadNetVarInt( last, "m_fFlags" ) & FL_NOTARGET ) == 0;
	Vector aimPoint;
	const auto observeLast = [&]() {
		if ( !validLast || !lastInfo->GetAbsOrigin().IsValid() || !ZombieModeAimPoint( last, aimPoint ) ) return;
		visible = last;
		m_ZM.sight = { lastSight.handle, lastSight.userId, lastInfo->GetAbsOrigin(), now };
	};
	if ( !human )
	{
		if ( validLast ) observeLast();
		else m_ZM.sight = ZMSighting();
	}
	// CS-EBOT's slow think can select a nearer visible enemy during a chase.
	// With default wall hack disabled an unobserved client cannot start one.
	const bool scan = now >= m_ZM.scanAt;
	if ( scan )
	{
		m_ZM.scanAt = now + ( human ? SightInterval : RandomFloat( 0.4f, 0.6f ) );
		float bestDistance = human ? 2400.0f * 2400.0f : AgPB_WP_DIST_INF;
		CUtlVector<float> routeDistances;
		const AgPBPath *ownWaypoint = NULL;
		if ( !human )
		{
			int entry = RouteNode( m_iRouteIndex );
			if ( !waypoints.IsValid( entry ) ) entry = FindZMRouteEntry();
			if ( !waypoints.IsValid( entry ) ) entry = waypoints.FindNearest( origin );
			ownWaypoint = waypoints.Get( entry );
			if ( ownWaypoint != NULL )
			{
				CUtlVector<short> parents;
				waypoints.ComputeDistances( entry, routeDistances, parents );
			}
		}
		for ( int slot = 1; slot <= globals->maxClients; ++slot )
		{
			edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
			if ( entity == m_pEdict ) continue;
			IPlayerInfo *info = ZMPlayer( entity, opponent );
			if ( info == NULL || !info->GetAbsOrigin().IsValid() ||
			     ( AgPB_ReadNetVarInt( entity, "m_fFlags" ) & FL_NOTARGET ) != 0 ) continue;
			const uintp handle = AgPB_RefEHandle( entity );
			const ZMSighting candidate = { handle, info->GetUserID(), info->GetAbsOrigin(), now };
			if ( !NetVar_HandleIsValid( handle ) || ( entity != visible && !ZombieModeAimPoint( entity, aimPoint ) ) ) continue;
			float distance = ( candidate.origin - origin ).LengthSqr();
			if ( !human )
			{
				const int index = ZMClientWaypoint( entity, candidate.origin );
				const AgPBPath *nearest = waypoints.Get( index );
				if ( nearest == NULL ) continue;
				const Vector from = ownWaypoint != NULL ? ownWaypoint->origin : origin;
				distance = index < routeDistances.Count() && routeDistances[index] < AgPB_WP_DIST_INF ?
					routeDistances[index] : ( nearest->origin - from ).Length();
			}
			if ( !AgPBZMPursuit::PreferVisibleTarget( distance, bestDistance ) ) continue;
			bestDistance = distance;
			visible = entity;
			m_ZM.sight = candidate;
		}
	}
	else if ( human ) observeLast();
	m_ZM.enemyVisible = !human && visible != NULL;
	const bool freshSight = m_ZM.sight.seenAt >= 0.0f && now - m_ZM.sight.seenAt < SightMemory;
	const bool remember = freshSight && ( visible != NULL || validLast );
	bool routeDriven = false;
	const AgPBPath *helicopterWaitStation = NULL;
	const bool swimming = ( zeEscape || !human ) && GetNetVarInt( "movetype" ) == MOVETYPE_WALK &&
		GetNetVarInt( "m_nWaterLevel" ) >= 2;
	if ( AgPBZMPursuit::CanPlanRoute( committedRoute, ( flags & FL_ONGROUND ) != 0, swimming ) )
	{
		if ( human )
		{
			const Vector *threat = remember ? &m_ZM.sight.origin : NULL;
			const float threatDistance = threat != NULL ? ThreatDistance( origin, *threat ) : 0.0f;
			if ( visible != NULL && ( now >= m_ZM.threatCheckAt || m_ZM.checkedThreat != m_ZM.sight.handle ||
			     std::abs( threatDistance - m_ZM.checkedThreatDistance ) >= 40.0f ) )
			{
				m_ZM.threatCheckAt = now + SightInterval;
				m_ZM.checkedThreat = m_ZM.sight.handle;
				m_ZM.checkedThreatDistance = threatDistance;
				m_ZM.reachableThreat = ZMThreatCanReach( visible, m_ZM.sight.origin );
			}
			const bool urgent = visible != NULL && m_ZM.reachableThreat;
			const AgPBPath *heldPoint = IsZMHoldingPosition() ? waypoints.Get( m_ZM.goal ) : NULL;
			const bool occupiedCamp = heldPoint != NULL && m_ZM.campGoal;
			const bool helicopterWait = heldPoint != NULL && IsZEHelicopterWaitGoal( m_ZM.goal );
			const float holdRange = helicopterWait ? MAX( 96.0f, ZEHelicopterWaitRange( *heldPoint ) ) : 96.0f;
			if ( heldPoint != NULL && ( ( heldPoint->origin - origin ).Length2DSqr() > holdRange * holdRange ||
			     std::abs( heldPoint->origin.z - origin.z ) > 32.0f ) )
			{
				releaseGoal();
				m_ZM.planAt = now;
			}
			const bool unsafeLeg = urgent && (
				ZMThreatCanIntercept( routeNode, origin, m_ZM.sight.origin ) ||
				ZMThreatCanIntercept( waypoints.Get( RouteNode( m_iRouteIndex + 1 ) ), origin, m_ZM.sight.origin ) );
			const bool keepEscape = zeEscape && HasRoute() && m_ZM.escaping && !unsafeLeg;
			const bool seekRetreat = urgent && !keepEscape && ( !m_ZM.retreating || unsafeLeg );
			const bool waitingForTransport = zeEscape && m_ZM.escapeWaiting &&
				waypoints.GetTransport( m_ZM.escapeTransport ) != NULL;
			const bool boardingReady = waitingForTransport && now >= m_ZM.planAt &&
				AgPB_TransportAtDeparture( m_Ctx, m_ZM.escapeTransport );
			bool holdForPickup = false;
			if ( waitingForTransport && !boardingReady && !urgent && heldPoint != NULL && !HasRoute() &&
			     !m_ZM.escapeDepartures.HasElement( m_ZM.escapeTransport ) &&
			     waypoints.IsConnected( m_ZM.goal, m_ZM.escapeTransport ) )
			{
				const Vector delta = heldPoint->origin - origin;
				const float waitRange = helicopterWait ? ZEHelicopterWaitRange( *heldPoint ) : (float)heldPoint->radius;
				holdForPickup = AgPBTerminal::PositionInside( delta.x, delta.y, delta.z, waitRange,
					( flags & FL_ONGROUND ) != 0 );
				if ( holdForPickup && helicopterWait )
					helicopterWaitStation = heldPoint;
			}
			if ( holdForPickup && now >= m_ZM.planAt ) m_ZM.planAt = now + 0.2f;
			const bool seekEscape = zeEscape && !m_ZM.escaped && !holdForPickup &&
				( !HasRoute() || ( !m_ZM.escaping && !m_ZM.retreating ) || boardingReady );
			const bool seekCamp = !zeEscape && !HasRoute() && ( !IsZMHoldingPosition() || !m_ZM.campGoal );
			const AgPBRadio retreatCall = m_pInfo->GetHealth() <= 40 ? AgPBRadio::NeedBackup : AgPBRadio::FallBack;
			bool retreatRoute = keepEscape || ( m_ZM.retreating && !unsafeLeg );
			if ( now >= m_ZM.planAt && ( seekCamp || seekRetreat || seekEscape ) )
			{
				const bool wasRetreating = m_ZM.retreating;
				m_ZM.planAt = now + ( urgent ? 0.45f : 1.8f );
				const bool escape = zeEscape && !m_ZM.escaped && PlanZEObjectiveRoute( now, urgent ? threat : NULL );
				if ( escape ) retreatRoute = urgent;
				else if ( seekCamp || seekRetreat ) retreatRoute = PlanZMHuman( globals, threat, urgent ) && urgent;
				if ( m_ZM.retreating && retreatRoute && !wasRetreating ) SendRadio( retreatCall, now );
			}
			if ( urgent && !retreatRoute )
			{
				Vector away = origin - m_ZM.sight.origin;
				away.z = 0.0f;
				if ( VectorNormalize( away ) > 0.1f )
				{
					const Vector side( -away.y, away.x, 0.0f );
					if ( ZMGroundMove( origin + away * 160.0f, cmd ) ||
					     ZMGroundMove( origin + away * 95.0f + side * 95.0f, cmd ) ||
					     ZMGroundMove( origin + away * 95.0f - side * 95.0f, cmd ) )
					{
						releaseGoal();
						if ( occupiedCamp ) SendRadio( retreatCall, now );
						UpdateZMCombatOverlay( globals, cmd, visible );
						return;
					}
				}
				if ( unsafeLeg ) releaseGoal();
			}
		}
		else
		{
			edict_t *tracked = HandleToEdict( m_ZM.sight.handle );
			IPlayerInfo *enemy = ZMPlayer( tracked, opponent, m_ZM.sight.userId );
			const bool canPlan = now >= m_ZM.planAt;
			if ( enemy == NULL && scan )
			{
				// EBot DefaultUpdate adopts the first living teammate's
				// currently visible target when its retained target is invalid.
				CAgPBManager &bots = AgPB_Bots();
				for ( int i = 0; i < bots.Count(); ++i )
				{
					const CAgPB *other = bots.Get( i );
					const ZMSighting &sight = other->m_ZM.sight;
					edict_t *sharedTarget = HandleToEdict( sight.handle );
					if ( other == this || !other->m_ZM.enemyVisible || ZMPlayer( other->Edict(), role ) == NULL ||
					     sharedTarget == NULL || ( AgPB_ReadNetVarInt( sharedTarget, "m_fFlags" ) & FL_NOTARGET ) != 0 ) continue;
					enemy = ZMPlayer( sharedTarget, opponent, sight.userId );
					if ( enemy == NULL ) continue;
					tracked = sharedTarget;
					m_ZM.sight = sight;
					break;
				}
			}
			if ( visible != NULL && ( flags & FL_ONGROUND ) != 0 && !swimming &&
			     GetNetVarInt( "movetype", MOVETYPE_NONE ) == MOVETYPE_WALK )
			{
				const Vector delta = m_ZM.sight.origin - origin;
				const float distance = delta.Length2D();
				if ( distance > 0.01f && distance <= 260.0f && std::abs( delta.z ) < 32.0f )
				{
					const auto groundApproach = [&]( const Vector &direction ) {
						const float length = direction.Length2D();
						const float travel = MIN( length - PlayerHullSeparation( direction, length ), 240.0f );
						return travel >= 6.0f && ZMGroundMove( origin + direction * ( travel / length ), cmd );
					};
					const Vector targetVelocity = AgPB_ReadNetVarVector( visible, "m_vecVelocity" );
					const Vector projected = delta + Vector( targetVelocity.x, targetVelocity.y, 0.0f );
					const bool leading = targetVelocity.IsValid() &&
						AgPBZMMelee::LeadsForward( delta.x, delta.y, projected.x, projected.y ) && groundApproach( projected );
					const bool contact = distance <= PlayerHullSeparation( delta, distance ) + 6.0f;
					if ( leading || groundApproach( delta ) ||
					     ( contact && AgPB_HasGroundSupport( m_Ctx, origin, m_ZM.sight.origin ) ) )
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
						UpdateZMCombatOverlay( globals, cmd, visible );
						return;
					}
				}
			}
			if ( canPlan )
			{
				m_ZM.planAt = m_ZM.scanAt;
				const Vector enemyOrigin = enemy != NULL ? enemy->GetAbsOrigin() : vec3_origin;
				if ( enemy != NULL && enemyOrigin.IsValid() )
				{
					const bool targetChanged = !followPursuit || m_ZM.sight.handle != m_ZM.pursuit.handle ||
						m_ZM.sight.userId != m_ZM.pursuit.userId;
					const AgPBPath *goal = waypoints.Get( m_ZM.goal );
					const bool goalFellBehind = scan && goal != NULL && AgPBZMPursuit::GoalFellBehind(
						RouteNode( m_iRouteIndex + 1 ) >= 0, ( goal->origin - origin ).LengthSqr(),
						( goal->origin - enemyOrigin ).LengthSqr() );
					if ( !HasRoute() || targetChanged || goalFellBehind )
					{
						// Visibility acquires the identity. EBot's retained live
						// target continues at the client's current waypoint.
						ZMSighting target = m_ZM.sight;
						target.origin = enemyOrigin;
						const int enemyWaypoint = ZMClientWaypoint( tracked, enemyOrigin );
						if ( waypoints.IsValid( enemyWaypoint ) )
						{
							if ( !PlanZMZombie( now, &target, enemyWaypoint ) && ze && !HasRoute() )
								PlanZEZombieSearch( now );
						}
						else if ( !HasRoute() ) PlanZMZombie( now, NULL );
					}
				}
				else if ( !HasRoute() ) PlanZMZombie( now, NULL );
			}
		}
	}
	if ( HasRoute() )
	{
		const int arriving = m_ZM.goal;
		const bool camp = m_ZM.campGoal;
		const bool escaping = m_ZM.escaping;
		const int waitTransport = m_ZM.escapeWaiting ? m_ZM.escapeTransport : -1;
		UpdateRoute( globals, cmd, scan );
		routeDriven = true;
		if ( !HasRoute() )
		{
			const bool arrived = m_bRouteArrived;
			if ( arrived && !human && m_ZM.pursuing ) m_ZM.planAt = now;
			releaseGoal();
			if ( arrived && ( human || escaping ) )
			{
				if ( escaping )
				{
					const AgPBPath *reached = waypoints.Get( arriving );
					m_ZM.escapeCheckpoint = arriving;
					if ( arriving == m_ZM.escapeLocalGoal )
						m_ZM.escapeLocalGoal = -1;
					m_ZM.escaped = human && SafeTerminal( reached ) && ( reached->flags & AgPB_WP_GOAL ) != 0;
					if ( SafeTerminal( reached ) && ( reached->flags & AgPB_WP_CROSSING ) != 0 &&
					     !m_ZM.escapeCrossings.HasElement( arriving ) ) m_ZM.escapeCrossings.AddToTail( arriving );
					m_ZM.escapeWaiting = waitTransport >= 0;
					m_ZM.escapeTransport = waitTransport;
					m_ZM.planAt = now;
					RouteReport( "ze %s: waypoint=%d transport=%d",
						m_ZM.escaped ? "terminal reached" : ( m_ZM.escapeWaiting ? "waiting at embarkation" : "checkpoint reached" ),
						arriving, waitTransport );
				}
				if ( human ) hold( arriving, camp );
				if ( camp && IsZMHoldingPosition() && visible == NULL ) SendRadio( AgPBRadio::InPosition, now );
			}
			else if ( !arrived )
			{
				m_ZM.blockedGoal = arriving;
				m_ZM.blockedUntil = now + 4.0f;
			}
		}
	}
	if ( human && !HasRoute() && !IsZMHoldingPosition() ) hold( -1, false );
	if ( IsZMHoldingPosition() )
	{
		const AgPBPath *node = m_ZM.campGoal ? BotWaypoints().Get( m_ZM.goal ) : NULL;
		if ( node != NULL && ( node->flags & AgPB_WP_CROUCH ) != 0 ) cmd.buttons |= IN_DUCK;
		if ( visible == NULL )
		{
			UpdateIdleLook( globals, cmd );
			if ( m_Autonomy.lookWaypoint < 0 && ( flags & FL_ONGROUND ) != 0 )
			{
				if ( now >= m_ZM.sweepAt )
				{
					m_ZM.sweepAt = now + RandomFloat( 2.0f, 4.0f );
					m_ZM.sweepYaw = cmd.viewangles.y + RandomFloat( -100.0f, 100.0f );
				}
				const AgPBMovement::View view = AgPBMovement::ApproachView(
					cmd.viewangles.x, cmd.viewangles.y, 0.0f, m_ZM.sweepYaw, globals->interval_per_tick );
				cmd.viewangles.Init( view.pitch, view.yaw, 0.0f );
			}
		}
	}
	if ( helicopterWaitStation != NULL && IsZMHoldingPosition() && !HasRoute() )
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
			UpdateZMCombatOverlay( globals, cmd, visible );
		else
		{
			ObserveCombatShots();
			if ( NetVar_HandleIsValid( m_uCombatEnemy ) && AgPB_RefEHandle( visible ) != m_uCombatEnemy )
				ClearCombat( "ze-target-lost" );
		}
		return;
	}
	if ( AgPBMovement::CombatCanOverlay( committedRoute || movementOwnsCommand(), transportCommand, actionConflict ) )
		UpdateZMCombatOverlay( globals, cmd, visible );
	else if ( NetVar_HandleIsValid( m_uCombatEnemy ) ) ClearCombat( "zm-route-priority" );
}
