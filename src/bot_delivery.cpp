// ZE carried objectives. AgPB MITNC-1.0-only.
// The map owns item attachment, trigger outputs and success. The task
// owns only an authored route and the carrier's ordinary player inputs.
#include <cmath>
#include <const.h>
#include <mathlib/mathlib.h>
#include <engine/ICollideable.h>
#include <in_buttons.h>
#include "bot.h"
#include "obstacle.h"
#include "movement_control.h"
#include "waypoint.h"

namespace
{
bool WeaponHolder( edict_t *weapon, uintp &owner )
{
	if ( !weapon ) return false;
	const BotNetVar *field = AgPB_FindEntityNetVar( weapon, "m_hOwner" );
	void *base = AgPB_EntityBase( weapon );
	if ( !field || field->type != DPT_Int || !base ) return false;
	owner = NetVar_GetHandle( base, *field );
	return true;
}

Vector EntityPoint( const AgPBIO::Entity &entity )
{
	return Vector( entity.origin.x, entity.origin.y, entity.origin.z );
}

// Only use an existing point on the same floor. Prefer the authored
// interaction point; a dropped item may instead be near an ordinary walk.
int DeliveryStand( const CAgPBWaypoints &wp, const Vector &location, bool handoff, int team )
{
	int best = -1;
	float score = 260.0f * 260.0f;
	for ( int i = 0; i < wp.Count(); ++i )
	{
		const AgPBPath &node = *wp.Get( i );
		if ( node.flags & ~( AgPB_WP_CROSSING | AgPB_WP_CAMP ) || !wp.IsPassable( i, team ) ) continue;
		if ( handoff && !( node.flags & AgPB_WP_CROSSING ) ) continue;
		const Vector delta = location - node.origin;
		if ( std::abs( delta.z ) > AgPB_HullStandHeight() || delta.Length2D() > ( handoff ? 80.0f : 240.0f ) ) continue;
		const float cost = delta.Length2DSqr() + ( node.flags & AgPB_WP_CROSSING ? 0 : 256 );
		if ( cost < score ) { best = i; score = cost; }
	}
	return best;
}
}

bool CAgPB::UpdateZEDelivery( CGlobalVars *globals, CBotCmd &cmd, edict_t *visible, bool scan )
{
	const float now = globals->curtime;
	ZEDelivery &job = m_ZE.delivery;
	const auto &io = AgPB_RouteIO();
	if ( io.deliveries.empty() || !m_Ctx.pHelpers || now < job.retryAt ) return false;
	const bool assigned = NetVar_HandleIsValid( job.item );
	const Vector here = m_pInfo->GetAbsOrigin();
	const uintp self = AgPB_RefEHandle( m_pEdict );
	CAgPBWaypoints &wp = BotWaypoints();
	const auto route = [&]( int point, uintp item ) {
		CUtlVector<int> path;
		char reason[128];
		if ( point < 0 || !FindRouteCandidate( point, path, reason, sizeof( reason ), -1,
		     AgPB_NoTransport, -1, NULL, true ) ) return false;
		for ( int i = 1; i < path.Count(); ++i )
		{
			unsigned int flags = 0;
			if ( !wp.IsConnected( path[i-1], path[i], &flags ) || flags ||
			     std::abs( wp.Get( path[i] )->origin.z - wp.Get( path[i-1] )->origin.z ) > AgPB_HullStandHeight() )
				return false;
		}
		return AdoptZERoute( point, path, now, false, AgPB_NoTransport, item );
	};
	if ( !assigned )
	{
		if ( !scan || !m_ZE.escaping || !HasRoute() || m_ZE.gateApproach || m_ZE.control.detour ||
		     m_ZE.goal != m_ZE.escapeObjective || m_Tasks.Current().token != m_ZE.task ) return false;
		const AgPBPath *camp = wp.Get( m_ZE.goal ), *previous = wp.Get( m_ZE.escapeCheckpoint );
		if ( !camp || !previous || !camp->mesh || !( camp->flags & AgPB_WP_CAMP ) ||
		     !( camp->flags & AgPB_WP_CROSSING ) ) return false;
		job.retryAt = now + 0.5f;
		for ( const auto &link : io.deliveries )
		{
			const Vector spawn = EntityPoint( io.entities[link.weapon] );
			const Vector target = EntityPoint( io.entities[link.zone] );
			if ( ( spawn - previous->origin ).LengthSqr() > 512.0f * 512.0f ||
			     ( target - camp->origin ).LengthSqr() > 1024.0f * 1024.0f ) continue;
			edict_t *zone = AgPB_MapInstance( m_Ctx, link.zone );
			edict_t *failure = AgPB_MapInstance( m_Ctx, link.failure );
			if ( !zone || !failure || !zone->GetCollideable() || !failure->GetCollideable() ||
			     !( zone->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) ||
			     ( failure->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) ) continue;
			edict_t *item = AgPB_MapInstance( m_Ctx, link.weapon );
			uintp owner;
			if ( !WeaponHolder( item, owner ) || !item->GetCollideable() ||
			     !AgPBWeaponSelect::Pistol( ClassifyWeapon( item ) ) ) continue;
			if ( NetVar_HandleIsValid( owner ) && owner != self ) continue;
			const uintp key = AgPB_RefEHandle( item );
			bool reserved = false;
			CAgPBManager &bots = AgPB_Bots();
			for ( int i = 0; i < bots.Count() && owner != self; ++i )
			{
				const CAgPB *peer = bots.Get( i );
				if ( peer == this || !peer->IsAlive() || peer->m_ZE.role != AgPBZRRole::Human ) continue;
				const AgPBTask *task = peer->m_Tasks.Find( AgPBTaskId::DeliverItem );
				if ( task && task->entityHandle == key ) { reserved = true; break; }
			}
			if ( reserved ) continue;
			const int handoff = DeliveryStand( wp, target, true, WaypointTeam() );
			const Vector ground = item->GetCollideable()->GetCollisionOrigin();
			const int pickup = owner == self ? handoff : DeliveryStand( wp, ground, false, WaypointTeam() );
			if ( handoff < 0 || !route( pickup, key ) ) continue;
			job = ZEDelivery();
			job.item = key;
			job.zone = AgPB_RefEHandle( zone );
			job.failure = AgPB_RefEHandle( failure );
			job.destination = handoff;
			job.carrying = owner == self;
			job.deadline = now + 24.0f;
			RouteReport( "ze delivery claimed: item=%d stand=%d handoff=%d", NetVar_HandleEntry( key ), pickup, handoff );
			break;
		}
		if ( !NetVar_HandleIsValid( job.item ) ) return false;
	}
	const auto finish = [&]( const char *reason ) {
		RouteReport( "ze delivery released: item=%d reason=%s", NetVar_HandleEntry( job.item ), reason );
		ReleaseZEGoal( now );
		m_ZE.delivery.retryAt = now + 2.0f;
		m_ZE.planAt = now;
		return false;
	};
	const AgPBTask &task = m_Tasks.Current();
	if ( task.token != m_ZE.task || task.id != AgPBTaskId::DeliverItem || task.entityHandle != job.item )
		return finish( "superseded" );
	edict_t *zone = HandleToEdict( job.zone ), *failure = HandleToEdict( job.failure );
	// Reaching the stand, selecting or dropping a weapon proves nothing.
	// The zone consumes itself and cancels the failure trigger on receipt.
	if ( !zone || !failure )
	{
		// A trigger_once retires before its queued Kill output runs.
		// Stop issuing inputs while the other handle catches up.
		if ( !zone && !failure ) return finish( "map-received" );
		if ( job.removedAt < 0 ) job.removedAt = now;
		if ( now - job.removedAt >= 0.25f ) return finish( "trigger-removed" );
		return true;
	}
	if ( !failure->GetCollideable() || ( failure->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) )
		return finish( "expired" );
	edict_t *item = HandleToEdict( job.item );
	uintp owner;
	if ( !WeaponHolder( item, owner ) || !item->GetCollideable() ) return finish( "item-lost" );
	if ( NetVar_HandleIsValid( owner ) && owner != self ) return finish( "other-holder" );
	if ( now >= job.deadline ) return finish( "timeout" );
	if ( job.carrying && owner != self )
	{
		if ( job.dropAt <= 0 || now - job.dropAt >= 1.0f ) return finish( "dropped" );
		UpdateZECombatOverlay( globals, cmd, visible );
		return true;
	}
	if ( !job.carrying && owner == self )
	{
		if ( !route( job.destination, job.item ) ) return finish( "handoff-unreachable" );
		job.carrying = true;
		job.deadline = now + 30.0f;
		job.selectAt = job.dropAt = 0;
		RouteReport( "ze delivery carrying: item=%d destination=%d", NetVar_HandleEntry( job.item ), job.destination );
	}
	if ( HasRoute() )
	{
		UpdateRoute( globals, cmd, scan );
		if ( m_uBreakTaskToken == 0 && !( cmd.buttons & ( IN_JUMP | IN_USE ) ) )
			UpdateZECombatOverlay( globals, cmd, visible );
		return true;
	}
	if ( !m_bRouteArrived ) return finish( "route-lost" );
	if ( !zone->GetCollideable() ) return finish( "zone-lost" );
	const Vector target = ( job.carrying ? zone : item )->GetCollideable()->GetCollisionOrigin();
	Vector delta = target - here;
	if ( !delta.IsValid() || delta.Length2D() > ( job.carrying ? 96.0f : 256.0f ) ||
	     std::abs( delta.z ) > AgPB_HullStandHeight() )
		return finish( "moved" );

	uintp selected = job.item;
	if ( !job.carrying )
	{
		selected = (uintp)INVALID_EHANDLE_INDEX;
		const BotNetVar *field = FindNetVar( "m_hMyWeapons" );
		if ( !NetVar_IsHandleArray( field ) || !NetVarBase() ) return finish( "inventory-unavailable" );
		for ( int i = 0; i < field->elements; ++i )
		{
			const uintp handle = NetVar_GetArrayHandle( NetVarBase(), *field, i );
			edict_t *weapon = HandleToEdict( handle );
			uintp holder;
			if ( WeaponHolder( weapon, holder ) && holder == self &&
			     AgPBWeaponSelect::Pistol( ClassifyWeapon( weapon ) ) ) { selected = handle; break; }
		}
		if ( !NetVar_HandleIsValid( selected ) || delta.Length2D() > 60 )
		{
			// Passive touch pickup requires a vacant pistol slot.
			delta.z = 0;
			if ( delta.Length2D() > 5 )
			{
				const float step = GetNetVarFloat( "m_flStepSize", 18.0f );
				if ( scan && !AgPB_CanTraverseWaitingGround( m_Ctx, m_pEdict, here, here + delta, false, step ) )
					return finish( "pickup-obstructed" );
				MoveToZEStand( globals, cmd, here + delta, false, step );
			}
			UpdateZECombatOverlay( globals, cmd, visible );
			return true;
		}
	}
	// Face away to discard the ordinary sidearm, towards the receiver
	// to hand over the item. Never drop just because selection was requested.
	uintp active;
	if ( !GetNetVarHandleValue( "m_hActiveWeapon", &active ) ) return true;
	if ( active != selected )
	{
		if ( now >= job.selectAt )
		{
			cmd.weaponselect = NetVar_HandleEntry( selected );
			job.selectAt = now + 0.2f;
		}
		return true;
	}
	QAngle facing;
	delta.z = 0;
	VectorAngles( job.carrying ? delta : -delta, facing );
	const float pitch = job.carrying ? 12.0f : 0.0f;
	const float oldYaw = GetNetVarFloat( "m_angEyeAngles[1]" );
	const float oldPitch = GetNetVarFloat( "m_angEyeAngles[0]" );
	const auto view = AgPBMovement::ApproachView( oldPitch, oldYaw, pitch, facing.y, globals->interval_per_tick );
	cmd.viewangles.Init( view.pitch, view.yaw, 0 );
	if ( std::abs( AngleDiff( oldYaw, facing.y ) ) > 5 || std::abs( oldPitch - pitch ) > 5 ||
	     now < job.selectAt || ( job.dropAt > 0 && now - job.dropAt < 0.75f ) ) return true;
	uintp held, live;
	if ( !WeaponHolder( HandleToEdict( active ), held ) || held != self ||
	     !WeaponHolder( item, live ) || ( job.carrying ? live != self : NetVar_HandleIsValid( live ) ) )
		return true;
	job.dropAt = now;
	m_Ctx.pHelpers->ClientCommand( m_pEdict, "drop" );
	return true;
}
