#include <gtest/gtest.h>
#include "test_gui.h"
#include "test_canvas.h"
#include "test_galvo_dot_runs.h"
#include "test_galvo_approach.h"
#include "test_galvo_layer_overrides.h"
#include "test_galvo_kpass_seams.h"
#include "test_galvo_tone_curve.h"
#include "test_laser_texture.h"
#include "test_stl_utils.h"
#include "test_toolpath_utils.h"
#include <QApplication>

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);
  QApplication app(argc, argv);
  return RUN_ALL_TESTS();
}
