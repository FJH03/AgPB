// Pure regression for authored directed jump launch preparation and arithmetic.
#include "../src/jump_control.h"
#include "../src/route_control.h"
#include <cstdio>
#include <cstdlib>
#include <limits>

static void Require(bool okay, const char *why) {
    if (!okay) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}
static bool Near(float actual, float expected, float epsilon = 0.001f) {
    return std::fabs(actual - expected) <= epsilon;
}
static void MarkedEndpointSupport() {
    using AgPBJump::SupportsMarkedEndpoints;
    int checkedFrom = 0, checkedTo = 0;
    bool takeoff = true, landing = true;
    const auto probe = [&](int waypoint) {
        Require(waypoint == 11 || waypoint == 27, "a jump never probes the space between endpoints");
        if (waypoint == 11) { ++checkedFrom; return takeoff; }
        ++checkedTo;
        return landing;
    };
    Require(SupportsMarkedEndpoints(11, 27, false, false, false, probe) &&
        checkedFrom == 0 && checkedTo == 0, "ordinary jump does not require endpoint support observation");
    Require(SupportsMarkedEndpoints(11, 27, false, true, false, probe) &&
        checkedFrom == 0 && checkedTo == 1, "only authored landing is checked");
    Require(SupportsMarkedEndpoints(11, 27, true, false, false, probe) &&
        checkedFrom == 1 && checkedTo == 1, "only authored takeoff is checked");
    Require(SupportsMarkedEndpoints(11, 27, true, true, false, probe) &&
        checkedFrom == 2 && checkedTo == 2, "both authored anchors must have support to plan or launch");
    takeoff = false;
    Require(!SupportsMarkedEndpoints(11, 27, true, true, false, probe),
        "collapsed takeoff blocks the jump before flight");
    Require(SupportsMarkedEndpoints(11, 27, true, true, true, probe),
        "a takeoff that collapses behind an airborne bot does not cancel the landing");
    landing = false;
    Require(!SupportsMarkedEndpoints(11, 27, true, true, true, probe) &&
        checkedFrom == 3 && checkedTo == 4, "airborne jump keeps observing only its marked landing");
}
static void NativeJumpRunUp() {
    using namespace AgPBJump;
    const Vector3 approach(-192, -3, 0);
    const Vector3 jump(-200, -2, 0);
    const Vector3 expectedSpeed(-235, -5.6f, 0);
    Require(NativeRunUpAligned(approach, jump, Vector3(-45, -1, 0), expectedSpeed) &&
        NativeRunUpAligned(approach, jump, Vector3(-2, 0, 0), expectedSpeed),
        "an aligned running approach stays eligible through the precise takeoff anchor");
    Require(!NativeRunUpAligned(Vector3(-40, 0, 0), jump, Vector3(-2, 0, 0), expectedSpeed) &&
        !NativeRunUpAligned(Vector3(0, -200, 0), jump, Vector3(-2, 0, 0), expectedSpeed),
        "short approaches and corners use the normal handoff");
    Require(!NativeRunUpAligned(approach, jump, Vector3(-2, 0, 0), Vector3(-100, 0, 0)) &&
        !NativeRunUpAligned(approach, jump, Vector3(-2, 0, 0), Vector3(-235, 60, 0)),
        "slow or laterally moving bots cannot take a running handoff");
    Require(!NativeRunUpAligned(approach, jump, Vector3(5, 0, 0), expectedSpeed) &&
        !NativeRunUpAligned(approach, jump, Vector3(-2, 14, 0), expectedSpeed) &&
        !NativeRunUpAligned(approach, jump, Vector3(-2, 0, 20), expectedSpeed),
        "overshoot, lateral misalignment and a different floor use exact approach");
}
static void CrouchJumpLaunchLifecycle() {
    // Compose the real route posture and injection policies. The authored
    // office 52->53 landing is CROUCH: that request must coexist with the
    // first jump, rather than leave the bot waiting indefinitely for unduck.
    using namespace AgPBJump;
    State state;
    SetLeg(state, 52, 53);
    Conditions conditions;
    conditions.grounded = conditions.routeOwned = true;
    const Vector3 authored(-2.345997f, 119.977066f, -85.0f);
    const AgPBTerminal::RoutePosture takeoff = AgPBTerminal::ComputeRoutePosture(
        true, true, false, 49.0f, true, false, true, false);
    Require(takeoff.jump && takeoff.crouch && ShouldInject(state, authored, conditions),
        "a CROUCH landing may request duck and the first owned jump together");
    Vector3 impulse;
    const Vector3 current(0.0f, 0.0f, 0.0f);
    const float dt = 0.015f;
    Require(BaseVelocityDelta(authored, current, dt, impulse) &&
        Near((1.0f + dt * 0.5f) * impulse.z, -85.0f),
        "crouch-jump still prepares authored pre-jump XYZ without inventing a native final Z");
    MarkIssued(state); // Caller commits only the successfully queued impulse.
    int injections = 1;
    for (int tick = 0; tick < 20; ++tick) {
        conditions.grounded = false;
        conditions.previousJump = tick == 0;
        const AgPBTerminal::RoutePosture flight = AgPBTerminal::ComputeRoutePosture(
            true, true, false, 35.0f, true, false, false, false);
        Require(!flight.jump && flight.crouch && !ShouldInject(state, authored, conditions),
            "airborne CROUCH posture neither requests a fresh native jump nor reinjects velocity");
        if (ShouldInject(state, authored, conditions)) { MarkIssued(state); ++injections; }
    }
    conditions.grounded = true; conditions.previousJump = false;
    const bool landed = AgPBTerminal::LandedJump(true, true, true, 0.0f);
    const AgPBTerminal::RoutePosture landing = AgPBTerminal::ComputeRoutePosture(
        true, true, false, 20.0f, true, landed, true, false);
    Require(landed && !landing.jump && landing.crouch && !ShouldInject(state, authored, conditions),
        "the CROUCH landing retains posture without a second launch on touchdown");
    Require(!ShouldInject(state, authored, conditions) && injections == 1,
        "a failed takeoff or an off-height landing also cannot consume a second same-leg impulse");
    SetLeg(state, 53, 60);
    Require(ShouldInject(state, authored, conditions),
        "a newly selected directed jump has its own launch even when the route retains crouch");

    Reset(state); SetLeg(state, 52, 53);
    conditions.grounded = false;
    Require(!ShouldInject(state, authored, conditions) && !state.issued,
        "an unissued connection first observed airborne must wait rather than injecting in flight");
    conditions.grounded = true;
    Require(ShouldInject(state, authored, conditions),
        "airborne rejection does not spend a never-issued grounded launch");
}
static void LaunchCommandSteering() {
    using namespace AgPBJump;
    struct Command {
        struct Angles { float x, y, z; } viewangles;
        float forwardmove, sidemove, upmove;
        int buttons;
    };
    const int jump = 1 << 1, duck = 1 << 2;
    const Command west = {{7, 180, 2}, 250, 37, 9, jump | duck};
    const Vector3 authored(210, 0, -70); // cs_office 350->358 launches east.
    State state; SetLeg(state, 350, 358);
    Conditions conditions; conditions.grounded = conditions.routeOwned = true;
    Command fresh = west;
    Require(PrepareLaunchCommand(state, authored, conditions, true, 0, jump, fresh) &&
        fresh.viewangles.x == 0 && fresh.viewangles.y == 0 && fresh.viewangles.z == 0 &&
        fresh.sidemove == 0 && fresh.forwardmove == west.forwardmove && fresh.upmove == west.upmove &&
        fresh.buttons == west.buttons,
        "a fresh accepted authored launch snaps once while retaining its native jump and other input");
    MarkIssued(state);
    // The real failure landed at the wrong height after passing the target.
    // Posture requests jump again, but the spent impulse must preserve the
    // route's westward steering instead of forcing the old eastward launch.
    const bool landed = AgPBTerminal::LandedJump(true, true, true, 16);
    const AgPBTerminal::RoutePosture posture = AgPBTerminal::ComputeRoutePosture(
        false, false, false, 160, true, landed, true, false);
    Require(!landed && posture.jump, "wrong-height grounded landing reproduces the native route jump request");
    for (int tick = 0; tick < 20; ++tick) {
        Command issued = west;
        Require(!PrepareLaunchCommand(state, authored, conditions, true, 0, jump, issued) &&
            issued.buttons == duck && issued.viewangles.x == west.viewangles.x &&
            issued.viewangles.y == west.viewangles.y && issued.viewangles.z == west.viewangles.z &&
            issued.forwardmove == west.forwardmove && issued.sidemove == west.sidemove &&
            issued.upmove == west.upmove,
            "spent off-height jump releases only jump and preserves all route view and movement fields");
    }
    conditions.grounded = false;
    Command airborne = west;
    Require(!PrepareLaunchCommand(state, authored, conditions, true, 0, jump, airborne) &&
        airborne.viewangles.y == 180 && airborne.sidemove == west.sidemove,
        "an issued airborne leg neither reinjects nor overwrites route steering");
    conditions.grounded = true; conditions.previousJump = true;
    Reset(state); SetLeg(state, 350, 358);
    Command waiting = west;
    Require(!PrepareLaunchCommand(state, authored, conditions, true, 0, jump, waiting) &&
        !state.issued && waiting.buttons == duck && waiting.forwardmove == 0 && waiting.sidemove == 0 &&
        waiting.upmove == 0 && waiting.viewangles.x == 7 && waiting.viewangles.y == 180 && waiting.viewangles.z == 2,
        "an unissued launch waiting for release pauses movement without snapping to an unaccepted launch");
    Command ordinary = west;
    Require(!PrepareLaunchCommand(state, Vector3(), conditions, true, 90, jump, ordinary) &&
        ordinary.buttons == west.buttons && ordinary.viewangles.x == 0 && ordinary.viewangles.y == 90 &&
        ordinary.viewangles.z == 0 && ordinary.sidemove == 0 && ordinary.forwardmove == west.forwardmove,
        "zero-vector ordinary jumping keeps native input and the target-direction view snap without injection");
    conditions.previousJump = false;
    Command vertical = west;
    Require(PrepareLaunchCommand(state, Vector3(0, 0, -70), conditions, true, 180, jump, vertical) &&
        vertical.viewangles.y == 180 && vertical.sidemove == 0,
        "a fresh purely vertical authored impulse may still face the caller's target direction");
    Command noRequest = west; noRequest.buttons = duck;
    Require(!PrepareLaunchCommand(state, authored, conditions, true, 0, jump, noRequest) &&
        noRequest.viewangles.y == 180 && noRequest.sidemove == west.sidemove,
        "without an actual jump request command preparation changes no steering");
}
int main() {
    MarkedEndpointSupport();
    NativeJumpRunUp();
    using namespace AgPBJump;
    CrouchJumpLaunchLifecycle();
    LaunchCommandSteering();
    const float dt = 1.0f / 64.0f;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    Require(ValidVelocity(Vector3()) && !NonZero(Vector3()), "zero vector remains an ordinary jump sentinel");
    Require(ValidVelocity(Vector3(-2000, 2000, -2000)), "signed authored component boundaries accepted");
    Require(!ValidVelocity(Vector3(2000.01f, 0, 0)) && !ValidVelocity(Vector3(0, -2000.01f, 0)),
        "out-of-range authored components refused rather than silently clamped");
    Require(!ValidVelocity(Vector3(0, 0, nan)) && !ValidVelocity(Vector3(infinity, 0, 0)),
        "nonfinite launch data rejected before arithmetic");
    Require(!NonZero(Vector3(0, nan, 0)), "nonfinite data cannot masquerade as a nonzero launch");

    Vector3 delta(1, 2, 3);
    Require(!BaseVelocityDelta(Vector3(), Vector3(250, 0, 0), dt, delta) && !NonZero(delta),
        "zero authored velocity does not turn current motion into a stopping impulse");
    const Vector3 authored(-600, 450, 180), current(100, -90, -12);
    Require(BaseVelocityDelta(authored, current, dt, delta), "full signed XYZ launch impulse prepared");
    const float factor = 1.0f + dt * 0.5f;
    Require(Near(current.x + factor * delta.x, authored.x) &&
        Near(current.y + factor * delta.y, authored.y) &&
        Near(current.z + factor * delta.z, authored.z),
        "CheckMovingGround consumption produces all three authored pre-jump components");
    Require(!Near(current.x + delta.x, authored.x, 0.1f),
        "raw unscaled delta would not produce the requested engine impulse");
    Require(BaseVelocityDelta(Vector3(2000, -2000, 2000), Vector3(-2000, 2000, -2000), dt, delta) &&
        Near(-2000 + factor * delta.x, 2000) && Near(2000 + factor * delta.y, -2000),
        "reversing motion uses full delta without clipping the target vector");
    Require(!BaseVelocityDelta(authored, Vector3(nan, 0, 0), dt, delta) && !NonZero(delta),
        "unavailable current velocity cannot leave a partially prepared impulse");
    Require(!BaseVelocityDelta(authored, current, 0, delta) &&
        !BaseVelocityDelta(authored, current, -dt, delta) &&
        !BaseVelocityDelta(authored, current, infinity, delta), "invalid command intervals rejected");

    Require(BunnyMaxSpeed(Vector3(), 250, 800, dt) == 250,
        "ordinary zero-vector jump preserves the original player speed limit");
    Require(BunnyMaxSpeed(Vector3(100, 0, 0), 1000, 800, dt) == 1000,
        "an already sufficient speed limit is never lowered");
    const Vector3 cases[] = { Vector3(600, 0, 0), Vector3(-600, 450, 180),
        Vector3(0, 0, -2000), Vector3(2000, 2000, 2000), Vector3(-2000, -2000, -2000) };
    for (const Vector3 &velocity : cases) {
        const float maximum = BunnyMaxSpeed(velocity, 250, 800, dt);
        const double zBeforeJump = double(velocity.z) - 800.0 * double(dt) * 0.5;
        const double beforeNativeImpulse = std::sqrt(double(velocity.x) * velocity.x +
            double(velocity.y) * velocity.y + zBeforeJump * zBeforeJump);
        Require(maximum >= 250 && double(BunnySpeedFactor) * maximum > beforeNativeImpulse,
            "temporary limit covers the actual three-dimensional bunny-cap speed after half gravity");
    }
    Require(BunnyMaxSpeed(Vector3(500, 0, 0), 250, -800, dt) ==
        BunnyMaxSpeed(Vector3(500, 0, 0), 250, 800, dt), "gravity allowance is conservative for either sign");
    Require(BunnyMaxSpeed(authored, nan, 800, dt) == 0 &&
        BunnyMaxSpeed(authored, 0, 800, dt) == 0 &&
        BunnyMaxSpeed(authored, 250, infinity, dt) == 0 &&
        BunnyMaxSpeed(authored, 250, 800, 0) == 0 &&
        BunnyMaxSpeed(Vector3(0, nan, 0), 250, 800, dt) == 0,
        "invalid temporary speed calculation returns an explicit failure sentinel");

    State state; Conditions ready;
    ready.grounded = ready.routeOwned = true;
    SetLeg(state, 11, 27);
    Require(ShouldInject(state, authored, ready), "grounded owned authored directed leg can launch");
    Require(!ShouldInject(state, Vector3(), ready), "zero velocity still permits caller normal jump without injection");
    Require(!ShouldInject(state, Vector3(nan, 0, 0), ready), "invalid velocity cannot arm a leg");
    Conditions blocked = ready; blocked.grounded = false;
    Require(!ShouldInject(state, authored, blocked), "airborne observation cannot reinject speed");
    blocked = ready; blocked.previousJump = true;
    Require(!ShouldInject(state, authored, blocked), "jump must be released before a fresh native takeoff");
    blocked = ready; blocked.paused = true;
    Require(!ShouldInject(state, authored, blocked), "paused command cannot consume a launch impulse");
    blocked = ready; blocked.frozen = true;
    Require(!ShouldInject(state, authored, blocked), "real engine or round freeze suspends preparation");
    blocked = ready; blocked.routeOwned = false;
    Require(!ShouldInject(state, authored, blocked), "lost route ownership cannot launch a stale connection");
    blocked = ready; blocked.externalBaseVelocity = true;
    Require(!ShouldInject(state, authored, blocked), "external basevelocity is never overwritten");
    Require(ShouldInject(state, authored, ready), "waiting conditions never mark an unqueued leg spent");
    MarkIssued(state);
    Require(!ShouldInject(state, authored, ready), "failed native jump cannot repeatedly inject on the same grounded leg");
    SetLeg(state, 11, 27);
    Require(state.issued && !ShouldInject(state, authored, ready), "same-leg selection does not rearm a landed or interrupted launch");
    blocked = ready; blocked.frozen = true;
    Require(!ShouldInject(state, authored, blocked) && !ShouldInject(state, authored, ready),
        "freeze and thaw preserve the already-issued connection");
    SetLeg(state, 27, 11);
    Require(ShouldInject(state, authored, ready), "reverse directed connection has its own one-shot launch");
    SetLeg(state, 27, 27);
    Require(!ShouldInject(state, authored, ready), "self connection cannot prepare a launch");
    Reset(state);
    Require(!state.issued && state.from == -1 && state.to == -1 && !ShouldInject(state, authored, ready),
        "route cancellation reset removes the old leg identity");
    SetLeg(state, 11, 27);
    Require(ShouldInject(state, authored, ready), "new route after explicit reset can traverse the same connection again");
    std::puts("jump launch policy tests passed");
}
