// AgPB infection-mode target and route policy regression. MITNC-1.0-only.
#include <cassert>
#include <limits>
#include "../src/ze_pursuit.h"

int main()
{
	using namespace AgPBZEPursuit;

	assert( CanPlanRoute( false, true, false ) );
	assert( CanPlanRoute( false, false, true ) );
	assert( !CanPlanRoute( false, false, false ) );
	assert( !CanPlanRoute( true, true, false ) );
	assert( !CanPlanRoute( true, false, true ) );

	assert( Relocated( 0.015f, 1700.0f * 1700.0f, false ) );
	assert( !Relocated( 0.015f, 50.0f * 50.0f, false ) );
	assert( !Relocated( 0.015f, 1700.0f * 1700.0f, true ) );
	assert( !Relocated( 1.0f, 1700.0f * 1700.0f, false ) );
	const int forward[] = { 12, 13, 14, 19 };
	assert( SharedHop( 12, 13, forward, 4 ) == 1 );
	assert( SharedHop( 12, 13, forward + 1, 3 ) == 0 );
	assert( SharedHop( 12, 13, forward, 1 ) == -1 );
	assert( SharedHop( 12, 18, forward, 4 ) == -1 );
	assert( SharedHop( 11, 13, forward, 4 ) == -1 );
	assert( SharedHop( -1, -1, nullptr, 0 ) == -1 );
	assert( SharedHop( -1, 14, forward, 4 ) == 2 );
	const int detour[] = { 69, 67, 68, 76, 77, 82 };
	assert( SharedHop( 68, 76, detour, 6 ) == 3 );
	assert( SharedHop( 68, 76, detour + 1, 5 ) == 2 );
	assert( SharedHop( 68, 76, detour, 3 ) == -1 );
	assert( SharedHop( 72, 76, detour, 6 ) == -1 );
	assert( SharedHop( -1, 77, detour, 6 ) == -1 );

	// EBot's slow scan accepts a strictly closer waypoint distance. A tie
	// keeps the first visible client in scan order, even during pursuit.
	assert( PreferVisibleTarget( 30.0f, 60.0f ) );
	assert( !PreferVisibleTarget( 60.0f, 30.0f ) );
	assert( !PreferVisibleTarget( 60.0f, 60.0f ) );
	assert( PreferVisibleTarget( 5000.0f, std::numeric_limits<float>::max() ) );

	// A multi-node chase rebuilds when the zombie is now closer to its old
	// goal than the same living target, with no target-movement threshold.
	assert( GoalFellBehind( true, 64.0f, 65.0f, 12.0f ) );
	assert( !GoalFellBehind( true, 64.0f, 64.0f, 12.0f ) );
	assert( !GoalFellBehind( true, 65.0f, 64.0f, 12.0f ) );
	assert( !GoalFellBehind( false, 64.0f, 65.0f, 12.0f ) );
	assert( !GoalFellBehind( false, 64.0f, 144.0f, 12.0f ) );
	assert( GoalFellBehind( false, 64.0f, 145.0f, 12.0f ) );
	assert( !GoalFellBehind( false, 256.0f, 145.0f, 12.0f ) );
}
