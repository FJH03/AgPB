// AgPB infection-mode melee regression. MITNC-1.0-only.
#include <cassert>
#include "../src/zm_melee.h"

int main()
{
    using namespace AgPBZMMelee;
    assert( LeadsForward( 50.0f, 0.0f, 100.0f, 0.0f ) );
    assert( LeadsForward( 50.0f, 0.0f, 50.0f, 40.0f ) );
    assert( !LeadsForward( 50.0f, 0.0f, 49.0f, 0.0f ) );
    assert( !LeadsForward( 50.0f, 0.0f, -60.0f, 0.0f ) );
    assert( InKnifeRange( 63.99f * 63.99f ) );
    assert( !InKnifeRange( 64.0f * 64.0f ) );
    assert( !InKnifeRange( 64.01f * 64.01f ) );

    int slashCount = 0;
    for ( int roll = 1; roll <= 100; ++roll )
        if ( Slash( roll ) ) ++slashCount;
    assert( slashCount == 30 );
}
