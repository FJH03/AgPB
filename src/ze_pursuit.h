// AgPB infection-mode target and route decisions. MITNC-1.0-only.
#ifndef AGPB_ZE_PURSUIT_H
#define AGPB_ZE_PURSUIT_H

namespace AgPBZEPursuit {
inline bool CanPlanRoute(bool committedAction, bool grounded, bool swimming) {
    return !committedAction && (grounded || swimming);
}

inline bool PreferVisibleTarget(float waypointDistance, float nearestWaypointDistance) {
    return waypointDistance < nearestWaypointDistance;
}

// Compare consecutive live samples only. A move across the map invalidates
// the old route even when the pursued human is still alive.
inline bool Relocated(float elapsed, float distanceSquared, bool riding) {
    return !riding && elapsed > 0.0f && elapsed <= 0.125f && distanceSquared > 256.0f * 256.0f;
}

// A nearby side branch can feed back into our live edge several hops
// later. Keep the edge we are already walking, not the new approach to it.
// A newly acquired entry has no previous node. It can only match a short
// approach like the one checked at spawn.
inline int SharedHop(int previous, int current, const int* path, int count) {
    if (current < 0 || !path || count <= 0) return -1;
    if (path[0] == current) return 0;
    for (int i = 1; i < count; ++i) {
        if (path[i] == current && (previous >= 0 ? path[i - 1] == previous : i <= 3))
            return i;
    }
    return -1;
}

// On the last hop a human who has left the endpoint should be pursued
// without waiting for the zombie to brake and settle on the old goal.
inline bool GoalFellBehind(bool hasNextWaypoint, float selfToGoalSquared, float enemyToGoalSquared, float radius) {
    return selfToGoalSquared < enemyToGoalSquared && (hasNextWaypoint || enemyToGoalSquared > radius * radius);
}
}
#endif
