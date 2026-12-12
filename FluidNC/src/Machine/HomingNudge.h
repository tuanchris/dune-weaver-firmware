#pragma once

// DW fork: which way a homing cycle's PrePulloff backs a switch that is
// already made when the cycle starts.  Std-only so tests/HomingNudgeTest.cpp
// can cover it.
//
// The nudge goes AGAINST the homing direction, so the approach that follows
// meets the switch from the side it always does.  Upstream picked the side by
// which pin reads active, which drove a single switch wired on the other
// side's pin (ThetaRho theta: limit_neg_pin, homes positive) further into the
// switch.  Only a far-end limit -- the active switch is on the other side and
// the axis also has a switch on its homing side -- backs toward the homing side.
namespace Machine {
    // +1 / -1 = nudge positive / negative; 0 = no switch made, no nudge.
    inline int homingNudgeSign(bool homesPositive, bool posLimited, bool negLimited, bool hasHomingSideSwitch) {
        if (!posLimited && !negLimited) {
            return 0;
        }
        bool farLimit = (homesPositive ? negLimited && !posLimited : posLimited && !negLimited) && hasHomingSideSwitch;
        bool positive = homesPositive == farLimit;
        return positive ? 1 : -1;
    }
}
