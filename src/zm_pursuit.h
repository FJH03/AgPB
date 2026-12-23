// AgPB infection-mode target and route decisions. MITNC-1.0-only.
#ifndef AGPB_ZM_PURSUIT_H
#define AGPB_ZM_PURSUIT_H

namespace AgPBZMPursuit {
inline bool CanPlanRoute(bool committedAction, bool grounded, bool swimming) {
    return !committedAction && (grounded || swimming);
}

inline bool PreferVisibleTarget(float waypointDistance, float nearestWaypointDistance) {
    return waypointDistance < nearestWaypointDistance;
}

inline bool GoalFellBehind(bool hasNextWaypoint, float selfToGoalSquared, float enemyToGoalSquared) {
    return hasNextWaypoint && selfToGoalSquared < enemyToGoalSquared;
}
}
#endif
