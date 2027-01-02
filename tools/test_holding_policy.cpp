// Navigation approach posture for authored waypoint flags.
#include "../src/holding_policy.h"
#include <cstdio>
#include <cstdlib>

static void Require(bool okay, const char *why) {
    if (!okay) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}

int main() {
    using AgPBHolding::NavigationCrouch;
    Require(NavigationCrouch(true, false), "CROUCH requires a low passage approach");
    Require(!NavigationCrouch(true, true), "CAMP+CROUCH reserves crouch for arrival");
    Require(!NavigationCrouch(false, true), "CAMP alone allows a standing approach");
    Require(!NavigationCrouch(false, false), "unmarked points allow a standing approach");
    std::puts("holding policy regression passed");
    return 0;
}
