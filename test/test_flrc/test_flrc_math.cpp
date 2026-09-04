#include <gtest/gtest.h>
#include "helpers/radiolib/FlrcMath.h"

using namespace mc_flrc;

// Numbers below are the spec's F5 table (docs/flrc_lr2021.md), CR 1/2 @650 kbps.
// The whole point of ceiling division: a 16-byte packet is 611 us of real airtime,
// and truncating division reports 0 ms for it.

TEST(FlrcAirtime, TruncationBugIsFixedForSmallPackets) {
    EXPECT_EQ(1u, flrcAirtimeMs(611, 0));    // 16 B @650 kbps — would be 0 if truncated
}

TEST(FlrcAirtime, RoundsUpNeverDown) {
    EXPECT_EQ(2u, flrcAirtimeMs(1792, 0));   // 64 B @650 kbps
    EXPECT_EQ(5u, flrcAirtimeMs(4746, 0));   // 184 B @650 kbps
    EXPECT_EQ(12u, flrcAirtimeMs(11865, 0)); // 184 B @260 kbps
}

TEST(FlrcAirtime, ExactMultipleIsNotInflated) {
    EXPECT_EQ(3u, flrcAirtimeMs(3000, 0));
}

TEST(FlrcAirtime, FloorAppliesWhenCeilingIsLower) {
    EXPECT_EQ(2u, flrcAirtimeMs(611, 2));
    EXPECT_EQ(5u, flrcAirtimeMs(4746, 2));   // above the floor, floor must not clamp down
}

TEST(FlrcAirtime, ZeroMicrosecondsStillHonoursFloor) {
    EXPECT_EQ(2u, flrcAirtimeMs(0, 2));
    EXPECT_EQ(0u, flrcAirtimeMs(0, 0));
}

TEST(FlrcScore, AtOrBelowSensitivityFloorScoresZero) {
    EXPECT_FLOAT_EQ(0.0f, flrcPacketScore(-107.0f, -107.0f, 16));
    EXPECT_FLOAT_EQ(0.0f, flrcPacketScore(-120.0f, -107.0f, 16));
}

TEST(FlrcScore, RisesWithMarginAboveFloor) {
    float weak   = flrcPacketScore(-100.0f, -107.0f, 16);
    float strong = flrcPacketScore(-90.0f, -107.0f, 16);
    EXPECT_GT(strong, weak);
    EXPECT_GT(weak, 0.0f);
}

TEST(FlrcScore, SaturatesAtTwentyDbAboveFloor) {
    float at20 = flrcPacketScore(-87.0f, -107.0f, 0);
    float at40 = flrcPacketScore(-67.0f, -107.0f, 0);
    EXPECT_FLOAT_EQ(at20, at40);
    EXPECT_FLOAT_EQ(1.0f, at20);
}

TEST(FlrcScore, LongerPacketsScoreLower) {
    EXPECT_GT(flrcPacketScore(-87.0f, -107.0f, 16),
              flrcPacketScore(-87.0f, -107.0f, 184));
}

TEST(FlrcScore, CollisionPenaltyClampsAtAndBeyondMaxLen) {
    // At 256 the raw penalty (1 - len/256) is exactly 0; beyond it the penalty goes negative and
    // must clamp, so the score can never be negative however strong the signal. MAX_TRANS_UNIT is
    // 255, so this is a guard against a future caller, not a live path today.
    EXPECT_FLOAT_EQ(0.0f, flrcPacketScore(-87.0f, -107.0f, 256));
    EXPECT_FLOAT_EQ(0.0f, flrcPacketScore(-87.0f, -107.0f, 300));
    EXPECT_FLOAT_EQ(0.0f, flrcPacketScore(-40.0f, -107.0f, 1024));
}

TEST(FlrcScore, StaysInUnitRange) {
    for (int len = 0; len <= 512; len += 17) {   // deliberately past the 256 penalty zero-crossing
        for (float r = -120.0f; r <= -40.0f; r += 7.0f) {
            float s = flrcPacketScore(r, -107.0f, len);
            EXPECT_GE(s, 0.0f);
            EXPECT_LE(s, 1.0f);
        }
    }
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
