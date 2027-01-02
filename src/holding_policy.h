// AgPB navigation posture. MITNC-1.0-only.
#ifndef AGPB_HOLDING_POLICY_H
#define AGPB_HOLDING_POLICY_H

namespace AgPBHolding {
inline bool NavigationCrouch(bool crouch, bool camp) {
    // SyPB basecode.cpp BotAI: CROUCH without CAMP is a low passage.
    // CAMP+CROUCH authors the arrived holding posture, not its approach.
    return crouch && !camp;
}
}
#endif
