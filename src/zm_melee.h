// Infection-mode melee from CS-EBOT 2333562, source/ssm/default.cpp and
// source/combat.cpp. Copyright (c) 2003-2009 Yet Another POD-Bot Development Team.
// MITNC-1.0-only.
#ifndef AGPB_ZM_MELEE_H
#define AGPB_ZM_MELEE_H

namespace AgPBZMMelee {
inline bool LeadsForward(float dx, float dy, float predictedX, float predictedY) {
    return dx * predictedX + dy * predictedY > 0.0f &&
           predictedX * predictedX + predictedY * predictedY > dx * dx + dy * dy;
}

inline bool InKnifeRange(float horizontalDistanceSquared) {
    return horizontalDistanceSquared < 64.0f * 64.0f;
}

inline bool Slash(int percentRoll) {
    return percentRoll <= 30;
}
}
#endif
