#ifndef _INCLUDE_AGPB_ZE_ESCAPE_PLAN_H_
#define _INCLUDE_AGPB_ZE_ESCAPE_PLAN_H_

#include "ze_rear_guard.h"
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <utility>
#include <vector>

namespace AgPBZE
{
constexpr float Unreachable = std::numeric_limits<float>::infinity();

// Local positions within one authored CAMP. Two files on each side
// leave the center of the approach available to the trigger runner.
constexpr int DoorSlots = 20;
struct DoorOffset { float lateral, depth; };
inline DoorOffset DoorStand( int slot, float radius )
{
	const float interval = radius * 0.34f;
	const int column = slot % 4;
	return { interval * ( column < 2 ? column - 2 : column - 1 ), interval * ( slot / 4 - 2 ) };
}

inline float DoorDelay( float stagger ) { return 0.4f + stagger; }

inline bool DoorReady( bool clear, float now, float &since, float stagger = 0 )
{
	if ( !clear ) since = -1;
	else if ( since < 0 ) since = now;
	return clear && now >= since + DoorDelay( stagger );
}

enum class ControlShot { Advance, Moving, Hold };

// Only call for a live, visible control with a verified passage dependency.
// A confirmed obstruction on a failed route can be cleared on the move.
inline ControlShot PlanControlShot( bool nearGate, bool losingSight, bool nearLanding,
                                    bool pursued, bool canWalk, bool blockedRoute = false )
{
	if ( blockedRoute && !nearGate && !losingSight && !pursued && canWalk ) return ControlShot::Moving;
	if ( !losingSight && ( !nearGate || pursued ) ) return ControlShot::Advance;
	if ( nearLanding || pursued ) return canWalk ? ControlShot::Moving : ControlShot::Advance;
	return ControlShot::Hold;
}

// Rank without tracing every teammate. Only the best two get a sight test.
struct ReliefCandidates
{
	int first = -1, second = -1;
	float best = Unreachable, next = Unreachable;

	void Consider( int id, float distanceSquared, float dz, float threatSquared )
	{
		if ( distanceSquared > 1024 * 1024 || dz < -128 || dz > 128 || threatSquared < 544 * 544 ) return;
		const float cost = distanceSquared - ( threatSquared < 1200 * 1200 ? threatSquared : 1200 * 1200 );
		if ( cost >= next ) return;
		if ( cost < best ) { second = first; next = best; first = id; best = cost; }
		else { second = id; next = cost; }
	}
};

// Keep defenders on watch. Small groups can still send one shooter.
inline int BreakerLimit( int humans, bool underPressure )
{
	return FrontCount( humans, underPressure );
}

inline int BreakerCount( int health, int humans, bool underPressure, bool firing = false )
{
	const int limit = BreakerLimit( humans, underPressure );
	// Use remaining health to admit new shooters. Don't interrupt a loaded
	// shooter on a linked control just because a teammate also did damage.
	if ( firing ) return limit;
	const int needed = health > 0 ? 1 + ( health - 1 ) / 200 : 1;
	return needed < limit ? needed : limit;
}

// At close range everyone can focus the immediate threat. Otherwise favour
// an uncovered zombie at a similar distance, without losing the only target.
inline float CoverTargetCost( float distanceSquared, int shooters )
{
	if ( distanceSquared <= 224.0f * 224.0f ) return distanceSquared;
	return distanceSquared * ( 1.0f + 0.25f * shooters );
}

// CS-EBOT 2333562, source/navigate.cpp RunAsyncAStar and include/clib.h.
// Copyright (c) 2003-2009 Yet Another POD-Bot Development Team. MITNC-1.0-only.
inline float RandomPathCostMultiplier( std::uint32_t &seed )
{
	// Unsigned arithmetic retains the reference LCG's 32-bit wraparound.
	seed = 214013u * seed + 2531011u;
	return ( ( seed >> 16u ) & 32767u ) * ( 1.1f - 0.9f ) * 0.0000305185f + 0.9f;
}

struct StageLink
{
	int from;
	float length;
};

using IncomingLinks = std::vector<std::vector<StageLink>>;

// A street can be used on both sides of a mandatory detour. Its static
// distance to evacuation does not tell us which visit this is.
template <typename StageOf>
int NextStageGoal( const std::vector<int> &stages, int completed, StageOf stageOf )
{
	int goal = -1;
	for ( int point : stages )
	{
		const int stage = stageOf( point );
		if ( stage > completed && ( goal < 0 || stage < stageOf( goal ) ) ) goal = point;
	}
	return goal;
}

// A path to an earlier objective cannot borrow the floor beyond an
// unconsumed teleport. Include the failed edge when testing a partial path.
template<class IsTransfer>
bool WalksBeforeTransfer( const int *path, int count, int next, IsTransfer transfer )
{
	for ( int i = 1; i < count; ++i )
		if ( transfer( path[i - 1], path[i] ) ) return false;
	return count == 0 || next < 0 || !transfer( path[count - 1], next );
}

// Landmark teleports retain the offset of the assigned stand. Height alone
// cannot distinguish several exits sharing the same floor.
constexpr float LandmarkRange = 512.0f;
inline bool AtLandmark( float offset2DSqr, float dz, float height )
{
	return offset2DSqr <= LandmarkRange * LandmarkRange && dz >= -height && dz <= height;
}

// Directed distance beyond the current leg, independent of temporary carrier poses.
inline std::vector<float> DistancesToTerminals( const IncomingLinks &incoming, const std::vector<int> &terminals )
{
	using Node = std::pair<float, int>;
	std::priority_queue<Node, std::vector<Node>, std::greater<Node>> frontier;
	std::vector<float> distance( incoming.size(), Unreachable );
	for ( int terminal : terminals )
	{
		distance[terminal] = 0.0f;
		frontier.emplace( 0.0f, terminal );
	}
	while ( !frontier.empty() )
	{
		const Node current = frontier.top();
		frontier.pop();
		if ( distance[current.second] != current.first ) continue;
		for ( const StageLink &link : incoming[current.second] )
		{
			const float candidate = current.first + link.length;
			if ( candidate >= distance[link.from] ) continue;
			distance[link.from] = candidate;
			frontier.emplace( candidate, link.from );
		}
	}
	return distance;
}

// One reverse search from all eligible goals replaces a full traversal per
// crossing. The goal's file order breaks ties, as in the original scan.
template <class Allowed>
int NearestObjective( const IncomingLinks &incoming, int start, const std::vector<int> &goals,
                      Allowed allowed )
{
	if ( start < 0 || start >= int( incoming.size() ) ) return -1;
	using Cost = std::pair<float, int>;
	using Visit = std::pair<Cost, int>;
	std::priority_queue<Visit, std::vector<Visit>, std::greater<Visit>> frontier;
	std::vector<Cost> best( incoming.size(), { Unreachable, -1 } );
	for ( int i = 0; i < int( goals.size() ); ++i )
	{
		const int goal = goals[i];
		if ( !allowed( goal ) ) continue;
		best[goal] = { 0.0f, i };
		frontier.emplace( best[goal], goal );
	}
	while ( !frontier.empty() )
	{
		const Visit current = frontier.top();
		frontier.pop();
		if ( current.first != best[current.second] ) continue;
		const int rank = current.first.second;
		if ( current.second == start ) return goals[rank];
		for ( const StageLink &link : incoming[current.second] )
		{
			const Cost step{ current.first.first + link.length, rank };
			if ( step >= best[link.from] ) continue;
			best[link.from] = step;
			frontier.emplace( step, link.from );
		}
	}
	return -1;
}

// Keep space bounded even when a map marks many crossings. The caller
// replaces the whole index, including these tables, on any graph edit.
struct RouteDistances
{
	IncomingLinks incoming;
	const std::vector<float> &Remaining( const std::vector<int> &terminals, int stage )
	{
		if ( onward.empty() || stage != current )
		{
			current = stage;
			onward = stage < 0 ? DistancesToTerminals( incoming, terminals ) :
				DistancesToTerminals( incoming, { stage } );
		}
		return onward;
	}

	float To( int point, int source )
	{
		for ( const auto &entry : recent )
			if ( entry.point == point ) return entry.distance[source];
		auto &entry = recent[next];
		next = ( next + 1 ) % capacity;
		entry.point = point;
		entry.distance = DistancesToTerminals( incoming, { point } );
		return entry.distance[source];
	}

private:
	struct Entry { int point = -1; std::vector<float> distance; };
	static constexpr int capacity = 16;
	Entry recent[capacity];
	int next = 0, current = -1;
	std::vector<float> onward;
};

inline bool Advances( float destination, float checkpoint )
{
	return destination < checkpoint;
}

struct CrossingRoute
{
	int goal = -1;
	int transport = -1;
	float approach = 0.0f;
	float remaining = 0.0f;

	bool PreferredTo( const CrossingRoute &other ) const
	{
		if ( goal < 0 ) return false;
		if ( other.goal < 0 ) return true;
		const float total = approach + remaining;
		const float otherTotal = other.approach + other.remaining;
		if ( total != otherTotal ) return total < otherTotal;
		if ( approach != other.approach ) return approach < other.approach;
		if ( ( transport >= 0 ) != ( other.transport >= 0 ) ) return transport >= 0;
		if ( goal != other.goal ) return goal < other.goal;
		return transport < other.transport;
	}
};

struct RoutePrefix
{
	int count = 0;
	int transport = -1;
	bool crossing = false;
};

template <typename IsCarrier, typename NeedsCrossing>
RoutePrefix FirstRouteLeg( const int *path, int count, IsCarrier isCarrier, NeedsCrossing needsCrossing )
{
	RoutePrefix leg;
	for ( int i = 0; i < count; ++i )
	{
		const int waypoint = path[i];
		leg.count = i + 1;
		leg.crossing = needsCrossing( waypoint );
		// The active route owns one carrier through its authored exit.
		if ( leg.crossing || leg.transport >= 0 ) break;
		if ( isCarrier( waypoint ) ) leg.transport = waypoint;
	}
	return leg;
}

inline bool CanChangeDeparture( int transportIndex, int routeIndex, bool committed )
{
	return transportIndex >= 0 && transportIndex >= routeIndex && !committed;
}

// CS-EBOT 2333562, source/navigate.cpp GetPlayerPriority / CheckStuck.
// Copyright (c) 2003-2009 Yet Another POD-Bot Development Team. MITNC-1.0-only.
inline bool YieldsToPlayer( int botSlot, int otherSlot, bool otherBot )
{
	return !otherBot || botSlot > otherSlot;
}

inline bool ApproachingPlayer( float distance, float movedDistance, float nextDistance, float futureDistance )
{
	return movedDistance < 64.0f * 64.0f || futureDistance < 56.0f * 56.0f ||
		( distance < 72.0f * 72.0f && nextDistance < distance );
}

}

#endif
