#include <gtest/gtest.h>

#include "src/Machine/HomingNudge.h"

using Machine::homingNudgeSign;

TEST(HomingNudge, NoSwitchMadeNoNudge) {
    EXPECT_EQ(homingNudgeSign(true, false, false, true), 0);
    EXPECT_EQ(homingNudgeSign(false, false, false, false), 0);
}

// ThetaRho theta: one switch on limit_neg_pin, homes positive.  Upstream
// nudged it positive, deeper into the switch.
TEST(HomingNudge, SingleSwitchOnOtherSidePinBacksAgainstHoming) {
    EXPECT_EQ(homingNudgeSign(true, false, true, false), -1);
    EXPECT_EQ(homingNudgeSign(false, true, false, false), 1);
}

// Rho / CoreXY: switch on the homing side's pin.
TEST(HomingNudge, HomingSideSwitchBacksAgainstHoming) {
    EXPECT_EQ(homingNudgeSign(false, false, true, true), 1);
    EXPECT_EQ(homingNudgeSign(true, true, false, true), -1);
}

// Two-switch gantry sitting on its far-end limit: back off toward home.
TEST(HomingNudge, FarEndLimitBacksTowardHoming) {
    EXPECT_EQ(homingNudgeSign(true, false, true, true), 1);
    EXPECT_EQ(homingNudgeSign(false, true, false, true), -1);
}

// limit_all_pin sets both masks; upstream logged an error and planned garbage.
TEST(HomingNudge, AllPinBacksAgainstHoming) {
    EXPECT_EQ(homingNudgeSign(true, true, true, true), -1);
    EXPECT_EQ(homingNudgeSign(false, true, true, true), 1);
}
