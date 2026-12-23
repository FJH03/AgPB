#ifndef _INCLUDE_AGPB_ZE_ESCAPE_PLAN_H_
#define _INCLUDE_AGPB_ZE_ESCAPE_PLAN_H_

#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <utility>
#include <vector>

namespace AgPBZE
{
constexpr float Unreachable = std::numeric_limits<float>::infinity();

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
