// Deterministic regression for the ZE crossing task's route decisions.
#include "../src/ze_escape_plan.h"
#include "../src/ze_rear_guard.h"
#include "../src/game_mode.h"
#include <cstdio>
#include <cstdlib>

static void Require( bool okay, const char *reason )
{
	if ( okay ) return;
	std::fprintf( stderr, "FAIL: %s\n", reason );
	std::exit( 1 );
}

static void TestControlShot()
{
	using namespace AgPBZE;
	Require( PlanControlShot( false, false, false, false, true ) == ControlShot::Advance,
		"seeing a distant control does not stop the team" );
	Require( PlanControlShot( false, true, false, false, true ) == ControlShot::Hold,
		"stop at the last safe shot before a blind corner" );
	Require( PlanControlShot( true, false, false, false, true ) == ControlShot::Hold,
		"shoot the switch from the closed gate" );
	Require( PlanControlShot( false, true, true, false, true ) == ControlShot::Moving,
		"leave a teleport landing while taking the last shot" );
	Require( PlanControlShot( true, true, true, false, false ) == ControlShot::Advance,
		"do not adopt a stationary firing task inside a landing" );
	Require( PlanControlShot( true, false, false, true, true ) == ControlShot::Advance,
		"defend against a pursuer while the shot remains available" );
	Require( PlanControlShot( true, true, false, true, true ) == ControlShot::Moving,
		"last shooter moves until relief is actually available" );
	Require( PlanControlShot( false, false, true, false, true, true ) == ControlShot::Moving,
		"fire while leaving a landing when the blocked edge has a confirmed control" );
	Require( PlanControlShot( false, false, true, false, false, true ) == ControlShot::Advance,
		"never turn an unsafe landing into a stationary shooting spot" );
	Require( PlanControlShot( false, false, false, false, true, true ) == ControlShot::Moving,
		"keep moving to the blocked edge after leaving the landing" );
	ReliefCandidates candidates;
	candidates.Consider( 0, 100 * 100, 0, 320 * 320 );
	candidates.Consider( 1, 150 * 150, 140, 1000 * 1000 );
	candidates.Consider( 2, 1100 * 1100, 0, 1400 * 1400 );
	Require( candidates.first < 0, "exclude exposed, stacked and distant teammates" );
	candidates.Consider( 3, 160 * 160, 0, 600 * 600 );
	candidates.Consider( 4, 240 * 240, 0, 960 * 960 );
	candidates.Consider( 5, 240 * 240, 0, 840 * 840 );
	Require( candidates.first == 4 && candidates.second == 5, "aim checks limited to two safer candidates" );
}

static void TestRearGuard()
{
	using namespace AgPBZE;
	std::vector<Marcher> team;
	for ( int i = 0; i < 16; ++i )
		team.push_back( { i, i + 1, 10, 12, 0, -i * 16.0f, 0, 900 + i * 16.0f, 0, 1, true, false } );
	AssignRearGuard( team );
	for ( const auto &m : team ) Require( m.rear == ( m.index >= 5 ), "eleven guards behind five openers" );
	team[15].pressure = true;
	AssignRearGuard( team );
	for ( const auto &m : team ) Require( m.rear == ( m.index >= 4 ), "reserve another guard when a pursuer closes" );
	team[15].pressure = false;
	for ( int n = 3; n <= 64; ++n )
	{
		for ( bool pressure : { false, true } )
		{
			const int rear = RearGuardCount( n, pressure );
			Require( rear > n - rear && n - rear >= 1 && BreakerLimit( n, pressure ) == n - rear,
				"keep a majority covering without leaving the route unopened" );
		}
	}
	team[15].available = false;
	team[14].z = -1400;
	team[13].objective = 11;
	AssignRearGuard( team );
	int guards = 0;
	for ( const auto &m : team )
	{
		if ( m.rear ) ++guards;
		if ( m.index >= 13 ) Require( !m.rear, "separate floors, goals and active breakers" );
	}
	Require( guards == 9 && !RearGuardCount( 2 ), "reassign a guard and leave small teams moving" );
	const int boat[] = { 9, 10, 11, 201, 203 };
	const int tram[] = { 0, 329, 287, 288 };
	const int wait[] = { 240, 241, 242 };
	Require( GuardApproachCount( boat, 5, 201, false ) == 3 &&
	         GuardApproachCount( tram, 4, 287, false ) == 2 &&
	         GuardApproachCount( wait, 3, 243, true ) == 3 &&
	         GuardApproachCount( wait, 3, -1, false ) == 3,
	         "measure spacing to the actual embarkation, waiting or ground point" );
	Require( !GuardApproachCount( boat + 3, 2, 201, false ) &&
	         !GuardApproachCount( boat, 5, 200, false ) && !GuardApproachCount( nullptr, 0, 201, false ),
	         "no stationary guard without a matching boarding leg" );
	RearGuard rear;
	rear.assigned = true;
	rear.crowdUntil = 1.25f;
	Require( rear.UnderPressure( 1 ) && !rear.UnderPressure( 1.3f ), "nearby crowd warning expires" );
	Require( !rear.Hold( 1, true, true, 1 ), "move under crowd pressure" );
	rear.crowdUntil = 0;
	Require( rear.Hold( 1, true, true, 1 ), "start cover with lead nearby" );
	Require( !BreakerThreatClose( 783, 250 ) && BreakerThreatClose( 480, 250 ) &&
	         BreakerThreatClose( 384, 0 ) && !BreakerThreatClose( 420, -250 ),
	         "hold at a blocked gate only outside immediate closing range" );
	Require( RearThreatClose( 600, 250 ) && !BreakerThreatClose( 600, 250 ) &&
	         CanSparePathShooter( 3, 0, 0, 52, false, false ) &&
	         CanSparePathShooter( 4, 1, 0, 144, false, false ) &&
	         !CanSparePathShooter( 4, 1, 1, 52, false, false ) &&
	         !CanSparePathShooter( 3, 1, 0, 52, false, false ) &&
	         !CanSparePathShooter( 2, 0, 0, 52, false, false ),
	         "one shooter at the blocking wall requires two free teammates" );
	Require( !CanSparePathShooter( 12, 0, 0, 145, false, false ) &&
	         !CanSparePathShooter( 12, 0, 0, 52, true, false ) &&
	         !CanSparePathShooter( 12, 0, 0, 52, false, BreakerThreatClose( 480, 250 ) ),
	         "release a distant, exposed or overrun wall position" );
	Require( RearThreatClose( 500, 0 ) && RearThreatClose( 750, 400 ) &&
	         !RearThreatClose( 750, -400 ), "approaching zombie needs a larger margin" );
	rear.dangerUntil = 2.5f;
	Require( !rear.Hold( 1.1f, true, true, 1 ) && !rear.Hold( 2.4f, true, true, 1 ), "break cover immediately" );
	Require( !rear.Hold( 3, true, false, 1 ), "no stop without a visible pursuer" );
	Require( rear.Hold( 3, true, true, 1 ) && !rear.Hold( 3.9f, true, true, 1 ), "bounded firing stop" );
	Require( !rear.Hold( 4, true, true, 1 ) && rear.Hold( 6, true, true, 1 ), "must advance before holding again" );
	rear.gap = 300;
	Require( !rear.Hold( 6.1f, true, true, 1 ), "close gap to lead" );
	rear.gap = 0;
	Require( !rear.Hold( 8, false, true, 1 ), "no pause on committed traversal" );
	Require( rear.Hold( 9, true, true, 1 ), "lead marching on the same leg" );
	rear.regroup = true;
	Require( !rear.Hold( 9.1f, true, true, 1 ) && !rear.Hold( 12, true, true, 1 ),
	         "do not form a new stationary group after the lead has entered" );
	Require( ApproachesPursuer( 299, 0, 237, 0 ) && ApproachesPursuer( -128, 40, -109, 30 ) &&
	         !ApproachesPursuer( -299, 0, 237, 0 ) && !ApproachesPursuer( 0, 250, 237, 0 ) &&
	         !ApproachesPursuer( 250, 0, 500, 0 ), "block a charge, preserve escape and lateral fire" );
	const int route[] = { 1257, 181, 196, 199, 200 };
	const auto transfer = []( int a, int b ) { return a == 181 && b == 196; };
	Require( WalksBeforeTransfer( route, 2, -1, transfer ) &&
	         !WalksBeforeTransfer( route, 2, 196, transfer ) &&
	         !WalksBeforeTransfer( route, 5, 201, transfer ) &&
	         WalksBeforeTransfer( route + 2, 3, 201, transfer ),
	         "do not accept a gate approach on the other floor until the actual teleport" );
}

static void TestDoorDefense()
{
	using namespace AgPBZE;
	const float radius = 184;
	for ( int i = 0; i < DoorSlots; ++i )
	{
		const auto p = DoorStand( i, radius );
		Require( p.depth * p.depth + p.lateral * p.lateral < radius * radius, "inside camp" );
		Require( p.lateral >= 56 || p.lateral <= -56, "keep the central approach clear" );
		for ( int j = 0; j < i; ++j )
		{
			const auto q = DoorStand( j, radius );
			const float dx = p.lateral - q.lateral, dy = p.depth - q.depth;
			Require( dx * dx + dy * dy >= 60 * 60, "separate firing positions" );
		}
	}
	float since = -1;
	Require( !DoorReady( true, 1, since ) && !DoorReady( false, 1.2f, since ) &&
	         !DoorReady( true, 2, since ) && !DoorReady( true, 2.1f, since ) &&
	         DoorReady( true, 2.5f, since ), "moving doors or missing ground reset the clearance interval" );
	Require( !DoorReady( true, 2.5f, since, 0.45f ) && DoorReady( true, 2.9f, since, 0.45f ),
	         "the rear leaves after the front" );
}

int main()
{
	TestDoorDefense();
	TestControlShot();
	TestRearGuard();
	using namespace AgPBZE;
	// The same surface street is traversed before and after a lower level.
	const std::vector<int> street = { 274, 227, 51, 181, 180, 218, 117, 174, 182 };
	const auto order = []( int point ) {
		switch ( point )
		{
			case 51: return 2;
			case 117: return 4;
			case 174: return 5;
			case 180: return 6;
			case 181: return 7;
			case 218: return 8;
			case 227: return 10;
			case 182: return 11;
			default: return 0;
		}
	};
	const auto next = [&]( int passed ) { return NextStageGoal( street, order( passed ), order ); };
	Require( next( 117 ) == 174 && next( 174 ) == 180 && next( 180 ) == 181 && next( 181 ) == 218,
		"return from the beach, follow the outside lane, trigger the portal and enter the lower street" );
	Require( next( 227 ) == 182 && next( 182 ) == -1 && NextStageGoal( { 274 }, 0, order ) == -1,
		"ignore late buttons during ordered legs, restore free planning after the last stage" );
	const int revisited[] = { 127, 51, 167, 174, 180, 181 };
	const RoutePrefix surface = FirstRouteLeg( revisited, 6, []( int ) { return false; },
		[&]( int point ) { return point == next( 117 ); } );
	Require( surface.crossing && surface.count == 4, "the first portal is now an ordinary street" );
	Require( AtLandmark( 239 * 239, 8, 72 ) && !AtLandmark( 0, 4864, 72 ) && !AtLandmark( 3211 * 3211, 0, 72 ),
		"accept displaced camp landings and reject the other floor and distant exits at the same height" );

	const std::vector<int> lights = { 669, 718, 724, 787 };
	const auto lightOrder = []( int point ) { return point == 669 ? 28 : ( point == 787 ? 25 : 24 ); };
	Require( NextStageGoal( lights, 23, lightOrder ) == 718 &&
	         NextStageGoal( lights, 24, lightOrder ) == 787 && NextStageGoal( lights, 27, lightOrder ) == 669,
		"the return portal cannot preempt the south or west lantern" );

	const std::vector<int> night = { 260, 517, 531, 554, 563, 669, 835 };
	const auto nightOrder = []( int point ) {
		switch ( point )
		{
			case 669: return 28;
			case 517: return 29;
			case 554: return 30;
			case 260: return 31;
			case 835: return 32;
			default: return 0;
		}
	};
	Require( NextStageGoal( night, 28, nightOrder ) == 517 && NextStageGoal( night, 29, nightOrder ) == 554 &&
	         NextStageGoal( night, 30, nightOrder ) == 260 && NextStageGoal( night, 31, nightOrder ) == 835,
		"return to the shrine before fireworks, keep the dock handoff separate from boarding" );
	const int toDock[] = { 517, 531, 563, 554, 835 };
	const RoutePrefix dock = FirstRouteLeg( toDock, 5, []( int ) { return false; },
		[&]( int point ) { return point == NextStageGoal( night, 29, nightOrder ); } );
	Require( dock.crossing && dock.count == 4, "pickup and side buttons cannot replace the shelter" );

	Require( BreakerCount( 25, 9, false ) == 1 && BreakerCount( 25, 9, false, true ) == 3 &&
	         BreakerCount( 25, 9, true, true ) == 2 && BreakerCount( 25, 3, true, true ) == 1,
	         "retain firing teammates across a health threshold within the live cover budget" );
	Require( BreakerCount( 1, 16, false ) == 1 && BreakerCount( 500, 16, false ) == 3 &&
	         BreakerCount( 1000, 16, false ) == 5 && BreakerCount( 2000, 16, false ) == 5,
		"scale from a light obstruction to a thick wall without committing the whole team" );
	Require( BreakerCount( 1000, 16, true ) == 4 && BreakerCount( 500, 4, true ) == 1 &&
	         BreakerCount( 500, 1, false ) == 1 && BreakerCount( 500, 0, false ) == 0,
		"reserve extra defenders under pressure and let a lone survivor clear the path" );
	Require( CoverTargetCost( 300 * 300, 3 ) > CoverTargetCost( 340 * 340, 0 ) &&
	         CoverTargetCost( 150 * 150, 8 ) < CoverTargetCost( 200 * 200, 0 ),
		"cover exposed flanks but keep firing at a close zombie" );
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
	IncomingLinks fork( 5 );
	fork[1].push_back( { 0, 1 } );
	fork[2].push_back( { 1, 2 } );
	fork[3].push_back( { 0, 3 } );
	const auto all = []( int ) { return true; };
	Require( NearestObjective( fork, 0, { 3, 2 }, all ) == 3, "crossing ties keep file order" );
	Require( NearestObjective( fork, 0, { 2, 3 }, all ) == 2, "earlier equal-cost route wins" );
	Require( NearestObjective( fork, 0, { 1, 2, 3 }, []( int i ){ return i != 1; } ) == 2,
		"skip ineligible goal without removing it from the walking route" );
	Require( NearestObjective( fork, 1, { 3, 4 }, all ) < 0, "one-way goals are unreachable" );
	RouteDistances cache;
	cache.incoming = incoming;
	Require( cache.Remaining( { 5 }, -1 ) == distance, "team shares terminal distances" );
	Require( cache.Remaining( { 5 }, 2 ) == DistancesToTerminals( incoming, { 2 } ), "stage replaces terminal" );
	Require( cache.Remaining( { 5 }, -1 ) == distance, "return from stage to terminal" );
	for ( int i = 0; i < int( incoming.size() ); ++i )
		Require( cache.To( 5, i ) == distance[i], "cached directed distance preserves unreachable nodes" );
	cache = RouteDistances();
	cache.incoming.resize( 32 );
	for ( int i = 1; i < 32; ++i ) cache.incoming[i].push_back( { i - 1, 1.0f } );
	for ( int i = 0; i < 64; ++i )
		Require( cache.To( i % 32, 0 ) == float( i % 32 ), "bounded cache eviction and map change" );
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
	Require( AgPB_WaypointTeam( AgPBZRRole::Human ) == AgPB_TEAM_CT &&
		AgPB_WaypointTeam( AgPBZRRole::Zombie ) == AgPB_TEAM_T,
		"ZE waypoints follow the ZR role even when it differs from the engine team" );
	Require( AgPB_WaypointTeam( AgPBZRRole::Unknown ) == AgPB_TEAM_SPECTATOR,
		"an unknown role cannot use faction-restricted waypoints" );
	Require( !AgPB_TeamChangeResetsTasks( AgPB_TEAM_T, AgPB_TEAM_CT ) &&
		!AgPB_TeamChangeResetsTasks( AgPB_TEAM_CT, AgPB_TEAM_T ),
		"an infection can preserve a committed crossing" );
	Require( AgPB_TeamChangeResetsTasks( AgPB_TEAM_T, AgPB_TEAM_SPECTATOR ) &&
		AgPB_TeamChangeResetsTasks( 0, AgPB_TEAM_CT ),
		"leaving or joining active teams resets tasks" );
	std::puts( "ZE crossing task policies passed" );
}
