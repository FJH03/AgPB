// Cooperative movement on ordinary ZE escape legs. No engine state here.
#ifndef _INCLUDE_AGPB_ZE_REAR_GUARD_H_
#define _INCLUDE_AGPB_ZE_REAR_GUARD_H_

#include <algorithm>
#include <vector>

namespace AgPBZE
{
struct Marcher
{
	int index, user, objective, goal;
	float x, y, z, remaining, forwardX, forwardY;
	bool available, wasGuard;
	bool pressure = false;
	bool rear = false;
	float gap = 0;
};

// The same local budget covers both leading the route and breaking a wall.
// Leave a viable opener even in a small or depleted group.
inline int FrontCount( int humans, bool pressure )
{
	if ( humans <= 0 ) return 0;
	const int lead = pressure ? humans / 4 : ( humans + 1 ) / 3;
	return lead > 0 ? lead : 1;
}

inline int RearGuardCount( int humans, bool pressure = false )
{
	return humans >= 3 ? humans - FrontCount( humans, pressure ) : 0;
}

inline bool SameApproach( const Marcher &a, const Marcher &b )
{
	const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
	return a.objective == b.objective && a.goal == b.goal && z >= -72 && z <= 72 &&
	       x * x + y * y <= 768 * 768 && b.remaining - a.remaining <= 896 &&
	       a.forwardX * b.forwardX + a.forwardY * b.forwardY >= -0.25f;
}

// Snapshot the entire team before any member moves. Distance follows the
// remaining authored route. Avoid swapping roles as neighbours pass each other.
inline void AssignRearGuard( std::vector<Marcher> &team )
{
	std::sort( team.begin(), team.end(), []( const Marcher &a, const Marcher &b ) {
		return a.remaining != b.remaining ? a.remaining < b.remaining : a.user < b.user;
	} );
	std::vector<bool> grouped( team.size(), false );
	std::vector<Marcher *> group;
	for ( size_t i = 0; i < team.size(); ++i )
	{
		if ( grouped[i] ) continue;
		group.clear();
		bool pressure = false;
		for ( size_t j = i; j < team.size(); ++j )
		{
			if ( grouped[j] || !SameApproach( team[i], team[j] ) ) continue;
			grouped[j] = true;
			team[j].rear = false;
			team[j].gap = 0;
			pressure = pressure || team[j].pressure;
			group.push_back( &team[j] );
		}
		int needed = RearGuardCount( int( group.size() ), pressure );
		if ( !needed ) continue;
		std::sort( group.begin(), group.end(), []( const Marcher *a, const Marcher *b ) {
			const float left = a->remaining + ( a->wasGuard ? 96.0f : 0.0f );
			const float right = b->remaining + ( b->wasGuard ? 96.0f : 0.0f );
			return left != right ? left > right : a->user > b->user;
		} );
		for ( Marcher *member : group )
		{
			if ( !member->available ) continue;
			member->rear = true;
			member->gap = member->remaining - team[i].remaining;
			if ( --needed == 0 ) break;
		}
	}
}

// FirstRouteLeg ends at the waiting station or at [station, carrier, exit].
// Only the walk to the station counts toward spacing and regrouping. A
// passenger or an incomplete approach has no ground on which to pause.
inline int GuardApproachCount( const int *route, int count, int carrier, bool waiting )
{
	if ( !route || count <= 0 ) return 0;
	if ( carrier < 0 || waiting ) return count;
	return count >= 3 && route[count - 2] == carrier ? count - 2 : 0;
}

// Keep a margin for the next sight scan, acceleration and a fast pursuer.
// Releasing a hold always returns control to the existing escape route.
inline bool RearThreatClose( float distance, float closingSpeed )
{
	return distance <= 544.0f + ( closingSpeed > 0 ? closingSpeed * 0.6f : 0.0f );
}

// A blocked route cannot keep retreating. Leave one operating position
// only while even a closing pursuer is outside this shorter safety margin.
inline bool BreakerThreatClose( float distance, float closingSpeed )
{
	return distance <= 384.0f + ( closingSpeed > 0 ? closingSpeed * 0.5f : 0.0f );
}

// A direct obstruction can keep one gun under pressure while two other
// nearby humans remain free. Never spend that slot inside a zombie landing.
inline bool CanSparePathShooter( int humans, int busy, int assigned, float distance,
                                bool landing, bool imminent )
{
	return !landing && !imminent && distance >= 0.0f && distance <= 144.0f &&
	       humans - busy >= 3 && assigned == 0;
}

// Keep the aim target independent of the direction used for retreat.
// A straight step into a pursuer's reach is unsafe even before melee range.
inline bool ApproachesPursuer( float dx, float dy, float x, float y )
{
	const float distance = x * x + y * y;
	const float step = dx * dx + dy * dy;
	const float dot = dx * x + dy * y;
	if ( distance > 384 * 384 || step < 1 || dot <= 0 ) return false;
	const float cross = dx * y - dy * x;
	return cross * cross < 192 * 192 * step && dot * dot > 0.04f * step * distance;
}

struct RearGuard
{
	bool assigned = false, holding = false, regroup = false;
	float gap = 0, holdUntil = 0, advanceUntil = 0, dangerUntil = 0, crowdUntil = 0;
	float breakerDangerUntil = 0;

	bool UnderPressure( float now ) const
	{
		return now < dangerUntil || now < crowdUntil;
	}

	void Release( float now )
	{
		if ( holding ) advanceUntil = now + 1.25f;
		holding = false;
	}

	bool Hold( float now, bool safeGround, bool watchingEnemy, int user )
	{
		if ( !assigned || !safeGround || !watchingEnemy || regroup || UnderPressure( now ) || gap >= 192.0f ||
		     ( holding && now >= holdUntil ) )
		{
			Release( now );
			return false;
		}
		if ( !holding && now >= advanceUntil && gap < 112.0f )
		{
			// Stagger departures without changing how far the team may split.
			holdUntil = now + 0.55f + float( user % 5 ) * 0.06f;
			holding = true;
		}
		return holding;
	}
};
}
#endif
