#pragma once

#include <gtest/gtest.h>
#include <toolpath_exporter/generators/galvo-layer-overrides.h>

#include <QJsonObject>

namespace galvo_layer_overrides_test {

/** A job's params with every overridable field moved off its default. */
inline GalvoParams jobParams() {
  GalvoParams g;
  g.laser_on_delay_us = -680;
  g.laser_off_delay_us = 200;
  g.list_end_wait_us = 1500;
  g.jump_speed_mm_s = 7000;
  g.dot_runs.start_comp = true;
  g.dot_runs.max_us = 900;
  g.dot_runs.end_skip_dots = 2;
  g.dot_runs.end_skip_min_run = 6;
  g.dot_runs.end_skip_visit_us = 40;
  g.dot_runs.short_run_off_factor = 3;
  return g;
}

inline void expectSame(const GalvoParams& a, const GalvoParams& b) {
  EXPECT_EQ(a.laser_on_delay_us, b.laser_on_delay_us);
  EXPECT_EQ(a.laser_off_delay_us, b.laser_off_delay_us);
  EXPECT_EQ(a.list_end_wait_us, b.list_end_wait_us);
  EXPECT_EQ(a.jump_speed_mm_s, b.jump_speed_mm_s);
  EXPECT_EQ(a.dot_runs.start_comp, b.dot_runs.start_comp);
  EXPECT_EQ(a.dot_runs.max_us, b.dot_runs.max_us);
  EXPECT_EQ(a.dot_runs.end_skip_dots, b.dot_runs.end_skip_dots);
  EXPECT_EQ(a.dot_runs.end_skip_min_run, b.dot_runs.end_skip_min_run);
  EXPECT_EQ(a.dot_runs.end_skip_visit_us, b.dot_runs.end_skip_visit_us);
  EXPECT_EQ(a.dot_runs.short_run_off_factor, b.dot_runs.short_run_off_factor);
  EXPECT_TRUE(a.dot_runs.idle_ms == b.dot_runs.idle_ms);
  EXPECT_TRUE(a.dot_runs.gain_us == b.dot_runs.gain_us);
}

// The regression every other layer depends on: a layer without overrides
// exports exactly as the job says.
TEST(GalvoLayerOverrides, AnEmptyObjectChangesNothing) {
  GalvoParams g = jobParams();
  EXPECT_TRUE(applyGalvoLayerOverrides(g, QJsonObject()).isEmpty());
  expectSame(g, jobParams());
}

TEST(GalvoLayerOverrides, OnlyTheKeysPresentAreChanged) {
  GalvoParams g = jobParams();
  EXPECT_TRUE(applyGalvoLayerOverrides(g, QJsonObject{{"galvo_laser_off_delay", 50}}).isEmpty());
  EXPECT_EQ(g.laser_off_delay_us, 50);
  GalvoParams expected = jobParams();
  expected.laser_off_delay_us = 50;
  expectSame(g, expected);
}

TEST(GalvoLayerOverrides, EveryOverridableSettingIsRead) {
  GalvoParams g = jobParams();
  const QJsonObject o{
      {"galvo_laser_on_delay", -500},   {"galvo_laser_off_delay", 400},
      {"galvo_start_comp", false},      {"galvo_start_comp_max", 300},
      {"galvo_end_skip_dots", 5},       {"galvo_end_skip_min_run", 12},
      {"galvo_end_skip_visit", 10},     {"galvo_short_run_off_factor", 1.5},
      {"galvo_list_end_wait", 800},
  };
  EXPECT_TRUE(applyGalvoLayerOverrides(g, o).isEmpty());
  EXPECT_EQ(g.laser_on_delay_us, -500);
  EXPECT_EQ(g.laser_off_delay_us, 400);
  EXPECT_FALSE(g.dot_runs.start_comp);
  EXPECT_EQ(g.dot_runs.max_us, 300);
  EXPECT_EQ(g.dot_runs.end_skip_dots, 5);
  EXPECT_EQ(g.dot_runs.end_skip_min_run, 12);
  EXPECT_EQ(g.dot_runs.end_skip_visit_us, 10);
  EXPECT_EQ(g.dot_runs.short_run_off_factor, 1.5);
  EXPECT_EQ(g.list_end_wait_us, 800);
}

TEST(GalvoLayerOverrides, ValuesAreClampedLikeTheJobs) {
  GalvoParams g = jobParams();
  const QJsonObject o{
      {"galvo_start_comp_max", -1},   {"galvo_end_skip_dots", -3},
      {"galvo_end_skip_min_run", 0},  {"galvo_end_skip_visit", -5},
      {"galvo_short_run_off_factor", -2}, {"galvo_list_end_wait", -10},
  };
  applyGalvoLayerOverrides(g, o);
  EXPECT_EQ(g.dot_runs.max_us, 0);
  EXPECT_EQ(g.dot_runs.end_skip_dots, 0);
  EXPECT_EQ(g.dot_runs.end_skip_min_run, 1);
  EXPECT_EQ(g.dot_runs.end_skip_visit_us, 0);
  EXPECT_EQ(g.dot_runs.short_run_off_factor, 0);
  EXPECT_EQ(g.list_end_wait_us, 0);
}

TEST(GalvoLayerOverrides, TheStartTableIsTakenWholeOrNotAtAll) {
  GalvoParams g = jobParams();
  EXPECT_TRUE(applyGalvoLayerOverrides(
                  g, QJsonObject{{"galvo_start_comp_idle", "1,5,20"}, {"galvo_start_comp_gain", "10,40,90"}})
                  .isEmpty());
  EXPECT_TRUE(g.dot_runs.idle_ms == (std::vector<double>{1, 5, 20}));
  EXPECT_TRUE(g.dot_runs.gain_us == (std::vector<double>{10, 40, 90}));

  // lists of different lengths: the table stays, and both keys are reported
  const GalvoParams before = g;
  const QStringList refused = applyGalvoLayerOverrides(
      g, QJsonObject{{"galvo_start_comp_idle", "1,5"}, {"galvo_start_comp_gain", "10,40,90,120"}});
  EXPECT_EQ(refused.size(), 2);
  expectSame(g, before);
}

// A job's settings that are not a layer's to change come back, and leave the
// rest of the object working.
TEST(GalvoLayerOverrides, TheGainScaleMultipliesTheTableInForce) {
  // on the job's table
  GalvoParams g = jobParams();
  const std::vector<double> idle = g.dot_runs.idle_ms;
  const std::vector<double> gain = g.dot_runs.gain_us;
  EXPECT_TRUE(applyGalvoLayerOverrides(g, QJsonObject{{"galvo_start_comp_gain_scale", 1.5}}).isEmpty());
  EXPECT_EQ(g.dot_runs.idle_ms, idle);
  ASSERT_EQ(g.dot_runs.gain_us.size(), gain.size());
  for (size_t i = 0; i < gain.size(); ++i) {
    EXPECT_DOUBLE_EQ(g.dot_runs.gain_us[i], gain[i] * 1.5);
  }
  EXPECT_EQ(g.dot_runs.max_us, 900);

  // on a table the same layer gives, whatever order the keys come in
  GalvoParams h = jobParams();
  applyGalvoLayerOverrides(h, QJsonObject{{"galvo_start_comp_gain_scale", 0.5},
                                           {"galvo_start_comp_idle", "1,2"},
                                           {"galvo_start_comp_gain", "100,300"}});
  EXPECT_EQ(h.dot_runs.gain_us, (std::vector<double>{50, 150}));

  // never negative; 0 owes nothing after a gap
  GalvoParams z = jobParams();
  applyGalvoLayerOverrides(z, QJsonObject{{"galvo_start_comp_gain_scale", -2}});
  for (double v : z.dot_runs.gain_us) {
    EXPECT_EQ(v, 0);
  }
}

TEST(GalvoLayerOverrides, TheWaitAfterAParkIsGivenInMilliseconds) {
  GalvoParams g = jobParams();
  const double job_wait_us = g.block_start_delay_us;
  // absent: the job's
  applyGalvoLayerOverrides(g, QJsonObject{{"galvo_laser_off_delay", 300}});
  EXPECT_EQ(g.block_start_delay_us, job_wait_us);
  EXPECT_TRUE(applyGalvoLayerOverrides(g, QJsonObject{{"galvo_block_start_delay", 500}}).isEmpty());
  EXPECT_DOUBLE_EQ(g.block_start_delay_us, 500000);
  applyGalvoLayerOverrides(g, QJsonObject{{"galvo_block_start_delay", -3}});
  EXPECT_DOUBLE_EQ(g.block_start_delay_us, 0);
}

TEST(GalvoLayerOverrides, JobOnlySettingsAreReportedAndIgnored) {
  GalvoParams g = jobParams();
  const QStringList unknown = applyGalvoLayerOverrides(
      g, QJsonObject{{"galvo_jump_delay_min", 30}, {"galvo_strategy", "kpass-walk"},
                     {"galvo_jump_speed", 4000},   {"galvo_laser_off_delay", 90}});
  EXPECT_EQ(unknown.size(), 3);
  EXPECT_TRUE(unknown.contains("galvo_jump_delay_min"));
  EXPECT_TRUE(unknown.contains("galvo_strategy"));
  EXPECT_TRUE(unknown.contains("galvo_jump_speed"));
  EXPECT_EQ(g.jump_speed_mm_s, 7000);
  EXPECT_EQ(g.laser_off_delay_us, 90);
}

}  // namespace galvo_layer_overrides_test
