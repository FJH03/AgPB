// Deterministic regression for the ZE crossing task's route decisions.
#include "../src/ze_escape_plan.h"
#include "../src/game_mode.h"
#include <cstdio>
#include <cstdlib>

static void Require( bool okay, const char *reason )
{
	if ( okay ) return;
	std::fprintf( stderr, "FAIL: %s\n", reason );
	std::exit( 1 );
}

int main()
{
	using namespace AgPBZE;
	const CrossingRoute unset;
	const CrossingRoute westBoat = { 26, 252, 170.0f };
	const CrossingRoute eastBoat = { 28, 253, 90.0f };
	const CrossingRoute byWater = { 26, -1, 4200.0f };
	const CrossingRoute alreadyAtShore = { 26, -1, 0.0f };
	Require( eastBoat.PreferredTo( westBoat ) && !westBoat.PreferredTo( eastBoat ),
		"choose the reachable boat with the shorter approach" );
	Require( westBoat.PreferredTo( byWater ) && byWater.PreferredTo( unset ),
		"take a reachable boat or select the authored water route after both sail" );
	Require( alreadyAtShore.PreferredTo( eastBoat ) && !unset.PreferredTo( byWater ),
		"a player at the authored shore need not return to a still-available boat" );
	Require( CanChangeDeparture( 3, 1, false ) && CanChangeDeparture( 3, 3, false ),
		"a missed departure can invalidate an approaching or boarding route" );
	Require( !CanChangeDeparture( 3, 3, true ) && !CanChangeDeparture( 3, 4, false ) &&
		!CanChangeDeparture( -1, 1, false ),
		"a missed departure leaves committed, disembarked, or static fallback paths intact" );
	const auto isCarrier = []( int waypoint ) { return waypoint == 201 || waypoint == 244; };
	const auto noCrossing = []( int ) { return false; };
	const auto needsCheckpoint = []( int waypoint ) { return waypoint == 237; };
	const int evacuation[] = { 14, 201, 203, 237, 243, 244, 245, 248 };
	const RoutePrefix firstRide = FirstRouteLeg( evacuation, 8, isCarrier, needsCheckpoint );
	Require( firstRide.count == 3 && evacuation[firstRide.count - 1] == 203 &&
		firstRide.transport == 201 && !firstRide.crossing, "one active route ends at the first carrier exit" );
	const RoutePrefix checkpoint = FirstRouteLeg( evacuation + 2, 6, isCarrier, needsCheckpoint );
	Require( checkpoint.count == 2 && checkpoint.transport == -1 && checkpoint.crossing,
		"an unvisited crossing ends the route before a later carrier" );
	const RoutePrefix entryCheckpoint = FirstRouteLeg( evacuation + 3, 5, isCarrier, needsCheckpoint );
	Require( entryCheckpoint.count == 1 && entryCheckpoint.transport == -1 && entryCheckpoint.crossing,
		"a crossing at the physical entry still owns terminal arrival" );
	const RoutePrefix afterCheckpoint = FirstRouteLeg( evacuation + 3, 5, isCarrier, noCrossing );
	Require( afterCheckpoint.count == 4 && afterCheckpoint.transport == 244 && !afterCheckpoint.crossing,
		"a visited crossing allows continuation through the next carrier" );
	const auto needsExit = []( int waypoint ) { return waypoint == 203; };
	const RoutePrefix exitCheckpoint = FirstRouteLeg( evacuation, 8, isCarrier, needsExit );
	Require( exitCheckpoint.count == 3 && exitCheckpoint.transport == 201 && exitCheckpoint.crossing,
		"a carrier exit can simultaneously finish a required crossing" );
	const int fixed[] = { 203, 237, 248 };
	const RoutePrefix fixedRoute = FirstRouteLeg( fixed, 3, isCarrier, noCrossing );
	Require( fixedRoute.count == 3 && fixedRoute.transport == -1 && !fixedRoute.crossing,
		"a route without a carrier or required crossing reaches its fixed goal" );
	const RoutePrefix exactExit = FirstRouteLeg( evacuation, 3, isCarrier, noCrossing );
	Require( exactExit.count == 3 && exactExit.transport == 201 && !exactExit.crossing,
		"a path ending at its first carrier exit is kept in full" );
	const RoutePrefix emptyRoute = FirstRouteLeg( nullptr, 0, isCarrier, needsCheckpoint );
	Require( emptyRoute.count == 0 && emptyRoute.transport == -1 && !emptyRoute.crossing,
		"an empty path has no active leg" );
	Require( YieldsToPlayer( 2, 20, false ) && YieldsToPlayer( 3, 2, true ) &&
		!YieldsToPlayer( 2, 3, true ), "EBot yields to real players and to the lower numbered bot" );
	Require( ApproachingPlayer( 0.0f, 100.0f, 0.0f, 100.0f ) &&
		ApproachingPlayer( 70.0f * 70.0f, 70.0f * 70.0f, 69.0f * 69.0f, 70.0f * 70.0f ) &&
		!ApproachingPlayer( 80.0f * 80.0f, 80.0f * 80.0f, 80.0f * 80.0f, 80.0f * 80.0f ),
		"EBot anticipates an overlapping or closing teammate and leaves separated movement alone" );
	IncomingLinks incoming( 9 );
	incoming[1].push_back( { 0, 15.0f } ); // First boarding point.
	incoming[2].push_back( { 1, 90.0f } ); // First carrier arrival.
	incoming[2].push_back( { 0, 250.0f } ); // Swim fallback.
	incoming[3].push_back( { 2, 35.0f } ); // Next embarkation after the checkpoint.
	incoming[4].push_back( { 3, 80.0f } ); // Second carrier arrival.
	incoming[5].push_back( { 4, 20.0f } ); // Authored map terminal.
	incoming[8].push_back( { 5, 1.0f } ); // No route back from this dead end.
	const auto distance = DistancesToTerminals( incoming, { 5 } );
	Require( distance[0] == 240.0f && distance[2] == 135.0f && distance[3] == 100.0f && distance[5] == 0.0f,
		"only the authored final terminal seeds directed distance across multiple crossings" );
	Require( Advances( distance[3], distance[2] ) && Advances( distance[4], distance[3] ) &&
		!Advances( distance[2], distance[2] ) && !Advances( distance[0], distance[2] ) &&
		!Advances( distance[8], distance[2] ), "choose stages that advance beyond the current checkpoint" );
	Require( DistancesToTerminals( incoming, {} )[2] == Unreachable,
		"a map without an authored terminal does not classify a first landing as escape" );
	const CrossingRoute directToFinal = { 5, -1, 100.0f, 0.0f };
	const CrossingRoute nearbyDeadEnd = { 7, -1, 2.0f, Unreachable };
	const CrossingRoute viableRide = { 4, 3, 15.0f, 20.0f };
	Require( directToFinal.PreferredTo( nearbyDeadEnd ) && viableRide.PreferredTo( directToFinal ),
		"compare the approach and remaining distance while respecting every branch's directed continuation" );
	std::uint32_t firstSeed = 42, repeatSeed = 42, secondSeed = 43;
	const float firstWest = RandomPathCostMultiplier( firstSeed ) * 100.0f;
	const float firstEast = RandomPathCostMultiplier( firstSeed ) * 96.0f;
	const float secondWest = RandomPathCostMultiplier( secondSeed ) * 100.0f;
	const float secondEast = RandomPathCostMultiplier( secondSeed ) * 96.0f;
	Require( firstWest == RandomPathCostMultiplier( repeatSeed ) * 100.0f &&
		firstEast == RandomPathCostMultiplier( repeatSeed ) * 96.0f && firstSeed == repeatSeed,
		"the same EBot seed repeats a route search without using the global random stream" );
	const CrossingRoute firstWestRoute = { 26, 252, firstWest, 15.0f };
	const CrossingRoute firstEastRoute = { 28, 253, firstEast, 15.0f };
	const CrossingRoute secondWestRoute = { 26, 252, secondWest, 15.0f };
	const CrossingRoute secondEastRoute = { 28, 253, secondEast, 15.0f };
	Require( firstEastRoute.PreferredTo( firstWestRoute ) && secondWestRoute.PreferredTo( secondEastRoute ),
		"the accumulated EBot costs can change the choice between nearby feasible approaches" );
	for ( int edge = 0; edge < 1000; ++edge )
	{
		const float multiplier = RandomPathCostMultiplier( firstSeed );
		Require( multiplier >= 0.9f && multiplier <= 1.1f, "each EBot multiplier stays within the default bounds" );
	}
	const AgPBGameMode infectionModes[] = { AgPB_MODE_ZM, AgPB_MODE_ZE };
	for ( AgPBGameMode mode : infectionModes )
	{
		Require( AgPB_WaypointTeam( mode, AgPB_TEAM_T, AgPBZRRole::Human ) == AgPB_TEAM_CT &&
			AgPB_WaypointTeam( mode, AgPB_TEAM_CT, AgPBZRRole::Zombie ) == AgPB_TEAM_T,
			"infected profiles select faction-restricted waypoints from the ZR role" );
		Require( AgPB_WaypointTeam( mode, AgPB_TEAM_CT, AgPBZRRole::Unknown ) == AgPB_TEAM_SPECTATOR &&
			AgPB_WaypointTeam( mode, AgPB_TEAM_T, AgPBZRRole::Unknown ) == AgPB_TEAM_SPECTATOR,
			"a missing role cannot grant access to faction-restricted waypoints" );
		Require( !AgPB_TeamChangeResetsTasks( mode, AgPB_TEAM_T, AgPB_TEAM_CT ) &&
			!AgPB_TeamChangeResetsTasks( mode, AgPB_TEAM_CT, AgPB_TEAM_T ),
			"active engine team changes leave infection lifecycle to ZR" );
		Require( AgPB_TeamChangeResetsTasks( mode, AgPB_TEAM_T, AgPB_TEAM_SPECTATOR ) &&
			AgPB_TeamChangeResetsTasks( mode, 0, AgPB_TEAM_CT ),
			"leaving or joining active teams still resets tasks" );
	}
	Require( AgPB_TeamChangeResetsTasks( AgPB_MODE_NORMAL, AgPB_TEAM_CT, AgPB_TEAM_T ) &&
		AgPB_WaypointTeam( AgPB_MODE_NORMAL, AgPB_TEAM_T, AgPBZRRole::Human ) == AgPB_TEAM_T,
		"normal mode still uses native teams for tasks and waypoints" );
	std::puts( "ZE crossing task policies passed" );
}
