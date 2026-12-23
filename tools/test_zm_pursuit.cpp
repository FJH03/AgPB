// AgPB infection-mode target and route policy regression. MITNC-1.0-only.
#include <cassert>
#include <limits>
#include "../src/zm_pursuit.h"

int main()
{
	using namespace AgPBZMPursuit;

	assert( CanPlanRoute( false, true, false ) );
	assert( CanPlanRoute( false, false, true ) );
	assert( !CanPlanRoute( false, false, false ) );
	assert( !CanPlanRoute( true, true, false ) );
	assert( !CanPlanRoute( true, false, true ) );

	// EBot's slow scan accepts a strictly closer waypoint distance. A tie
	// keeps the first visible client in scan order, even during pursuit.
	assert( PreferVisibleTarget( 30.0f, 60.0f ) );
	assert( !PreferVisibleTarget( 60.0f, 30.0f ) );
	assert( !PreferVisibleTarget( 60.0f, 60.0f ) );
	assert( PreferVisibleTarget( 5000.0f, std::numeric_limits<float>::max() ) );

	// A multi-node chase rebuilds when the zombie is now closer to its old
	// goal than the same living target, with no target-movement threshold.
	assert( GoalFellBehind( true, 64.0f, 65.0f ) );
	assert( !GoalFellBehind( true, 64.0f, 64.0f ) );
	assert( !GoalFellBehind( true, 65.0f, 64.0f ) );
	assert( !GoalFellBehind( false, 64.0f, 65.0f ) );
}
