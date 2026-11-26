#pragma once

#include <gtest/gtest.h>
#include <toolpath_exporter/generators/galvo-dot-runs.h>

#include <cmath>
#include <vector>

// The numbers here are itemfour.py's (hx2-galvo-tests/fc), the generator the
// machine tests ran: its pingpong(), its 80 us table and its run().

namespace galvo_dot_runs_test {

constexpr double kPitch = 0.05;      // mm
constexpr double kJumpSpeed = 7000;  // mm/s
constexpr double kOffDelay = 200;    // us
constexpr double kDwell = 80;        // us

/** The card's jump: travel plus a delay of 200..400 us over 10 mm, in us. */
inline double jumpUs(double mm) {
  return mm / kJumpSpeed * 1e6 + 200 + 200 * std::min(mm / 10, 1.0);
}

/**
 * What the list writer does with a run, without the writer: the same calls on
 * a Deficit in the same order, counting what would be written.
 */
struct Walk {
  GalvoDotRuns::Settings settings;
  GalvoDotRuns::Deficit deficit;
  bool placed = false;
  double x = 0;
  double y = 0;
  int records = 0;

  void go(double to_x, double to_y) {
    const double mm = placed ? std::hypot(to_x - x, to_y - y) : 0;
    deficit.jump(jumpUs(mm), mm > 1.5 * kPitch, kOffDelay);
    x = to_x;
    y = to_y;
    placed = true;
    records++;
  }
  /** Returns the warm-up pulses the run was given. */
  int run(const std::vector<double>& xs, double at_y) {
    const int n = int(xs.size());
    const double mm = placed ? std::hypot(xs[0] - x, at_y - y) : 0;
    const int k = deficit.startRun(settings, placed, jumpUs(mm),
                                   mm > 1.5 * kPitch, kOffDelay, kDwell);
    for (int index : GalvoDotRuns::pingpong(n, k)) {
      go(xs[index], at_y);
      deficit.pulse(kDwell);
      records++;
    }
    const GalvoDotRuns::RunEnd end =
        GalvoDotRuns::planEnd(settings, n, kDwell, kOffDelay);
    for (int i = 0; i < end.fired; i++) {
      go(xs[i], at_y);
      deficit.pulse(kDwell);
      records++;
    }
    for (int i = end.fired; i < n; i++) {
      go(xs[i], at_y);
      deficit.wait(end.visit_us);
      records++;
    }
    if (end.hold_us > 0) {
      deficit.wait(end.hold_us);
      records++;
    }
    return k;
  }
};

inline std::vector<double> dotsFrom(double x0, int n, bool reversed) {
  std::vector<double> xs;
  for (int i = 0; i < n; i++) {
    xs.push_back(x0 + (reversed ? n - 1 - i : i) * kPitch);
  }
  return xs;
}

}  // namespace galvo_dot_runs_test

TEST(GalvoDotRuns, PingPongEndsNextToTheFirstDot) {
  using GalvoDotRuns::pingpong;
  // itemfour.pingpong(4, 10), one-based: 3 2 1 1 2 3 4 4 3 2
  EXPECT_TRUE(pingpong(4, 10) == std::vector<int>({2, 1, 0, 0, 1, 2, 3, 3, 2, 1}));
  EXPECT_TRUE(pingpong(20, 6) == std::vector<int>({6, 5, 4, 3, 2, 1}));
  EXPECT_TRUE(pingpong(2, 5) == std::vector<int>({1, 0, 0, 1, 1}));
  EXPECT_TRUE(pingpong(1, 3) == std::vector<int>({0, 0, 0}));
  EXPECT_TRUE(pingpong(4, 0).empty());
  EXPECT_TRUE(pingpong(0, 4).empty());
}

TEST(GalvoDotRuns, GainFollowsTheTable) {
  const GalvoDotRuns::Settings s;  // the 80 us table
  EXPECT_NEAR(s.gain(500), 0, 1e-9);     // below the first idle time
  EXPECT_NEAR(s.gain(900), 0, 1e-9);
  EXPECT_NEAR(s.gain(1150), 120, 1e-9);
  EXPECT_NEAR(s.gain(1400), 240, 1e-9);  // an idle of 1.4 ms adds 240
  EXPECT_NEAR(s.gain(1900), 280, 1e-9);
  EXPECT_NEAR(s.gain(2400), 320, 1e-9);
  EXPECT_NEAR(s.gain(3900), 360, 1e-9);
  EXPECT_NEAR(s.gain(5400), 400, 1e-9);
  EXPECT_NEAR(s.gain(12700), 400, 1e-9);
  EXPECT_NEAR(s.gain(50000), 400, 1e-9);  // the last value above the table
}

TEST(GalvoDotRuns, TableIsRefusedUnlessItFits) {
  GalvoDotRuns::Settings s;
  bool ok = false;
  // The 40 us table of the tests: its first entry already owes something.
  const std::vector<double> idle =
      GalvoDotRuns::parseList("0.3, 0.9,1.4,2.4,5.4,20", &ok);
  EXPECT_TRUE(ok);
  const std::vector<double> gain =
      GalvoDotRuns::parseList("40,80,160,240,360,400", &ok);
  EXPECT_TRUE(ok);
  EXPECT_TRUE(s.setTable(idle, gain));
  EXPECT_NEAR(s.gain(299), 0, 1e-9);
  EXPECT_NEAR(s.gain(300), 40, 1e-9);
  EXPECT_NEAR(s.gain(600), 60, 1e-9);

  EXPECT_FALSE(s.setTable({1, 2, 3}, {0, 1}));   // two lengths
  EXPECT_FALSE(s.setTable({1, 3, 2}, {0, 1, 2}));  // not ascending
  EXPECT_FALSE(s.setTable({}, {}));
  EXPECT_NEAR(s.gain(300), 40, 1e-9);  // left as it was
  GalvoDotRuns::parseList("1,x,3", &ok);
  EXPECT_FALSE(ok);
  GalvoDotRuns::parseList("", &ok);
  EXPECT_FALSE(ok);
}

TEST(GalvoDotRuns, ColdStartOwesTheCap) {
  const GalvoDotRuns::Settings s;
  GalvoDotRuns::Deficit d;
  // A list's first run: 480 us at 80 us a dot is 6 pulses.
  EXPECT_EQ(d.startRun(s, false, 0, false, 200, 80), 6);
  EXPECT_NEAR(d.owed(), 480, 1e-9);
  EXPECT_EQ(s.maxWarmup(80), 6);
  // Every pulse, warm-up or not, takes its dwell off; never below zero.
  d.pulses(6, 80);
  EXPECT_NEAR(d.owed(), 0, 1e-9);
  d.pulses(20, 80);
  EXPECT_NEAR(d.owed(), 0, 1e-9);
  EXPECT_NEAR(d.idle(), 0, 1e-9);

  // 1.4 ms idle adds 240: 3 pulses. The off delay counts for a real jump.
  d.wait(1000);
  EXPECT_EQ(d.startRun(s, true, 200, true, 200, 80), 3);
  EXPECT_NEAR(d.owed(), 240, 1e-9);
  // Two pulses leave 80 owed; 20 ms more would add 400, capped at 480.
  d.pulses(2, 80);
  d.wait(20000);
  EXPECT_EQ(d.startRun(s, true, 0, false, 200, 80), 6);
  EXPECT_NEAR(d.owed(), 480, 1e-9);

  // A new list knows nothing again.
  d.reset();
  EXPECT_FALSE(d.owed_known());
  EXPECT_EQ(d.startRun(s, true, 0, false, 200, 60), 8);
}

TEST(GalvoDotRuns, CompensationOffKeepsTheDebtButFiresNothing) {
  GalvoDotRuns::Settings s;
  s.start_comp = false;
  GalvoDotRuns::Deficit d;
  EXPECT_EQ(d.startRun(s, false, 0, false, 200, 80), 0);
  EXPECT_NEAR(d.owed(), 480, 1e-9);
  EXPECT_EQ(s.maxWarmup(80), 0);
  EXPECT_TRUE(s.active());  // the end handling is still on
  s.end_skip_dots = 0;
  s.short_run_off_factor = 0;
  EXPECT_FALSE(s.active());
}

TEST(GalvoDotRuns, OffDelayOnlyAfterAPulseAndARealJump) {
  GalvoDotRuns::Deficit d;
  d.pulse(80);
  EXPECT_NEAR(d.jump(250, false, 200), 250, 1e-9);  // one pitch: no off delay
  d.pulse(80);
  EXPECT_NEAR(d.jump(250, true, 200), 450, 1e-9);
  EXPECT_NEAR(d.jump(250, true, 200), 250, 1e-9);  // no pulse since the last
  EXPECT_NEAR(d.idle(), 700, 1e-9);
}

TEST(GalvoDotRuns, RunsPartAtAGapWiderThanHalfAMillimetre) {
  using GalvoDotRuns::splitRuns;
  // 0.05 mm sites: 10 sites is 0.5 mm, which does not part a run; 11 does.
  const std::vector<int> sites = {0, 1, 2, 12, 13, 24, 25, 40};
  const auto runs = splitRuns(sites, 0.05, 0.5);
  ASSERT_EQ(int(runs.size()), 3);
  EXPECT_TRUE(runs[0] == std::make_pair(0, 5));
  EXPECT_TRUE(runs[1] == std::make_pair(5, 7));
  EXPECT_TRUE(runs[2] == std::make_pair(7, 8));
  EXPECT_TRUE(splitRuns({}, 0.05, 0.5).empty());
  EXPECT_EQ(int(splitRuns({7}, 0.05, 0.5).size()), 1);
}

TEST(GalvoDotRuns, LongRunsVisitTheirLastDotsShortOnesHold) {
  GalvoDotRuns::Settings s;
  GalvoDotRuns::RunEnd end = GalvoDotRuns::planEnd(s, 25, 80, 200);
  EXPECT_EQ(end.fired, 22);
  EXPECT_EQ(end.visited, 3);
  EXPECT_NEAR(end.hold_us, 0, 1e-9);
  // A visited dot is stood on 80 us whatever the dwell; 0 asks for the dwell itself.
  EXPECT_NEAR(end.visit_us, 80, 1e-9);
  EXPECT_NEAR(GalvoDotRuns::planEnd(s, 25, 60, 200).visit_us, 80, 1e-9);
  s.end_skip_visit_us = 40;
  EXPECT_NEAR(GalvoDotRuns::planEnd(s, 25, 80, 200).visit_us, 40, 1e-9);
  s.end_skip_visit_us = 0;
  EXPECT_NEAR(GalvoDotRuns::planEnd(s, 25, 60, 200).visit_us, 60, 1e-9);
  s.end_skip_visit_us = 80;
  end = GalvoDotRuns::planEnd(s, 20, 80, 200);  // 20 dots is long
  EXPECT_EQ(end.visited, 3);
  end = GalvoDotRuns::planEnd(s, 19, 80, 200);
  EXPECT_EQ(end.fired, 19);
  EXPECT_EQ(end.visited, 0);
  EXPECT_NEAR(end.hold_us, 200, 1e-9);  // 5 x 80 less the 200 us off delay
  // The off delay already covers it: no wait.
  EXPECT_NEAR(GalvoDotRuns::planEnd(s, 5, 40, 200).hold_us, 0, 1e-9);
  // One dot is always fired.
  s.end_skip_min_run = 2;
  s.end_skip_dots = 5;
  end = GalvoDotRuns::planEnd(s, 3, 80, 200);
  EXPECT_EQ(end.fired, 1);
  EXPECT_EQ(end.visited, 2);
  // Everything off: all fired, nothing after.
  s = GalvoDotRuns::Settings();
  s.end_skip_dots = 0;
  s.short_run_off_factor = 0;
  end = GalvoDotRuns::planEnd(s, 25, 80, 200);
  EXPECT_EQ(end.fired, 25);
  EXPECT_EQ(end.visited, 0);
  end = GalvoDotRuns::planEnd(s, 5, 80, 200);
  EXPECT_NEAR(end.hold_us, 0, 1e-9);
}

TEST(GalvoDotRuns, ThreeRowsGetThePulsesTheReferenceGaveThem) {
  using namespace galvo_dot_runs_test;
  // itemfour.run() over three serpentine rows 0.2 mm apart, each a run of 25
  // dots from x = 0, one of 10 from x = 2 and a single dot at x = 10, at
  // 80 us: long runs with their last 3 dots visited, short ones holding
  // 200 us. Its warm-up pulses per run, and its record count.
  const int expected_k[9] = {6, 2, 4, 0, 4, 0, 1, 2, 4};
  const int expected_records[9] = {62, 25, 11, 3, 29, 50, 52, 25, 11};
  Walk walk;
  // The reference stood 40 us on a visited dot.
  walk.settings.end_skip_visit_us = 40;
  int at = 0;
  for (int row = 0; row < 3; row++) {
    const bool reversed = row == 1;
    const std::vector<std::vector<double>> runs = {
        dotsFrom(0, 25, reversed), dotsFrom(2, 10, reversed),
        dotsFrom(10, 1, reversed)};
    for (int r = 0; r < 3; r++) {
      const int before = walk.records;
      const int k = walk.run(runs[reversed ? 2 - r : r], row * 0.2);
      EXPECT_EQ(k, expected_k[at]);
      EXPECT_EQ(walk.records - before, expected_records[at]);
      EXPECT_NEAR(walk.deficit.owed(), 0, 1e-9);
      // What the reference's idle time stood at after each run.
      EXPECT_NEAR(walk.deficit.idle(),
                  runs[reversed ? 2 - r : r].size() >= 20 ? 744.429 : 200, 1e-3);
      at++;
    }
  }
}
