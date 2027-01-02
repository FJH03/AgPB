// ZE simultaneous one-use switches. AgPB MITNC-1.0-only.
// A route is a reservation. Only a real button output acknowledges a press.
#include <cmath>
#include <const.h>
#include <mathlib/mathlib.h>
#include <engine/ICollideable.h>
#include <in_buttons.h>
#include "bot.h"
#include "obstacle.h"
#include "waypoint.h"

namespace
{
int ButtonStand( const CAgPBWaypoints &wp, int team, const Vector &center )
{
	int best = -1;
	float distance = 72.0f * 72.0f;
	for ( int i = 0; i < wp.Count(); ++i )
	{
		const AgPBPath *stand = wp.Get( i );
		if ( !( stand->flags & AgPB_WP_USEBUTTON ) || stand->mesh || !wp.IsPassable( i, team ) ) continue;
		const float cost = ( stand->origin - center ).LengthSqr();
		if ( cost < distance ) { distance = cost; best = i; }
	}
	return best;
}
}

bool CAgPB::UpdateZEButtons( CGlobalVars *globals, CBotCmd &cmd, edict_t *visible, bool scan )
{
	const auto &io = AgPB_RouteIO();
	if ( io.buttonGroups.empty() ) return false;
	const float now = globals->curtime;
	ZEButtonJob &job = m_ZE.switches;
	const Vector here = m_pInfo->GetAbsOrigin();
	CAgPBWaypoints &wp = BotWaypoints();
	if ( !NetVar_HandleIsValid( job.button ) )
	{
		const AgPBPath *camp = wp.Get( m_ZE.escapeCheckpoint );
		if ( ( !scan && job.nextScan > 0 ) || now < job.nextScan || !camp || !camp->mesh || !( camp->flags & AgPB_WP_CAMP ) ||
		     m_ZE.escapeWaitExit >= 0 || NetVar_HandleIsValid( m_ZE.guardWait.sweep ) ||
		     m_ZE.gateApproach || m_ZE.control.detour ) return false;
		job.nextScan = now + 1.0f;
		const int team = WaypointTeam();
		for ( const auto &group : io.buttonGroups )
		{
			edict_t *fail = AgPB_MapInstance( m_Ctx, group.failure );
			if ( !fail || !fail->GetCollideable() || ( fail->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) ||
			     AgPB_MapInstance( m_Ctx, group.witness ) ) continue;
			CAgPBManager &bots = AgPB_Bots();
			int point = -1;
			uintp handle = (uintp)INVALID_EHANDLE_INDEX;
			const bool leaving = ( here - camp->origin ).Length2DSqr() < 640.0f * 640.0f;
			float best = -FLT_MAX;
			for ( int source : group.buttons )
			{
				edict_t *button = AgPB_MapInstance( m_Ctx, source );
				if ( !button || !button->GetCollideable() ) continue;
				const uintp key = AgPB_RefEHandle( button );
				if ( AgPB_ButtonPressed( key ) || ( job.blocked == key && job.blockedUntil > now ) ) continue;
				const Vector pos = button->GetCollideable()->GetCollisionOrigin();
				bool taken = false;
				float spacing = FLT_MAX;
				for ( int i = 0; i < bots.Count(); ++i )
				{
					const CAgPB *peer = bots.Get( i );
					if ( peer == this || !peer->IsAlive() || peer->m_ZE.role != AgPBZRRole::Human ) continue;
					// A closer teammate may have just pressed the adjacent switch.
					// Keep that area assigned to them even between two tasks.
					if ( !leaving && peer->m_ZE.switches.failure == AgPB_RefEHandle( fail ) &&
					     peer->m_pInfo && !NetVar_HandleIsValid( peer->m_ZE.guardWait.sweep ) )
						spacing = MIN( spacing, ( peer->m_pInfo->GetAbsOrigin() - pos ).Length2DSqr() );
					const AgPBTask *task = peer->m_Tasks.Find( AgPBTaskId::ActivateButton );
					if ( !task ) continue;
					if ( task->entityHandle == key ) { taken = true; break; }
					const AgPBPath *stand = wp.Get( task->waypoint );
					if ( stand ) spacing = MIN( spacing, ( stand->origin - pos ).Length2DSqr() );
				}
				if ( taken ) continue;
				// Split up at the rally point. Once on site take adjacent buttons;
				// do not run back across the map to duplicate a nearby crew.
				const float distance = ( pos - here ).Length2D();
				if ( !leaving && distance > 1500 && spacing < 0.56f * distance * distance ) continue;
				const float score = !leaving ? -distance : spacing == FLT_MAX ? ( pos - camp->origin ).Length2D() :
					std::sqrt( spacing ) + distance * 0.08f;
				if ( score <= best ) continue;
				const int candidate = ButtonStand( wp, team, pos );
				if ( candidate < 0 ) continue;
				best = score;
				point = candidate;
				handle = key;
			}
			if ( point < 0 ) continue;
			CUtlVector<int> path;
			char error[160];
			if ( !FindRouteCandidate( point, path, error, sizeof( error ), -1, AgPB_NoTransport, -1, NULL, true ) ||
			     !AdoptZERoute( point, path, now, false, AgPB_NoTransport, handle, AgPBTaskId::ActivateButton ) )
			{
				job.blocked = handle;
				job.blockedUntil = now + 4;
				continue;
			}
			job.button = handle;
			job.failure = AgPB_RefEHandle( fail );
			job.started = job.tryAt = 0;
			RouteReport( "ze switch claimed: stand=%d ent=%d", point, NetVar_HandleEntry( handle ) );
			break;
		}
		if ( !NetVar_HandleIsValid( job.button ) ) return false;
	}

	const auto finish = [&]( const char *reason, bool retry ) {
		RouteReport( "ze switch released: stand=%d ent=%d reason=%s", m_ZE.goal, NetVar_HandleEntry( job.button ), reason );
		if ( retry ) { job.blocked = job.button; job.blockedUntil = now + 3.0f; }
		ReleaseZEGoal( now );
		// Select a follow-up before the next escape scan can send us
		// through a one-way portal. A failed job still observes backoff.
		job.nextScan = retry ? now : 0;
		m_ZE.planAt = now;
	};
	const auto &task = m_Tasks.Current();
	edict_t *fail = HandleToEdict( job.failure ), *button = HandleToEdict( job.button );
	if ( task.id != AgPBTaskId::ActivateButton || task.token != m_ZE.task || task.entityHandle != job.button ||
	     !button || !button->GetCollideable() || !fail || !fail->GetCollideable() ||
	     ( fail->GetCollideable()->GetSolidFlags() & FSOLID_TRIGGER ) || AgPB_ButtonPressed( job.button ) )
	{
		finish( AgPB_ButtonPressed( job.button ) ? "pressed" : "cancelled", false );
		return true;
	}
	const AgPBPath *stand = wp.Get( task.waypoint );
	const Vector target = button->GetCollideable()->GetCollisionOrigin();
	const Vector offset = target - here;
	if ( !stand || ( here - stand->origin ).LengthSqr() > 12 * 12 || offset.Length2D() > 62 )
	{
		if ( !HasRoute() ) { finish( "route-lost", true ); return true; }
		UpdateRoute( globals, cmd, scan );
		if ( !m_uBreakTaskToken && !( cmd.buttons & ( IN_JUMP | IN_USE ) ) )
			UpdateZECombatOverlay( globals, cmd, visible );
		return true;
	}
	if ( !job.started ) job.started = now;
	if ( now - job.started > 2.0f ) { finish( "no-output", true ); return true; }
	const Vector eye = here + GetNetVarVector( "m_vecViewOffset" );
	VectorAngles( target - eye, cmd.viewangles );
	cmd.viewangles.x = clamp( AngleNormalize( cmd.viewangles.x ), -89.0f, 89.0f );
	cmd.buttons |= IN_DUCK;
	if ( now >= job.tryAt && ( eye - target ).LengthSqr() <= 80 * 80 &&
	     AgPB_UseAimClear( m_Ctx, m_pEdict, button, eye, target ) )
	{
		cmd.buttons |= IN_USE;
		job.tryAt = now + 0.2f;
	}
	return true;
}
