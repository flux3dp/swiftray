#pragma once

#include <gtest/gtest.h>

#include "toolpath_exporter/generators/galvo-approach.h"

namespace {
const QRectF kTravel(0, 0, 900, 500);
GalvoApproach approach(const QPointF& park, const std::optional<QPointF>& from) {
  return planGalvoApproach(park, from, 5, 5, kTravel, 1, 1e-6);
}
}  // namespace

// The behaviour before the direction was looked at, kept for a park whose
// predecessor is unknown: both axes back off by their distance.
TEST(GalvoApproach, AParkReachedFromAnUnknownPlaceBacksOffOnBothAxes) {
  const GalvoApproach a = approach(QPointF(300, 200), std::nullopt);
  EXPECT_TRUE(a.back_x);
  EXPECT_TRUE(a.back_y);
  EXPECT_DOUBLE_EQ(a.ax, 295);
  EXPECT_DOUBLE_EQ(a.ay, 195);
}

TEST(GalvoApproach, TheNextParkOfARowNeedsNoApproach) {
  const GalvoApproach a = approach(QPointF(310, 200), QPointF(300, 200));
  EXPECT_FALSE(a.back_x);
  EXPECT_FALSE(a.back_y);
}

TEST(GalvoApproach, TheFirstParkOfTheNextRowBacksOffInXOnly) {
  const GalvoApproach a = approach(QPointF(300, 210), QPointF(350, 200));
  EXPECT_TRUE(a.back_x);
  EXPECT_FALSE(a.back_y);
}

TEST(GalvoApproach, AParkAboveThePreviousOneBacksOffInYOnly) {
  const GalvoApproach a = approach(QPointF(300, 100), QPointF(300, 200));
  EXPECT_FALSE(a.back_x);
  EXPECT_TRUE(a.back_y);
}

TEST(GalvoApproach, TheSameParkAgainNeedsNoApproach) {
  const GalvoApproach a = approach(QPointF(300, 200), QPointF(300, 200));
  EXPECT_FALSE(a.back_x);
  EXPECT_FALSE(a.back_y);
}

TEST(GalvoApproach, AnAxisWithNoDistanceOrAtTheLowEndIsLeftAlone) {
  const GalvoApproach off = planGalvoApproach(QPointF(300, 200), std::nullopt, 0, 5, kTravel, 1, 1e-6);
  EXPECT_FALSE(off.back_x);
  EXPECT_TRUE(off.back_y);
  // the approach point would be the travel's low end + clearance, which is the park itself
  const GalvoApproach low = approach(QPointF(1, 200), std::nullopt);
  EXPECT_FALSE(low.back_x);
}
