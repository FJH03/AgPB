// AgPB transport waypoint execution. MITNC-1.0-only.
#include <cstdio>
#include <engine/IEngineTrace.h>
#include <gametrace.h>
#include <in_buttons.h>
#include <mathlib/mathlib.h>
#include <engine/ICollideable.h>
#include <toolframework/itoolentity.h>

#include "bot.h"
#include "movement_control.h"
#include "obstacle.h"
#include "transport.h"
#include "waypoint.h"
#include "ze_escape_plan.h"

extern CGlobalVars *gpGlobals;

namespace
{
constexpr float StationTolerance = 8.0f;
constexpr float ApproachTimeout = 4.0f;
constexpr float JumpTimeout = 1.5f;
constexpr float TakeoffAhead = 4.0f;
constexpr float ExitRunUp = 52.0f;
constexpr float MaxStepOffDrop = 56.0f;
constexpr float TransitExitSpeed = 8.0f;
constexpr float TransitExitRange = 192.0f;
constexpr float HelicopterStopRadius = 70.0f;
constexpr float HelicopterWidth = 54.0f;
enum class TransportLanding { Deck, Ledge, Fixed, Helicopter };

bool IsNamedTrain( IServerTools &tools, edict_t *entity, const char *targetname )
{
	if ( entity == NULL || entity->IsFree() || entity->GetUnknown() == NULL ) return false;
	const char *classname = entity->GetClassName();
	if ( classname == NULL || V_stricmp( classname, "func_tracktrain" ) != 0 ) return false;
	CBaseEntity *base = entity->GetUnknown()->GetBaseEntity();
	char name[sizeof( AgPBTransport::targetname ) + 1];
	return base != NULL && tools.GetKeyValue( base, "targetname", name, sizeof( name ) ) &&
		V_stricmp( name, targetname ) == 0;
}

edict_t *FindTransportEntity( const BotEngineContext &ctx, const char *targetname )
{
	if ( ctx.pEngine == NULL || ctx.pGameEnts == NULL || ctx.pServerTools == NULL ||
	     targetname[0] == '\0' || targetname[0] == '!' || V_strstr( targetname, "*" ) != NULL ) return NULL;
	edict_t *match = NULL;
	if ( ctx.serverToolsNameLookup )
	{
		CBaseEntity *base = NULL;
		while ( ( base = ctx.pServerTools->FindEntityByName( base, targetname ) ) != NULL )
		{
			edict_t *entity = ctx.pGameEnts->BaseEntityToEdict( base );
			if ( !IsNamedTrain( *ctx.pServerTools, entity, targetname ) ) continue;
			if ( match != NULL ) return NULL;
			match = entity;
		}
		return match;
	}
	// The legacy public tools provide key reads without the name lookup API.
	const int first = gpGlobals != NULL ? gpGlobals->maxClients + 1 : 1;
	const int end = gpGlobals != NULL ? gpGlobals->maxEntities : MAX_EDICTS;
	for ( int i = first; i < end; ++i )
	{
		edict_t *entity = ctx.pEngine->PEntityOfEntIndex( i );
		if ( !IsNamedTrain( *ctx.pServerTools, entity, targetname ) ) continue;
		if ( match != NULL ) return NULL;
		match = entity;
	}
	return match;
}

struct TransportPose
{
	edict_t *entity = NULL;
	uintp handle = (uintp)INVALID_EHANDLE_INDEX;
	Vector origin;
	Vector anchor;
};

bool ReadTransportPose( const BotEngineContext &ctx, const AgPBTransport &transport, TransportPose &pose )
{
	pose.entity = FindTransportEntity( ctx, transport.targetname );
	pose.handle = AgPB_RefEHandle( pose.entity );
	if ( !NetVar_HandleIsValid( pose.handle ) ) return false;
	ICollideable *collision = pose.entity->GetCollideable();
	if ( collision == NULL || !IsSolid( collision->GetSolid(), collision->GetSolidFlags() ) ) return false;
	pose.origin = collision->GetCollisionOrigin();
	VectorTransform( transport.localAnchor, collision->CollisionToWorldTransform(), pose.anchor );
	return pose.origin.IsValid() && pose.anchor.IsValid();
}

bool ReadTransportVector( const BotEngineContext &ctx, edict_t *entity, const char *key, Vector &value )
{
	char text[96];
	CBaseEntity *base = entity->GetUnknown()->GetBaseEntity();
	return base != NULL && ctx.pServerTools->GetKeyValue( base, key, text, sizeof( text ) ) &&
		std::sscanf( text, "%f %f %f", &value.x, &value.y, &value.z ) == 3 && value.IsValid();
}

bool TransportStopped( const BotEngineContext &ctx, const TransportPose &pose )
{
	Vector linear, angular;
	return ReadTransportVector( ctx, pose.entity, "velocity", linear ) && linear.LengthSqr() <= 1.0f &&
		ReadTransportVector( ctx, pose.entity, "avelocity", angular ) && angular.LengthSqr() <= 1.0f;
}

bool TransportAt( const Vector &position, const Vector &station )
{
	return ( position - station ).LengthSqr() <= StationTolerance * StationTolerance;
}

bool CloseTo( const Vector &here, const Vector &point, float radius )
{
	const Vector delta = here - point;
	return delta.Length2DSqr() <= radius * radius && fabsf( delta.z ) <= 4.0f;
}

class TransportTraceFilter : public CTraceFilter
{
public:
	TransportTraceFilter( const BotEngineContext &ctx, IHandleEntity *self ) : m_Ctx( ctx ), m_Self( self ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int )
	{
		return entity != NULL && entity != m_Self && AgPB_BlocksWalkHull( m_Ctx.pTrace->GetCollideable( entity ) );
	}

private:
	const BotEngineContext &m_Ctx;
	IHandleEntity *m_Self;
};

void TraceTransportHull( const BotEngineContext &ctx, TransportTraceFilter &filter,
                         const Vector &from, const Vector &to, float height, trace_t &hit )
{
	Ray_t ray;
	ray.Init( from, to, Vector( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0.0f ),
		Vector( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS, height ) );
	ctx.pTrace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
}

edict_t *HitEntity( const BotEngineContext &ctx, const trace_t &hit )
{
	return hit.m_pEnt != NULL ? ctx.pGameEnts->BaseEntityToEdict( hit.m_pEnt ) : NULL;
}

bool TransportFloor( const trace_t &hit )
{
	return !hit.startsolid && !hit.allsolid && hit.fraction < 1.0f && hit.plane.normal.z >= 0.7f;
}

bool HelicopterFloor( const BotEngineContext &ctx, const TransportPose &pose, const Vector &point,
                      float stepSize, Vector &feet )
{
	const float inset = AgPB_HULL_RADIUS * 0.5f;
	Ray_t ray;
	ray.Init( point + Vector( 0, 0, stepSize ), point - Vector( 0, 0, stepSize ),
		Vector( -inset, -inset, 0 ), Vector( inset, inset, 1 ) );
	trace_t hit;
	ctx.pTrace->ClipRayToCollideable( ray, MASK_PLAYERSOLID, pose.entity->GetCollideable(), &hit );
	if ( !TransportFloor( hit ) ) return false;
	feet = hit.endpos;
	return true;
}

bool HelicopterLine( const BotEngineContext &ctx, TransportTraceFilter &filter, const Vector &from,
                     const Vector &to, unsigned int mask, float fraction )
{
	Ray_t ray;
	ray.Init( from, to );
	trace_t hit;
	ctx.pTrace->TraceRay( ray, mask, &filter, &hit );
	return !hit.startsolid && !hit.allsolid && hit.fraction >= fraction;
}

bool HelicopterRideTarget( const BotEngineContext &ctx, const TransportPose &pose, edict_t *self,
                           const Vector &here, bool crouch, float stepSize, Vector &target,
                           bool &visible, const char *&probe )
{
	// CS-EBOT 2333562, source/navigate.cpp, Bot::DoWaypointNav (WAYPOINT_HELICOPTER).
	// Copyright (c) 2003-2009, Yet Another POD-Bot Development Team.
	ICollideable *collision = pose.entity->GetCollideable();
	IServerNetworkable *player = self->GetNetworkable();
	if ( player == NULL ) return false;
	Vector mins, maxs;
	collision->WorldSpaceSurroundingBounds( &mins, &maxs );
	const Vector center = ( mins + maxs ) * 0.5f;
	if ( !center.IsValid() ) return false;

	Vector station;
	// A brush aircraft's box center can lie inside its fuselage. The authored
	// deck anchor identifies the cabin floor for movement in that case.
	if ( !HelicopterFloor( ctx, pose, Vector( center.x, center.y, pose.anchor.z ), stepSize, station ) &&
	     !HelicopterFloor( ctx, pose, pose.anchor, stepSize, station ) ) return false;
	const Vector midHeight( 0, 0, ( crouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) * 0.5f );
	const Vector point = station + midHeight;
	TransportTraceFilter filter( ctx, player->GetEntityHandle() );
	target = station;
	visible = HelicopterLine( ctx, filter, here + midHeight, point, MASK_VISIBLE, 1.0f );
	if ( visible && fabsf( here.z - station.z ) <= stepSize &&
	     ( here - center ).Length2DSqr() < HelicopterStopRadius * HelicopterStopRadius )
	{
		probe = "heli-settled";
		return false;
	}
	probe = visible ? "heli-center" : "heli-center-hidden";
	if ( !visible )
	{
		Vector right;
		AngleVectors( collision->GetCollisionAngles(), NULL, &right, NULL );
		const Vector sides[] = { center + right * HelicopterWidth, center - right * HelicopterWidth };
		const int first = ( here - sides[0] ).Length2DSqr() < ( here - sides[1] ).Length2DSqr() ? 0 : 1;
		for ( int side = first; side < 2; ++side )
		{
			Vector feet;
			if ( !HelicopterFloor( ctx, pose, Vector( sides[side].x, sides[side].y, pose.anchor.z ), stepSize, feet ) ||
			     !HelicopterLine( ctx, filter, point, feet + midHeight, MASK_PLAYERSOLID, 0.99f ) ||
			     !AgPB_CanTraverseGround( ctx, self, here, feet, crouch, stepSize ) ) continue;
			target = feet;
			probe = side == 0 ? "heli-right" : "heli-left";
			break;
		}
	}
	return true;
}

bool CanStepOffTransport( const CAgPB &bot, const BotEngineContext &ctx, const TransportPose &pose,
                          const Vector &from, const Vector &exit, bool crouch, float stepSize )
{
	if ( AgPB_CanTraverseGround( ctx, bot.Edict(), from, exit, crouch, stepSize ) ) return true;
	const Vector delta( exit.x - from.x, exit.y - from.y, 0.0f );
	const float drop = from.z - exit.z;
	const float length = delta.Length2D();
	IServerNetworkable *network = bot.Edict()->GetNetworkable();
	if ( network == NULL || drop <= 0.0f || drop > MaxStepOffDrop || length > 128.0f ) return false;

	// A dock or pad may be lower than the deck by more than one stair step.
	// The hull must clear the doorway, with the fixed floor below the deck edge.
	TransportTraceFilter filter( ctx, network->GetEntityHandle() );
	const float height = crouch ? AgPB_HullDuckHeight() : AgPB_HullStandHeight();
	const Vector lifted = from + Vector( 0.0f, 0.0f, 0.1f );
	trace_t hit;
	TraceTransportHull( ctx, filter, lifted, lifted + delta, height, hit );
	if ( hit.DidHit() ) return false;
	const int steps = MAX( 1, (int)ceilf( length / ( AgPB_HULL_RADIUS * 0.5f ) ) );
	bool leftDeck = false;
	for ( int i = 1; i <= steps; ++i )
	{
		const Vector above = lifted + delta * ( (float)i / steps );
		TraceTransportHull( ctx, filter, above, Vector( above.x, above.y, exit.z - 4.0f ), height, hit );
		if ( !TransportFloor( hit ) ) return false;
		if ( AgPB_RefEHandle( HitEntity( ctx, hit ) ) == pose.handle )
		{
			if ( leftDeck ) return false;
			continue;
		}
		if ( fabsf( hit.endpos.z - exit.z ) > 4.0f ) return false;
		leftDeck = true;
	}
	return leftDeck;
}

bool FindTransportLedge( const BotEngineContext &ctx, const TransportPose &pose, const Vector &direction,
                         const Vector &exit, float stepSize, Vector &ledge, bool transit )
{
	ICollideable *collision = pose.entity->GetCollideable();
	float first = 0.0f, last = 0.0f, span = 0.0f, height = 0.0f;
	const float minRise = stepSize + 2.0f;
	const float range = transit ? TransitExitRange : 96.0f;
	for ( float offset = 4.0f; offset <= range; offset += 4.0f )
	{
		const Vector point = pose.anchor + direction * offset;
		if ( DotProduct( exit - point, direction ) < 24.0f ) break;
		Ray_t ray;
		const Vector top = point + Vector( 0, 0, AgPB_JUMP_HEIGHT );
		const Vector bottom = point + Vector( 0, 0, minRise );
		if ( transit )
		{
			// Narrow rails can support a player's feet between the line samples.
			const float halfFoot = AgPB_HULL_RADIUS * 0.5f;
			ray.Init( top, bottom, Vector( -halfFoot, -halfFoot, 0 ), Vector( halfFoot, halfFoot, 1 ) );
		}
		else ray.Init( top, bottom );
		trace_t hit;
		ctx.pTrace->ClipRayToCollideable( ray, MASK_PLAYERSOLID, collision, &hit );
		if ( !TransportFloor( hit ) || hit.endpos.z < exit.z - AgPB_JUMP_HEIGHT_DUCK )
		{
			last = first = 0.0f;
			continue;
		}
		if ( last == 0.0f || fabsf( hit.endpos.z - height ) > 1.0f )
		{
			first = offset;
			height = hit.endpos.z;
		}
		last = offset;
		if ( last - first <= span ) continue;
		span = last - first;
		ledge = pose.anchor + direction * ( ( first + last ) * 0.5f );
		ledge.z = height;
	}
	return span >= 8.0f;
}

const char *TransportJumpFailure( const CAgPB &bot, const BotEngineContext &ctx, const TransportPose &pose,
                                  const Vector &from, const Vector &goal, const Vector &velocity,
                                  TransportLanding landing, bool crouch, float interval, float &hitZ,
                                  float authoredZ = 0.0f )
{
	hitZ = 0.0f;
	IServerNetworkable *net = bot.Edict()->GetNetworkable();
	const Vector delta = goal - from;
	if ( net == NULL || !velocity.IsValid() ) return "no-motion-observation";
	const float minSpeed = landing == TransportLanding::Helicopter ? 0.0f :
		( landing == TransportLanding::Ledge ? 55.0f : 80.0f );
	if ( velocity.x * delta.x + velocity.y * delta.y < minSpeed * delta.Length2D() ) return "run-up";
	TransportTraceFilter filter( ctx, net->GetEntityHandle() );
	const float hullHeight = AgPB_HullDuckHeight();
	const float jumpHeight = crouch ? AgPB_JUMP_HEIGHT_DUCK : AgPB_JUMP_HEIGHT;
	static ConVarRef gravity( "sv_gravity" );
	const float playerGravity = bot.GetNetVarFloat( "m_flGravity", 1.0f );
	const float g = ( gravity.IsValid() ? gravity.GetFloat() : 800.0f ) * ( playerGravity == 0.0f ? 1.0f : playerGravity );
	if ( !IsFinite( g ) || g <= 0.0f ) return "gravity";
	// Native CS movement sets this impulse and applies the current stamina.
	const float stamina = bot.GetNetVarFloat( "m_flStamina", 0.0f );
	const float impulse = ( authoredZ + sqrtf( 2.0f * 800.0f * jumpHeight ) ) *
		clamp( 1.0f - stamina * 0.00019f, 0.0f, 1.0f ) - 0.5f * g * interval;
	// CS movement clears the ground and then applies its automatic bot tuck.
	// FinishDuck preserves the hull center in air, raising the feet.
	const float tuck = crouch ? 0.0f : ( AgPB_HullStandHeight() - hullHeight ) * 0.5f;
	const Vector start = from + Vector( 0, 0, tuck + 0.1f );
	Vector previous = start;
	Vector horizontal( velocity.x, velocity.y, 0.0f );
	Vector wish( delta.x, delta.y, 0.0f );
	const bool helicopter = landing == TransportLanding::Helicopter;
	const float dt = helicopter ? interval : 0.02f;
	if ( !IsFinite( dt ) || dt <= 0.0f ) return "tick-interval";
	float airAccel = 0.0f;
	if ( helicopter )
	{
		static ConVarRef acceleration( "sv_airaccelerate" );
		if ( VectorNormalize( wish ) < 0.01f ) return "no-horizontal-target";
		airAccel = ( acceleration.IsValid() ? acceleration.GetFloat() : 10.0f ) *
			bot.GetNetVarFloat( "m_flMaxspeed", 0.0f ) * dt;
	}
	for ( int step = 1; step * dt <= JumpTimeout; ++step )
	{
		const float time = step * dt;
		Vector next = start + horizontal * time;
		if ( helicopter )
		{
			// Source AirMove accelerates toward the command even from rest, with
			// a 30 u/s cap on the velocity component in that direction.
			horizontal += wish * MAX( 0.0f, MIN( airAccel, 30.0f - DotProduct( horizontal, wish ) ) );
			next = previous + horizontal * dt;
		}
		next.z = start.z + ( impulse * time - 0.5f * g * time * time );
		trace_t hit;
		TraceTransportHull( ctx, filter, previous, next, hullHeight, hit );
		if ( hit.DidHit() )
		{
			hitZ = hit.endpos.z;
			if ( !TransportFloor( hit ) || impulse >= g * time ) return "arc-blocked";
			if ( fabsf( hit.endpos.z - goal.z ) > 4.0f ) return "wrong-height";
			edict_t *floor = HitEntity( ctx, hit );
			const bool carrierFloor = AgPB_RefEHandle( floor ) == pose.handle;
			if ( helicopter )
				return carrierFloor && ( hit.endpos - goal ).Length2DSqr() < delta.Length2DSqr() ? NULL : "wrong-deck";
			if ( landing != TransportLanding::Fixed )
			{
				const float tolerance = landing == TransportLanding::Deck ? 72.0f : 8.0f;
				return carrierFloor && ( hit.endpos - goal ).Length2DSqr() <= tolerance * tolerance ?
					NULL : "wrong-deck";
			}
			if ( carrierFloor || ( hit.endpos - goal ).Length2DSqr() > 64.0f * 64.0f ) return "wrong-landing";
			// Require meaningful overlap with the pier at predicted contact.
			// A hull touching the lip is too sensitive to discrete movement.
			Vector inside = hit.endpos;
			const Vector toward = goal - inside;
			const float span = toward.Length2D();
			if ( span > 0.01f )
				inside += Vector( toward.x, toward.y, 0 ) * ( MIN( 8.0f, span ) / span );
			return AgPB_HasGroundSupport( ctx, inside, inside ) ? NULL : "no-pier-support";
		}
		previous = next;
	}
	return "no-landing";
}
}

bool AgPB_TransportAnchor( const BotEngineContext &ctx, int waypoint, Vector &anchor )
{
	const AgPBTransport *transport = BotWaypoints().GetTransport( waypoint );
	TransportPose pose;
	if ( transport == NULL || !ReadTransportPose( ctx, *transport, pose ) ) return false;
	anchor = pose.anchor;
	return true;
}

bool AgPB_TransportAtDeparture( const BotEngineContext &ctx, int waypoint )
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	const AgPBTransport *transport = waypoints.GetTransport( waypoint );
	const AgPBPath *node = waypoints.Get( waypoint );
	TransportPose pose;
	return transport != NULL && node != NULL && ReadTransportPose( ctx, *transport, pose ) &&
		TransportAt( pose.anchor, node->origin ) && TransportStopped( ctx, pose );
}

bool AgPB_TransportAtArrival( const BotEngineContext &ctx, int waypoint )
{
	const AgPBTransport *transport = BotWaypoints().GetTransport( waypoint );
	TransportPose pose;
	return transport != NULL && ReadTransportPose( ctx, *transport, pose ) &&
		TransportAt( pose.origin, transport->arrivalOrigin ) && TransportStopped( ctx, pose );
}

bool CAgPB::IsStandingOnTransport( uintp carrier ) const
{
	if ( !NetVar_HandleIsValid( carrier ) || ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) return false;
	uintp ground;
	if ( !GetNetVarHandleValue( "m_hGroundEntity", &ground ) ) return false;
	for ( int i = 0; i < MAX_EDICTS && NetVar_HandleIsValid( ground ) && NetVar_HandleEntry( ground ) != 0; ++i )
	{
		edict_t *entity = HandleToEdict( ground );
		if ( entity == NULL ) return false;
		if ( ground == carrier ) return true;
		// Brush decks can be separately parented to the moving platform.
		const BotNetVar *parent = AgPB_FindEntityNetVar( entity, "moveparent" );
		const void *base = AgPB_EntityBase( entity );
		if ( parent == NULL || parent->type != DPT_Int || base == NULL ) return false;
		const uintp next = NetVar_GetHandle( base, *parent );
		if ( next == ground ) return false;
		ground = next;
	}
	return false;
}

int CAgPB::SupportedTransportWaypoint() const
{
	CAgPBWaypoints &waypoints = BotWaypoints();
	if ( !waypoints.HasTransports() ) return -1;
	if ( waypoints.GetTransport( m_Transport.waypoint ) != NULL && IsStandingOnTransport( m_Transport.carrier ) )
		return m_Transport.waypoint;
	uintp ground;
	if ( !GetNetVarHandleValue( "m_hGroundEntity", &ground ) || !NetVar_HandleIsValid( ground ) ||
	     NetVar_HandleEntry( ground ) == 0 ) return -1;
	for ( int i = 0; i < waypoints.Count(); ++i )
	{
		const AgPBTransport *transport = waypoints.GetTransport( i );
		if ( transport == NULL ) continue;
		const uintp carrier = AgPB_RefEHandle( FindTransportEntity( m_Ctx, transport->targetname ) );
		if ( IsStandingOnTransport( carrier ) ) return i;
	}
	return -1;
}

bool CAgPB::HasCommittedTransportLeg( int carriedBy ) const
{
	const int node = RouteNode( m_iRouteIndex );
	return node >= 0 && ( node == carriedBy || ( node == m_Transport.waypoint &&
		( m_Transport.phase == TransportPhase::ToLedge || m_Transport.phase == TransportPhase::Disembarking ) ) );
}

void CAgPB::ReportTransport() const
{
	if ( m_Transport.waypoint < 0 ) return;
	const char *phase = "approach";
	switch ( m_Transport.phase )
	{
		case TransportPhase::Approach: break;
		case TransportPhase::Boarding: phase = "boarding"; break;
		case TransportPhase::Ride: phase = "ride"; break;
		case TransportPhase::RunUp: phase = "run-up"; break;
		case TransportPhase::ToLedge: phase = "to-ledge"; break;
		case TransportPhase::Disembarking: phase = "disembarking"; break;
	}
	const AgPBTransport *transport = BotWaypoints().GetTransport( m_Transport.waypoint );
	TransportPose pose;
	const bool ready = transport != NULL && ReadTransportPose( m_Ctx, *transport, pose ) &&
		pose.handle == m_Transport.carrier && TransportAt( pose.origin, transport->arrivalOrigin ) &&
		TransportStopped( m_Ctx, pose );
	RouteReport( "transport waypoint=#%d phase=%s carrier=%d supported=%d arrival=%d ledge=%d "
		"jump_probe=%s jump_speed=%.1f jump_hit_z=%.1f", m_Transport.waypoint, phase,
		NetVar_HandleEntry( m_Transport.carrier ), IsStandingOnTransport( m_Transport.carrier ) ? 1 : 0,
		ready ? 1 : 0, m_Transport.hasLedge ? 1 : 0,
		m_Transport.jumpProbe, m_Transport.jumpSpeed, m_Transport.jumpHitZ );
}

void CAgPB::TransportCommand( CBotCmd &cmd, const Vector &delta, float speed ) const
{
	const float distance = delta.Length2D();
	if ( distance < 0.01f ) return;
	const float scale = speed / distance;
	const AgPBMovement::LocalWish local = AgPBMovement::WorldToLocal( delta.x * scale, delta.y * scale,
		cmd.viewangles.y );
	cmd.forwardmove = local.forward;
	cmd.sidemove = local.side;
}

bool CAgPB::UpdateZEBoardingAvoidance( CGlobalVars *globals, CBotCmd &cmd, int entry, int carrier )
{
	if ( AgPB_GameMode() != AgPB_MODE_ZE || m_ZM.role != AgPBZRRole::Human || !m_ZM.escaping ||
	     m_ZM.escapeWaiting || m_ZM.escapeTransport != carrier || m_uRouteTaskToken != m_ZM.task ||
	     m_Ctx.pTrace == NULL || m_Ctx.pEngine == NULL ) return false;
	const int flags = GetNetVarInt( "m_fFlags" );
	if ( ( flags & FL_ONGROUND ) == 0 || GetNetVarInt( "movetype" ) != MOVETYPE_WALK ||
	     GetNetVarInt( "m_nWaterLevel" ) >= 2 ) return false;

	CAgPBWaypoints &waypoints = BotWaypoints();
	const AgPBPath *takeoff = waypoints.Get( entry );
	const AgPBPath *deck = waypoints.Get( carrier );
	const Vector here = m_pInfo->GetAbsOrigin();
	if ( takeoff == NULL || deck == NULL || !here.IsValid() ||
	     ( here - takeoff->origin ).LengthSqr() >= 80.0f * 80.0f ) return false;
	const Vector velocity = GetNetVarVector( "m_vecVelocity" );
	const float speed = GetNetVarFloat( "m_flMaxspeed", 0.0f );
	if ( !velocity.IsValid() || !IsFinite( speed ) || speed <= 0.0f ) return false;
	Vector forward = takeoff->origin - here;
	if ( RouteNode( m_iRouteIndex ) == carrier &&
	     ( CloseTo( here, takeoff->origin, 4.0f ) || waypoints.JumpVelocity( entry, carrier ) == vec3_origin ) )
		forward = deck->origin - here;
	forward.z = 0.0f;
	if ( VectorNormalize( forward ) <= 0.01f ) return false;

	// CS-EBOT CheckStuck picks the closest friend before comparing priorities.
	// ZR supplies the role and the actual collision hull supplies semiclip state.
	edict_t *blocker = NULL;
	IPlayerInfo *nearest = NULL;
	int blockerSlot = -1;
	float distance = speed * speed;
	const float bottom = here.z + m_pInfo->GetPlayerMins().z;
	const float top = here.z + m_pInfo->GetPlayerMaxs().z;
	for ( int slot = 1; slot <= globals->maxClients; ++slot )
	{
		if ( slot == m_iIndex ) continue;
		edict_t *entity = m_Ctx.pEngine->PEntityOfEntIndex( slot );
		IPlayerInfo *ally = PlayerAvoidanceAlly( entity );
		if ( ally == NULL ) continue;
		const Vector origin = ally->GetAbsOrigin();
		const float allyDistance = ( origin - here ).LengthSqr();
		if ( !origin.IsValid() || allyDistance >= distance || origin.z + ally->GetPlayerMins().z >= top ||
		     origin.z + ally->GetPlayerMaxs().z <= bottom ) continue;
		blocker = entity;
		nearest = ally;
		blockerSlot = slot;
		distance = allyDistance;
	}
	if ( nearest == NULL || !AgPBZE::YieldsToPlayer( m_iIndex, blockerSlot, nearest->IsFakeClient() ) ) return false;
	const Vector neighbor = nearest->GetAbsOrigin();
	const Vector otherVelocity = AgPB_ReadNetVarVector( blocker, "m_vecVelocity" );
	if ( !otherVelocity.IsValid() ) return false;
	const bool crouch = ( flags & FL_DUCKING ) != 0;
	const float horizon = globals->interval_per_tick * ( !crouch && velocity.Length2DSqr() > 14.0f * 14.0f ? 10.0f : 5.0f );
	const Vector predicted = here + ( forward * speed + velocity ) * horizon;
	const Vector otherPredicted = neighbor + otherVelocity * horizon;
	if ( !AgPBZE::ApproachingPlayer( distance, ( predicted - neighbor ).LengthSqr(),
	     ( here - otherPredicted ).LengthSqr(), ( predicted - otherPredicted ).LengthSqr() ) ) return false;

	// CheckStuck steers sideways away from the friend and reverses behind it.
	// The Source walk probe proves the floor and permits only monotone escape
	// from this particular already-overlapping teammate hull.
	const Vector away = here - neighbor;
	const Vector right( forward.y, -forward.x, 0.0f );
	const Vector side = DotProduct( away, right ) > 0.0f ? right : -right;
	const Vector back = -forward;
	cmd.forwardmove = cmd.sidemove = cmd.upmove = 0.0f;
	cmd.buttons &= ~( IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT | IN_JUMP );
	if ( CanPlayerAvoidStep( side * ( 48.0f / 0.2f ), crouch, globals->interval_per_tick, blocker ) )
		TransportCommand( cmd, side, speed );
	else if ( CanPlayerAvoidStep( -side * ( 48.0f / 0.2f ), crouch, globals->interval_per_tick, blocker ) )
		TransportCommand( cmd, -side, speed );
	else if ( DotProduct( away, forward ) <= 0.0f &&
	          CanPlayerAvoidStep( back * ( 48.0f / 0.2f ), crouch, globals->interval_per_tick, blocker ) )
		TransportCommand( cmd, back, speed );
	if ( m_Transport.waypoint == carrier ) m_Transport.jumpProbe = "teammate-yield";
	m_iTransportCommandTick = globals->tickcount;
	ResetPropAvoidance();
	ResetRouteProgress( globals->curtime );
	return true;
}

bool CAgPB::UpdateTransportRoute( CGlobalVars *globals, CBotCmd &cmd )
{
	if ( !HasRoute() || m_pInfo == NULL ) return false;
	const int index = RouteNode( m_iRouteIndex );
	CAgPBWaypoints &waypoints = BotWaypoints();
	const AgPBPath *node = waypoints.Get( index );
	if ( node == NULL ) return false;
	if ( ( node->flags & AgPB_WP_TRANSPORT ) == 0 )
	{
		const int next = RouteNode( m_iRouteIndex + 1 );
		unsigned int leg = 0;
		return waypoints.GetTransport( next ) != NULL && waypoints.IsConnected( index, next, &leg ) &&
			( leg & AgPB_PATH_JUMP ) != 0 && UpdateZEBoardingAvoidance( globals, cmd, index, next );
	}
	m_iTransportCommandTick = globals->tickcount;
	cmd.forwardmove = cmd.sidemove = cmd.upmove = 0.0f;
	cmd.buttons &= ~( IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT | IN_JUMP );
	ResetPropAvoidance();
	ResetRouteProgress( globals->curtime );
	const auto fail = [&]( const char *reason ) {
		RouteReport( "transport waypoint #%d: %s", index, reason );
		ClearRoute();
		return true;
	};
	const AgPBTransport *transport = waypoints.GetTransport( index );
	TransportPose pose;
	if ( transport == NULL || m_Ctx.pTrace == NULL || !ReadTransportPose( m_Ctx, *transport, pose ) )
		return fail( "carrier unavailable" );
	const float now = globals->curtime;
	if ( m_Transport.waypoint != index )
	{
		m_Transport = TransportRoute();
		m_Transport.waypoint = index;
		m_Transport.carrier = pose.handle;
		m_Transport.deadline = now + ApproachTimeout;
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
			if ( ( node->connectionFlags[slot] & AgPB_PATH_TRANSIT_EXIT ) != 0 )
				m_Transport.pendingTransitExits |= 1u << slot;
	}
	else if ( m_Transport.carrier != pose.handle )
		return fail( "carrier identity changed" );

	const Vector here = m_pInfo->GetAbsOrigin();
	if ( !here.IsValid() ) return fail( "invalid player origin" );
	const int flags = GetNetVarInt( "m_fFlags" );
	const bool grounded = ( flags & FL_ONGROUND ) != 0;
	const bool aboard = IsStandingOnTransport( pose.handle );
	const bool helicopter = ( node->flags & AgPB_WP_HELICOPTER ) != 0;
	const bool crouch = ( flags & FL_DUCKING ) != 0;
	const float stepSize = GetNetVarFloat( "m_flStepSize", 18.0f );
	const Vector velocity = GetNetVarVector( "m_vecVelocity" );
	const int terminalExit = RouteNode( m_iRouteIndex + 1 );
	Vector carrierVelocity( 0, 0, 0 );
	bool transitReady = false;
	const bool canChooseTransit = m_Transport.pendingTransitExits != 0 && aboard && terminalExit >= 0 &&
		AgPB_GameMode() == AgPB_MODE_ZE && m_ZM.role != AgPBZRRole::Unknown && m_ZM.task != 0 &&
		m_uRouteTaskToken == m_ZM.task && m_Tasks.Current().token == m_ZM.task;
	if ( ( canChooseTransit || m_Transport.transitExit >= 0 ) &&
	     !TransportAt( pose.anchor, node->origin ) && !TransportAt( pose.origin, transport->arrivalOrigin ) )
	{
		Vector angular;
		transitReady = ReadTransportVector( m_Ctx, pose.entity, "velocity", carrierVelocity ) &&
			carrierVelocity.LengthSqr() <= TransitExitSpeed * TransitExitSpeed &&
			ReadTransportVector( m_Ctx, pose.entity, "avelocity", angular ) && angular.LengthSqr() <= 1.0f;
	}
	const auto inTransitRange = [&]( const AgPBPath *landing ) {
		return landing != NULL && ( landing->origin - pose.anchor ).LengthSqr() <= TransitExitRange * TransitExitRange;
	};
	if ( m_Transport.transitExit >= 0 && aboard && m_Transport.phase != TransportPhase::Disembarking &&
	     ( !transitReady || !inTransitRange( waypoints.Get( m_Transport.transitExit ) ) ) )
	{
		RouteReport( "transport waypoint #%d: missed transit exit #%d, continuing aboard", index, m_Transport.transitExit );
		m_Transport.transitExit = -1;
		m_Transport.ledgeChecked = m_Transport.hasLedge = false;
		m_Transport.phase = TransportPhase::Ride;
	}
	if ( canChooseTransit && transitReady && m_Transport.phase == TransportPhase::Ride && m_Transport.transitExit < 0 )
	{
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			const unsigned int bit = 1u << slot;
			if ( ( m_Transport.pendingTransitExits & bit ) == 0 ) continue;
			const int candidate = node->index[slot];
			const AgPBPath *landing = waypoints.Get( candidate );
			if ( !inTransitRange( landing ) || ( landing->flags & AgPB_WP_TRANSPORT ) != 0 ||
			     !waypoints.IsPassable( candidate, WaypointTeam() ) ||
			     !AgPB_HasGroundSupport( m_Ctx, landing->origin, landing->origin ) ) continue;
			m_Transport.pendingTransitExits &= ~bit;
			const bool leave = RandomInt( 0, 1 ) != 0;
			RouteReport( "transport waypoint #%d: transit exit #%d %s", index, candidate, leave ? "selected" : "passed" );
			if ( !leave ) continue;
			m_Transport.transitExit = candidate;
			m_Transport.ledgeChecked = m_Transport.hasLedge = false;
			break;
		}
	}
	const bool transit = m_Transport.transitExit >= 0;
	const int exitIndex = transit ? m_Transport.transitExit : terminalExit;
	const AgPBPath *exit = waypoints.Get( exitIndex );
	if ( AgPB_IsInfectionMode( AgPB_GameMode() ) && !HasCommittedTransportLeg( aboard ? index : -1 ) )
	{
		const int team = WaypointTeam();
		if ( !waypoints.IsPassable( index, team ) || ( exit != NULL && !waypoints.IsPassable( exitIndex, team ) ) )
			return fail( "waypoint unavailable for current ZR role" );
	}
	const auto advance = [&]() {
		RouteReport( "transport waypoint #%d %s", index, exit == NULL ? "deck reached" : "disembarked" );
		unsigned int exitLeg = 0;
		const bool jumped = waypoints.IsConnected( index, exitIndex, &exitLeg ) &&
			( exitLeg & AgPB_PATH_JUMP ) != 0;
		m_Transport = TransportRoute();
		++m_iRouteIndex;
		m_flRouteSettleSince = -1.0f;
		m_bRouteLegAirborne = jumped;
		AgPBJump::Reset( m_JumpLaunch );
		if ( exit == NULL )
		{
			ClearRoute();
			m_bRouteArrived = true;
			m_uRouteTaskToken = m_Tasks.Current().token;
		}
	};
	const auto guide = [&]( const Vector &target, float speed ) {
		TransportCommand( cmd, target - here, speed );
	};
	const auto walkTo = [&]( const Vector &target, float speed ) {
		if ( AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, target, crouch, stepSize ) )
			guide( target, speed );
	};
	const auto beginJump = [&]( TransportPhase phase, const Vector &target ) {
		m_Transport.phase = phase;
		m_Transport.leftGround = false;
		m_Transport.deadline = now + JumpTimeout;
		guide( target, 250.0f );
		cmd.buttons |= IN_JUMP;
	};
	const auto jumpLands = [&]( const Vector &target, TransportLanding landing ) {
		m_Transport.jumpSpeed = velocity.Length2D();
		const Vector launch = transit && landing == TransportLanding::Fixed ? velocity + carrierVelocity : velocity;
		const char *failure = TransportJumpFailure( *this, m_Ctx, pose, here, target, launch,
			landing, crouch, globals->interval_per_tick, m_Transport.jumpHitZ );
		m_Transport.jumpProbe = failure != NULL ? failure : "clear";
		return failure == NULL;
	};
	const bool canJump = grounded && ( m_LastSubmittedCmd.buttons & IN_JUMP ) == 0;
	if ( transit && m_Transport.hasLedge )
	{
		m_Transport.ledge += pose.origin - m_Transport.ledgeCarrierOrigin;
		m_Transport.ledgeCarrierOrigin = pose.origin;
	}
	if ( m_Transport.phase == TransportPhase::ToLedge )
	{
		if ( !grounded && now < m_Transport.deadline )
		{
			guide( m_Transport.ledge - Vector( velocity.x, velocity.y, 0 ) * 0.075f, 125.0f );
			return true;
		}
		if ( !aboard ) return fail( "lost carrier during the ledge jump" );
		m_Transport.phase = TransportPhase::Ride;
	}
	if ( m_Transport.phase == TransportPhase::Disembarking )
	{
		if ( exit == NULL ) return fail( "exit waypoint disappeared" );
		if ( grounded && !aboard )
		{
			const Vector error = here - exit->origin;
			if ( error.Length2DSqr() > 72.0f * 72.0f || fabsf( error.z ) > stepSize )
				return fail( "landed outside the authored exit" );
			if ( transit )
			{
				if ( !AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, exit->origin, crouch, stepSize ) )
					return fail( "transit exit has no grounded continuation" );
				CUtlVector<int> landing;
				landing.AddToTail( exitIndex );
				if ( AdoptZMRoute( exitIndex, landing, now, false, false, AgPB_NoTransport ) )
					RouteReport( "transport waypoint #%d: disembarked at transit exit #%d", index, exitIndex );
				return true;
			}
			advance();
			return true;
		}
		if ( !grounded ) m_Transport.leftGround = true;
		if ( !grounded && now < m_Transport.deadline )
		{
			guide( exit->origin - Vector( velocity.x, velocity.y, 0 ) * 0.1f, 250.0f );
			return true;
		}
		unsigned int leg = 0;
		waypoints.IsConnected( index, exitIndex, &leg );
		if ( aboard && ( ( leg & AgPB_PATH_JUMP ) == 0 || transit ) && ( !transit || transitReady ) &&
		     now < m_Transport.deadline &&
		     CanStepOffTransport( *this, m_Ctx, pose, here, exit->origin, crouch, stepSize ) )
		{
			guide( exit->origin, 190.0f );
			return true;
		}
		if ( aboard )
		{
			m_Transport.phase = TransportPhase::Ride;
			m_Transport.leftGround = false;
			return true;
		}
		return fail( "lost carrier before landing" );
	}
	if ( aboard )
	{
		m_Transport.leftGround = false;
		if ( m_Transport.phase == TransportPhase::Approach || m_Transport.phase == TransportPhase::Boarding )
		{
			m_Transport.phase = TransportPhase::Ride;
			m_Transport.deadline = 0.0f;
			RouteReport( "transport waypoint #%d boarded %s (edict %d)", index, transport->targetname,
				NetVar_HandleEntry( pose.handle ) );
		}
		const float deckRadius = clamp( (float)node->radius, 4.0f, 12.0f );
		const bool atAnchor = CloseTo( here, pose.anchor, deckRadius );
		if ( exit == NULL )
		{
			if ( atAnchor ) advance();
			else walkTo( pose.anchor, 100.0f );
			return true;
		}
		unsigned int leg = 0;
		if ( !waypoints.IsConnected( index, exitIndex, &leg ) ) return fail( "missing authored exit edge" );
		const bool arrived = transit ? transitReady :
			TransportAt( pose.origin, transport->arrivalOrigin ) && TransportStopped( m_Ctx, pose );
		if ( !arrived || !AgPB_HasGroundSupport( m_Ctx, exit->origin, exit->origin ) )
		{
			m_Transport.phase = TransportPhase::Ride;
			if ( helicopter && !arrived )
			{
				Vector target;
				bool visible = false;
				const char *stance = "heli-no-floor";
				if ( HelicopterRideTarget( m_Ctx, pose, m_pEdict, here, crouch, stepSize, target, visible, stance ) )
				{
					const float maxSpeed = GetNetVarFloat( "m_flMaxspeed", 0.0f );
					// A native hop inherits the carrier's motion on takeoff. Only use
					// a stationary hull to validate a proposed cabin jump arc.
					if ( visible && canJump && velocity.IsValid() &&
					     velocity.Length2D() < maxSpeed * 0.5f && TransportStopped( m_Ctx, pose ) &&
					     jumpLands( target, TransportLanding::Helicopter ) )
					{
						guide( target, maxSpeed );
						cmd.buttons |= IN_JUMP;
						stance = "heli-hop";
					}
					else if ( AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, target, crouch, stepSize ) )
						guide( target, 100.0f );
					else
					{
						// Move along a supported skid toward the cabin lip before hopping.
						Vector direction( target.x - here.x, target.y - here.y, 0.0f );
						const float distance = VectorNormalize( direction );
						const float stride = MIN( distance, 100.0f * globals->interval_per_tick );
						const Vector step = here + direction * stride;
						Vector floor;
						if ( visible && stride > 0.0f &&
						     HelicopterFloor( m_Ctx, pose, step, stepSize, floor ) &&
						     AgPB_CanTraverseGround( m_Ctx, m_pEdict, here, step, crouch, stepSize ) )
						{
							guide( target, 100.0f );
							stance = "heli-run-up";
						}
						else stance = "heli-blocked";
					}
				}
				m_Transport.jumpProbe = stance;
			}
			return true;
		}
		if ( ( leg & AgPB_PATH_JUMP ) == 0 )
		{
			if ( CanStepOffTransport( *this, m_Ctx, pose, here, exit->origin, crouch, stepSize ) )
			{
				m_Transport.phase = TransportPhase::Disembarking;
				m_Transport.deadline = now + JumpTimeout;
				guide( exit->origin, 190.0f );
			}
			else if ( !atAnchor ) walkTo( pose.anchor, 100.0f );
			return true;
		}
		const Vector exitDelta = exit->origin - pose.anchor;
		const float distance = exitDelta.Length2D();
		if ( distance <= 0.01f ) return fail( "jump exit has no horizontal direction" );
		const Vector direction( exitDelta.x / distance, exitDelta.y / distance, 0 );
		if ( !m_Transport.ledgeChecked )
		{
			m_Transport.ledgeChecked = true;
			m_Transport.hasLedge = FindTransportLedge( m_Ctx, pose, direction, exit->origin,
				stepSize, m_Transport.ledge, transit );
			m_Transport.ledgeCarrierOrigin = pose.origin;
		}
		const bool onLedge = m_Transport.hasLedge && fabsf( here.z - m_Transport.ledge.z ) <= 4.0f;
		if ( transit && onLedge && CanStepOffTransport( *this, m_Ctx, pose, here, exit->origin, crouch, stepSize ) )
		{
			m_Transport.phase = TransportPhase::Disembarking;
			m_Transport.deadline = now + JumpTimeout;
			guide( exit->origin, 125.0f );
			return true;
		}
		const bool toLedge = m_Transport.hasLedge && !onLedge;
		const Vector target = toLedge ? m_Transport.ledge : exit->origin;
		Vector staging = pose.anchor - direction * MIN( ExitRunUp, distance );
		Vector limit = pose.anchor + direction * TakeoffAhead;
		float runSpeed = 250.0f;
		if ( toLedge )
		{
			staging = m_Transport.ledge - direction * ExitRunUp;
			staging.z = pose.anchor.z;
			// Both ends of the first run-up follow the rail. On a wide deck
			// the staging point can already be ahead of the boarding anchor.
			const float hullReach = AgPB_HULL_RADIUS * ( fabsf( direction.x ) + fabsf( direction.y ) );
			limit = m_Transport.ledge - direction * ( hullReach + TakeoffAhead );
			runSpeed = 125.0f;
		}
		else if ( onLedge )
		{
			staging = m_Transport.ledge - direction * 6.0f;
			limit = m_Transport.ledge + direction * 10.0f;
			// Give the same native stamina recovery to the second jump that a
			// standing player gets. Friction settles us on the confirmed ledge.
			if ( GetNetVarFloat( "m_flStamina" ) > 50.0f )
			{
				m_Transport.phase = TransportPhase::Ride;
				if ( !CloseTo( here, staging, 4.0f ) ) walkTo( staging, 75.0f );
				return true;
			}
		}
		if ( m_Transport.phase == TransportPhase::Ride )
		{
			if ( !CloseTo( here, staging, 5.0f ) )
			{
				walkTo( staging, 100.0f );
				return true;
			}
			m_Transport.phase = TransportPhase::RunUp;
			m_Transport.deadline = now + JumpTimeout;
		}
		if ( canJump && jumpLands( target, toLedge ? TransportLanding::Ledge : TransportLanding::Fixed ) )
		{
			beginJump( toLedge ? TransportPhase::ToLedge : TransportPhase::Disembarking, target );
			return true;
		}
		if ( now >= m_Transport.deadline || DotProduct( here - limit, direction ) >= 0.0f )
			m_Transport.phase = TransportPhase::Ride;
		else guide( target, runSpeed );
		return true;
	}

	if ( m_Transport.phase == TransportPhase::Ride || m_Transport.phase == TransportPhase::RunUp )
	{
		if ( grounded || ( here - pose.anchor ).Length2DSqr() > 144.0f * 144.0f ||
		     fabsf( here.z - pose.anchor.z ) > 64.0f )
			return fail( "lost carrier support" );
		if ( !m_Transport.leftGround )
		{
			m_Transport.leftGround = true;
			m_Transport.deadline = now + 0.75f;
		}
		if ( now >= m_Transport.deadline ) return fail( "lost carrier support" );
		m_Transport.phase = TransportPhase::Ride;
		Vector relativeVelocity = velocity;
		if ( helicopter )
		{
			Vector carrierVelocity;
			const Vector baseVelocity = GetNetVarVector( "m_vecBaseVelocity" );
			if ( ReadTransportVector( m_Ctx, pose.entity, "velocity", carrierVelocity ) )
			{
				if ( baseVelocity.IsValid() ) relativeVelocity += baseVelocity;
				relativeVelocity -= carrierVelocity;
			}
			m_Transport.jumpProbe = "heli-airborne";
		}
		guide( pose.anchor - Vector( relativeVelocity.x, relativeVelocity.y, 0 ) * 0.1f, 100.0f );
		return true;
	}
	if ( m_Transport.phase == TransportPhase::Boarding )
	{
		if ( !grounded ) m_Transport.leftGround = true;
		if ( now >= m_Transport.deadline ) return fail( "boarding timed out" );
		if ( m_Transport.leftGround && grounded ) return fail( "boarding jump missed the deck" );
		if ( !grounded )
		{
			// A hand-authored launch owns its horizontal flight velocity.
			if ( !m_JumpLaunch.issued && TransportAt( pose.anchor, node->origin ) )
				guide( pose.anchor - Vector( velocity.x, velocity.y, 0 ) * 0.1f, 250.0f );
			return true;
		}
		m_Transport.phase = TransportPhase::Approach;
	}
	if ( !TransportAt( pose.anchor, node->origin ) || !TransportStopped( m_Ctx, pose ) )
		return fail( "carrier has left the departure dock" );
	if ( now >= m_Transport.deadline ) return fail( "no clear boarding move from dock" );
	const int entryIndex = RouteNode( m_iRouteIndex - 1 );
	const AgPBPath *entry = waypoints.Get( entryIndex );
	unsigned int leg = 0;
	if ( entry == NULL || !waypoints.IsConnected( entryIndex, index, &leg ) )
		return fail( "no fixed boarding waypoint" );
	if ( !grounded ) return true;
	if ( ( leg & AgPB_PATH_JUMP ) == 0 )
	{
		walkTo( pose.anchor, 150.0f );
		return true;
	}
	if ( UpdateZEBoardingAvoidance( globals, cmd, entryIndex, index ) ) return true;
	const Vector boardDelta = pose.anchor - entry->origin;
	const Vector authored = waypoints.JumpVelocity( entryIndex, index );
	const auto reportHelicopterLaunch = [&]() {
		if ( helicopter )
			RouteReport( "helicopter boarding launch #%d -> #%d feet=(%.2f %.2f %.2f) anchor=(%.2f %.2f %.2f)",
				entryIndex, index, here.x, here.y, here.z, entry->origin.x, entry->origin.y, entry->origin.z );
	};
	AgPBJump::SetLeg( m_JumpLaunch, entryIndex, index );
	if ( authored != vec3_origin )
	{
		if ( !CloseTo( here, entry->origin, 4.0f ) )
		{
			walkTo( entry->origin, 75.0f );
			return true;
		}
		if ( !canJump ) return true;
		m_Transport.jumpSpeed = authored.Length2D();
		const char *failure = TransportJumpFailure( *this, m_Ctx, pose, here, pose.anchor, authored,
			TransportLanding::Deck, crouch, globals->interval_per_tick, m_Transport.jumpHitZ, authored.z );
		m_Transport.jumpProbe = failure != NULL ? failure : "clear";
		if ( failure != NULL ) return true;
		cmd.buttons |= IN_JUMP;
		PrepareRouteJump( globals, cmd, authored, boardDelta );
		if ( m_bPendingJumpLaunch )
		{
			reportHelicopterLaunch();
			m_Transport.phase = TransportPhase::Boarding;
			m_Transport.deadline = now + JumpTimeout;
		}
		return true;
	}
	const float distance = boardDelta.Length2D();
	if ( distance <= 0.01f ) return fail( "boarding jump has no horizontal direction" );
	const Vector direction( boardDelta.x / distance, boardDelta.y / distance, 0.0f );
	if ( DotProduct( here - entry->origin, direction ) >= 22.0f ) m_Transport.backingUp = true;
	if ( m_Transport.backingUp )
	{
		if ( !CloseTo( here, entry->origin, 5.0f ) )
		{
			walkTo( entry->origin, 110.0f );
			return true;
		}
		m_Transport.backingUp = false;
	}
	if ( canJump && jumpLands( pose.anchor, TransportLanding::Deck ) )
	{
		reportHelicopterLaunch();
		beginJump( TransportPhase::Boarding, pose.anchor );
	}
	else guide( pose.anchor, 250.0f );
	return true;
}
