#pragma once

#include <gtest/gtest.h>
#include <toolpath_exporter/factories/galvo-tone-curve.h>

#include <cmath>

TEST(GalvoToneCurveTest, TheMeasuredTableAtItsPoints) {
  const GalvoToneCurve curve = GalvoToneCurve::measured();
  EXPECT_FALSE(curve.isLinear());
  EXPECT_EQ(curve.points(), 20);
  EXPECT_NEAR(curve.density(0), 0.935, 1e-12);
  EXPECT_NEAR(curve.density(64), 0.733, 1e-12);
  EXPECT_NEAR(curve.density(128), 0.506, 1e-12);
  EXPECT_NEAR(curve.density(176), 0.152, 1e-12);
  EXPECT_NEAR(curve.density(240), 0.008, 1e-12);
  EXPECT_NEAR(curve.density(254), 0.001, 1e-12);
  EXPECT_EQ(curve.density(255), 0);  // white lays no dot
  // never rising towards white
  for (int grey = 1; grey <= 255; grey++) {
    EXPECT_LE(curve.density(grey), curve.density(grey - 1));
  }
}

TEST(GalvoToneCurveTest, LinearBetweenPoints) {
  const GalvoToneCurve curve = GalvoToneCurve::measured();
  EXPECT_NEAR(curve.density(8), (0.935 + 0.917) / 2, 1e-12);
  EXPECT_NEAR(curve.density(136), (0.506 + 0.455) / 2, 1e-12);
  EXPECT_NEAR(curve.density(164), 0.318 + (0.152 - 0.318) * 0.25, 1e-12);
  EXPECT_NEAR(curve.density(250), 0.003, 1e-12);
  EXPECT_NEAR(curve.density(253), 0.0015, 1e-12);
  EXPECT_NEAR(curve.density(254.5), 0.0005, 1e-12);

  GalvoToneCurve two;
  ASSERT_TRUE(GalvoToneCurve::parse("100:0.8,200:0.2", &two));
  EXPECT_NEAR(two.density(125), 0.65, 1e-12);
  EXPECT_NEAR(two.density(150), 0.5, 1e-12);
}

TEST(GalvoToneCurveTest, HeldOutsideItsPoints) {
  GalvoToneCurve curve;
  ASSERT_TRUE(GalvoToneCurve::parse(" 100:0.8 , 200 : 0.2 ", &curve));
  EXPECT_EQ(curve.points(), 2);
  EXPECT_NEAR(curve.density(0), 0.8, 1e-12);
  EXPECT_NEAR(curve.density(100), 0.8, 1e-12);
  EXPECT_NEAR(curve.density(200), 0.2, 1e-12);
  EXPECT_NEAR(curve.density(255), 0.2, 1e-12);
  EXPECT_NEAR(curve.density(-5), 0.8, 1e-12);
  EXPECT_NEAR(curve.density(300), 0.2, 1e-12);
  // one point is a flat curve
  ASSERT_TRUE(GalvoToneCurve::parse("128:0.4", &curve));
  EXPECT_NEAR(curve.density(0), 0.4, 1e-12);
  EXPECT_NEAR(curve.density(255), 0.4, 1e-12);
}

TEST(GalvoToneCurveTest, LinearIsDarkness) {
  GalvoToneCurve curve = GalvoToneCurve::measured();
  ASSERT_TRUE(GalvoToneCurve::parse("linear", &curve));
  EXPECT_TRUE(curve.isLinear());
  for (int grey = 0; grey <= 255; grey++) {
    EXPECT_NEAR(curve.density(grey), 1 - grey / 255.0, 1e-12);
  }
  EXPECT_EQ(curve.density(-1), 1);
  EXPECT_EQ(curve.density(256), 0);
  curve = GalvoToneCurve::measured();
  ASSERT_TRUE(GalvoToneCurve::parse("", &curve));
  EXPECT_TRUE(curve.isLinear());
  curve = GalvoToneCurve::measured();
  ASSERT_TRUE(GalvoToneCurve::parse("  Linear ", &curve));
  EXPECT_TRUE(curve.isLinear());
  EXPECT_TRUE(GalvoToneCurve().isLinear());
  EXPECT_TRUE(GalvoToneCurve::linear().isLinear());
}

TEST(GalvoToneCurveTest, AMalformedTableIsRefused) {
  const char* bad[] = {
      "nonsense",            // not a table
      "0:0.9,128",           // an entry without a density
      "0:0.9,128:0.5:1",     // an entry with too much
      "0:0.9,x:0.5",         // not a number
      "0:0.9,128:",          // nothing after the colon
      "0:0.9,,255:0",        // an empty entry
      "0:0.9,128:0.5,",      // a trailing comma
      "0:0.9,128:0.5,64:0",  // not ascending
      "0:0.9,128:0.5,128:0", // a grey twice
      "-1:0.9,255:0",        // grey below 0
      "0:0.9,256:0",         // grey above 255
      "0:1.2,255:0",         // density above 1
      "0:0.9,255:-0.1",      // density below 0
      "0:nan,255:0",         // not a density
  };
  for (const char* text : bad) {
    GalvoToneCurve curve;
    ASSERT_TRUE(GalvoToneCurve::parse("100:0.8,200:0.2", &curve));
    EXPECT_FALSE(GalvoToneCurve::parse(text, &curve));
    // left as it was
    EXPECT_EQ(curve.points(), 2);
    EXPECT_NEAR(curve.density(150), 0.5, 1e-12);
  }
}
