#pragma once

#include <gtest/gtest.h>
#include <toolpath_exporter/factories/galvo-kpass-seams.h>

#include <QImage>
#include <algorithm>
#include <cmath>
#include <functional>

namespace galvo_kpass_test {

constexpr double kPpm = 20;  // 0.05 mm pixels, as the seam tests ran

/** A fixed pseudo-random threshold per site, standing in for a dither. */
inline quint32 siteHash(quint32 x, quint32 y) {
  quint32 h = x * 374761393u + y * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

struct Picture {
  QRect rect;
  QImage source;
  QImage dots;
  QVector<GalvoKpassSeams::Image> images() const {
    return {{rect, &dots, &source}};
  }
};

/** `tone(x mm, y mm)` in 0 (blank) .. 1, sampled over `mm`. */
inline Picture makePicture(const QRectF& mm,
                           const std::function<double(double, double)>& tone) {
  Picture p;
  p.rect = QRect(qRound(mm.left() * kPpm), qRound(mm.top() * kPpm),
                 qRound(mm.width() * kPpm), qRound(mm.height() * kPpm));
  p.source = QImage(p.rect.size(), QImage::Format_Grayscale8);
  p.dots = QImage(p.rect.size(), QImage::Format_Grayscale8);
  for (int y = 0; y < p.rect.height(); y++) {
    uchar* s = p.source.scanLine(y);
    uchar* d = p.dots.scanLine(y);
    for (int x = 0; x < p.rect.width(); x++) {
      const int px = p.rect.left() + x;
      const int py = p.rect.top() + y;
      const double t = tone((px + 0.5) / kPpm, (py + 0.5) / kPpm);
      s[x] = uchar(qRound(255 * (1 - t)));
      d[x] = t > (siteHash(px, py) % 10000 + 0.5) / 10000.0 ? 0 : 255;
    }
  }
  return p;
}

/** 3 x 2 tiles of 90 mm in a 110 mm field: seams at x 315, 405 and y 225. */
inline GalvoKpassSeams::Lattice lattice90() {
  GalvoKpassSeams::Lattice l;
  l.step = QSizeF(90, 90);
  l.min_col = 3;
  l.max_col = 5;
  l.min_row = 2;
  l.max_row = 3;
  l.half_field = 55;
  l.px_per_mm_x = l.px_per_mm_y = kPpm;
  return l;
}

/** 40 % tone with a 3 mm blank strip 3 to 6 mm right of the first seam. */
inline Picture stripPicture() {
  return makePicture(QRectF(230, 140, 270, 170), [](double x, double y) {
    return x >= 318 && x < 321 && y >= 170 && y < 290 ? 0.0 : 0.4;
  });
}

}  // namespace galvo_kpass_test

TEST(GalvoKpassSeamsTest, EveryDotHasOneOwnerWithinItsField) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  const auto lattice = lattice90();
  const auto seams = GalvoKpassSeams::build({}, lattice, pic.images());
  const auto again = GalvoKpassSeams::build({}, lattice, pic.images());
  ASSERT_EQ(seams->verticalSeams(), 2);
  ASSERT_EQ(seams->horizontalSeams(), 1);
  long out_of_lattice = 0, out_of_field = 0, differ = 0;
  long cells[2][3] = {};
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      const int px = pic.rect.left() + x, py = pic.rect.top() + y;
      int c, r, c2, r2;
      seams->owner(px, py, &c, &r);
      again->owner(px, py, &c2, &r2);
      differ += c != c2 || r != r2;
      if (c < 3 || c > 5 || r < 2 || r > 3) {
        out_of_lattice++;
        continue;
      }
      cells[r - 2][c - 3]++;
      out_of_field += std::abs((px + 0.5) / kPpm - c * 90.0) > 55 ||
                      std::abs((py + 0.5) / kPpm - r * 90.0) > 55;
    }
  }
  EXPECT_EQ(out_of_lattice, 0);
  EXPECT_EQ(out_of_field, 0);
  EXPECT_EQ(differ, 0);  // the same document twice gives the same seams
  for (auto& row : cells) {
    for (long n : row) EXPECT_GT(n, 0);
  }
}

TEST(GalvoKpassSeamsTest, PassesAndDirections) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  const auto seams = GalvoKpassSeams::build({}, lattice90(), pic.images());
  EXPECT_EQ(seams->passes(), 4);
  EXPECT_TRUE(seams->passUp(0));
  EXPECT_FALSE(seams->passUp(1));
  EXPECT_TRUE(seams->passUp(2));
  EXPECT_FALSE(seams->passUp(3));
  EXPECT_EQ(seams->passOf(9), 1);
  EXPECT_EQ(seams->passOf(-1), 3);

  GalvoKpassSeams::Params three;
  three.passes = 3;
  three.directions = "ud?";  // cycled; the unknown letter is dropped
  const auto k3 = GalvoKpassSeams::build(three, lattice90(), pic.images());
  EXPECT_EQ(k3->passes(), 3);
  EXPECT_TRUE(k3->passUp(0));
  EXPECT_FALSE(k3->passUp(1));
  EXPECT_TRUE(k3->passUp(2));

  GalvoKpassSeams::Params one;
  one.passes = 1;
  one.directions = "";  // empty alternates from U
  const auto k1 = GalvoKpassSeams::build(one, lattice90(), pic.images());
  EXPECT_EQ(k1->passes(), 1);
  EXPECT_TRUE(k1->passUp(0));
}

TEST(GalvoKpassSeamsTest, WalkSpreadsThePassesEvenly) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  GalvoKpassSeams::Params params;
  params.min_cost = false;
  const auto seams = GalvoKpassSeams::build(params, lattice90(), pic.images());
  const int row = pic.rect.top() + 1000, col = pic.rect.left() + 1000;
  // first pass furthest right (and furthest down), the rest equally spaced
  for (int p = 0; p < 3; p++) {
    EXPECT_NEAR(seams->verticalCut(0, row, p) - seams->verticalCut(0, row, p + 1), 2.5, 1e-5);
    EXPECT_NEAR(seams->horizontalCut(0, col, p) - seams->horizontalCut(0, col, p + 1), 2.0 / 3, 1e-5);
  }
  for (int py = pic.rect.top(); py <= pic.rect.bottom(); py++) {
    const double mid = (seams->verticalCut(1, py, 0) + seams->verticalCut(1, py, 3)) / 2;
    ASSERT_LE(std::abs(mid - 405), 6 + 1e-6);
  }
}

TEST(GalvoKpassSeamsTest, CheapestPathFindsABlankStripAndClosesTheOffsets) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  GalvoKpassSeams::Params walk_params;
  walk_params.min_cost = false;
  const auto walk = GalvoKpassSeams::build(walk_params, lattice90(), pic.images());
  const auto seams = GalvoKpassSeams::build({}, lattice90(), pic.images());
  EXPECT_TRUE(seams->minCost());
  EXPECT_LT(seams->inkedCutRows(), walk->inkedCutRows());
  int rows = 0, inside = 0, closed = 0;
  for (int py = qRound(175 * kPpm); py < qRound(285 * kPpm); py++) {
    double lo = 1e9, hi = -1e9;
    for (int p = 0; p < 4; p++) {
      const double cut = seams->verticalCut(0, py, p);
      lo = std::min(lo, cut);
      hi = std::max(hi, cut);
    }
    rows++;
    inside += lo >= 318 && hi <= 321;
    closed += hi - lo < 1e-6;
  }
  EXPECT_GT(inside, rows * 0.97);  // all four cuts fall in the blank
  EXPECT_GT(closed, rows * 0.97);  // on one line
  for (int py = pic.rect.top(); py <= pic.rect.bottom(); py++) {
    const double mid = (seams->verticalCut(0, py, 0) + seams->verticalCut(0, py, 3)) / 2;
    ASSERT_LE(std::abs(mid - 315), 6 + 1e-6);  // never further than the walk may go
  }
}

TEST(GalvoKpassSeamsTest, ShrinksToWhatTheFieldReaches) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  // tile 100 in a 110 field leaves 5 mm: the walk gives way first
  GalvoKpassSeams::Lattice tight = lattice90();
  tight.step = QSizeF(100, 100);
  tight.min_col = 2;
  tight.max_col = 4;
  tight.min_row = 1;
  tight.max_row = 2;
  const auto shrunk = GalvoKpassSeams::build({}, tight, pic.images());
  EXPECT_NEAR(shrunk->usedVWalk(), 1.25, 1e-9);
  EXPECT_NEAR(shrunk->usedVSpread(), 7.5, 1e-9);
  EXPECT_NEAR(shrunk->usedHWalk(), 1, 1e-9);
  EXPECT_NEAR(shrunk->usedHSpread(), 2, 1e-9);
  // no margin at all: straight cuts on the lattice edge
  GalvoKpassSeams::Lattice none = tight;
  none.step = QSizeF(110, 110);
  const auto zero = GalvoKpassSeams::build({}, none, pic.images());
  EXPECT_EQ(zero->usedVWalk(), 0);
  EXPECT_EQ(zero->usedVSpread(), 0);
  EXPECT_EQ(zero->usedHWalk(), 0);
  EXPECT_EQ(zero->usedHSpread(), 0);
  EXPECT_FALSE(zero->minCost());
}

TEST(GalvoKpassSeamsTest, OneTileHasNoSeams) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  GalvoKpassSeams::Lattice single = lattice90();
  single.min_col = single.max_col = 4;
  single.min_row = single.max_row = 2;
  const auto seams = GalvoKpassSeams::build({}, single, pic.images());
  EXPECT_EQ(seams->verticalSeams(), 0);
  EXPECT_EQ(seams->horizontalSeams(), 0);
  EXPECT_EQ(seams->reachX(), 0);
  EXPECT_EQ(seams->passes(), 4);  // the passes are still made
  int c = 0, r = 0;
  seams->owner(pic.rect.left() + 5, pic.rect.top() + 5, &c, &r);
  EXPECT_EQ(c, 4);
  EXPECT_EQ(r, 2);
}

TEST(GalvoKpassSeamsTest, ATileLeftWithAFewDotsHandsThemOver) {
  using namespace galvo_kpass_test;
  // a solid square in the left tile and a 0.6 mm speck 7 mm into the right one
  const Picture pic = makePicture(QRectF(230, 140, 100, 80), [](double x, double y) {
    return (x >= 240 && x < 300 && y >= 150 && y < 210) ||
                   (x >= 322.0 && x < 322.6 && y >= 180 && y < 180.6)
               ? 1.0
               : 0.0;
  });
  GalvoKpassSeams::Lattice two = lattice90();
  two.max_col = 4;
  two.max_row = 2;
  GalvoKpassSeams::Params params;
  params.vseam_walk = 0.6;  // too little to go round the speck
  params.vseam_spread = 0;
  const auto seams = GalvoKpassSeams::build(params, two, pic.images());
  ASSERT_EQ(seams->handovers().size(), 1);
  EXPECT_EQ(seams->handovers()[0].col, 4);
  EXPECT_EQ(seams->handovers()[0].to_col, 3);
  int c = 0, r = 0;
  seams->owner(qRound(322.3 * kPpm), qRound(180.3 * kPpm), &c, &r);
  EXPECT_EQ(c, 3);
  // without the cheapest path nothing is handed over
  params.min_cost = false;
  EXPECT_EQ(GalvoKpassSeams::build(params, two, pic.images())->handovers().size(), 0);
}

// --- horizontal seams on the cheapest path (hseam_min_cost) -----------------

namespace galvo_kpass_test {

/** 40 % tone with a 3 mm blank strip 3 to 6 mm below the horizontal seam. */
inline Picture horizontalStripPicture() {
  return makePicture(QRectF(230, 140, 270, 170), [](double x, double y) {
    return y >= 228 && y < 231 && x >= 260 && x < 460 ? 0.0 : 0.4;
  });
}

}  // namespace galvo_kpass_test

TEST(GalvoKpassSeamsTest, HorizontalCheapestPathIsOnByDefaultAndOffIsTheWalk) {
  using namespace galvo_kpass_test;
  const Picture pic = horizontalStripPicture();
  EXPECT_TRUE(GalvoKpassSeams::build({}, lattice90(), pic.images())->horizontalMinCost());
  // switched off, the seam is the walk it has always been
  GalvoKpassSeams::Params off;
  off.hseam_min_cost = false;
  const auto seams = GalvoKpassSeams::build(off, lattice90(), pic.images());
  EXPECT_FALSE(seams->horizontalMinCost());
  EXPECT_EQ(seams->usedHRange(), 0);
  // a tile is handed rows no further than the walk and half the spread
  EXPECT_NEAR(seams->reachY(), 1 + 1 + 1 / kPpm, 1e-12);
  // the range means nothing while it is off
  GalvoKpassSeams::Params ranged;
  ranged.hseam_min_cost = false;
  ranged.hseam_min_cost_range = 3;
  const auto same = GalvoKpassSeams::build(ranged, lattice90(), pic.images());
  // the walk as it has always been: the blank strip does not move it, the
  // passes stay equally spaced, and it stays within its 1 mm
  long moved = 0;
  double furthest = 0;
  for (int px = pic.rect.left(); px <= pic.rect.right(); px++) {
    for (int p = 0; p < 4; p++) {
      moved += seams->horizontalCut(0, px, p) != same->horizontalCut(0, px, p);
    }
    const double mid = (seams->horizontalCut(0, px, 0) + seams->horizontalCut(0, px, 3)) / 2;
    furthest = std::max(furthest, std::abs(mid - 225));
    ASSERT_LE(std::abs(seams->horizontalCut(0, px, 0) - seams->horizontalCut(0, px, 3) - 2), 1e-5);
  }
  EXPECT_EQ(moved, 0);
  EXPECT_LE(furthest, 1 + 1e-6);
  // three cuts of the walk, as they were before the path could be asked for
  EXPECT_NEAR(seams->horizontalCut(0, pic.rect.left() + 1000, 0), 225.8531168, 1e-6);
  EXPECT_NEAR(seams->horizontalCut(0, pic.rect.left() + 2500, 1), 225.6875854, 1e-6);
  EXPECT_NEAR(seams->horizontalCut(0, pic.rect.left() + 4000, 3), 224.0066838, 1e-6);
  // and the vertical seams are not touched by turning the horizontal path on
  GalvoKpassSeams::Params on;
  on.hseam_min_cost = true;
  const auto routed = GalvoKpassSeams::build(on, lattice90(), pic.images());
  long vertical_moved = 0;
  for (int py = pic.rect.top(); py <= pic.rect.bottom(); py++) {
    for (int s = 0; s < 2; s++) {
      vertical_moved += seams->verticalCut(s, py, seams->passOf(py)) !=
                        routed->verticalCut(s, py, routed->passOf(py));
    }
  }
  EXPECT_EQ(vertical_moved, 0);
}

TEST(GalvoKpassSeamsTest, HorizontalCheapestPathStaysWithinItsRange) {
  using namespace galvo_kpass_test;
  const Picture pic = horizontalStripPicture();
  GalvoKpassSeams::Params params;
  params.hseam_min_cost = true;
  const auto seams = GalvoKpassSeams::build(params, lattice90(), pic.images());
  EXPECT_TRUE(seams->horizontalMinCost());
  EXPECT_NEAR(seams->usedHRange(), 6, 1e-9);
  EXPECT_NEAR(seams->usedHWalk(), 1, 1e-9);  // still what the path is pulled to
  // over ink the range and half the spread; with nothing beyond it the path
  // may go as far as the field reaches past a tile, 10 mm here
  EXPECT_NEAR(seams->reachY(), 10 + 1 / kPpm, 1e-12);
  double furthest = 0;
  for (int px = pic.rect.left(); px <= pic.rect.right(); px++) {
    const double mid = (seams->horizontalCut(0, px, 0) + seams->horizontalCut(0, px, 3)) / 2;
    furthest = std::max(furthest, std::abs(mid - 225));
    for (int p = 0; p < 4; p++) {
      // no cut further from the line than a tile is said to reach
      ASSERT_LE(std::abs(seams->horizontalCut(0, px, p) - 225), seams->reachY());
    }
  }
  EXPECT_LE(furthest, 6 + 1e-6);
  EXPECT_GT(furthest, 1 + 1e-6);  // it did leave the walk's 1 mm

  // a narrower range is kept to
  params.hseam_min_cost_range = 2.5;
  const auto narrow = GalvoKpassSeams::build(params, lattice90(), pic.images());
  for (int px = pic.rect.left(); px <= pic.rect.right(); px++) {
    const double mid = (narrow->horizontalCut(0, px, 0) + narrow->horizontalCut(0, px, 3)) / 2;
    ASSERT_LE(std::abs(mid - 225), 2.5 + 1e-6);
  }

  // tile 100 in a 110 field leaves 5 mm: the range gives way to the spread
  GalvoKpassSeams::Lattice tight = lattice90();
  tight.step = QSizeF(100, 100);
  tight.min_col = 2;
  tight.max_col = 4;
  tight.min_row = 1;
  tight.max_row = 2;
  params.hseam_min_cost_range = 6;
  const auto shrunk = GalvoKpassSeams::build(params, tight, pic.images());
  EXPECT_NEAR(shrunk->usedHRange(), 4, 1e-9);
  EXPECT_NEAR(shrunk->usedHSpread(), 2, 1e-9);
  for (int px = pic.rect.left(); px <= pic.rect.right(); px++) {
    for (int p = 0; p < 4; p++) {
      ASSERT_LE(std::abs(shrunk->horizontalCut(0, px, p) - 150), 5 + 1e-6);
    }
  }
  // no margin at all: nothing to seek a path in
  GalvoKpassSeams::Lattice none = tight;
  none.step = QSizeF(110, 110);
  const auto zero = GalvoKpassSeams::build(params, none, pic.images());
  EXPECT_FALSE(zero->horizontalMinCost());
  EXPECT_EQ(zero->usedHRange(), 0);
}

TEST(GalvoKpassSeamsTest, HorizontalCheapestPathFindsABlankStripAndClosesTheOffsets) {
  using namespace galvo_kpass_test;
  const Picture pic = horizontalStripPicture();
  GalvoKpassSeams::Params walking;
  walking.hseam_min_cost = false;
  const auto walk = GalvoKpassSeams::build(walking, lattice90(), pic.images());
  GalvoKpassSeams::Params params;
  params.hseam_min_cost = true;
  const auto seams = GalvoKpassSeams::build(params, lattice90(), pic.images());
  EXPECT_LT(seams->inkedCutColumns(), walk->inkedCutColumns());
  int columns = 0, inside = 0, closed = 0;
  for (int px = qRound(265 * kPpm); px < qRound(455 * kPpm); px++) {
    double lo = 1e9, hi = -1e9;
    for (int p = 0; p < 4; p++) {
      const double cut = seams->horizontalCut(0, px, p);
      lo = std::min(lo, cut);
      hi = std::max(hi, cut);
    }
    columns++;
    inside += lo >= 228 && hi <= 231;
    closed += hi - lo < 1e-6;
  }
  EXPECT_GT(inside, columns * 0.97);  // all four cuts fall in the blank
  EXPECT_GT(closed, columns * 0.97);  // on one line
  // away from the strip the offsets are open again
  const int far = qRound(245 * kPpm);
  EXPECT_NEAR(seams->horizontalCut(0, far, 0) - seams->horizontalCut(0, far, 3), 2, 1e-5);
}

TEST(GalvoKpassSeamsTest, EveryDotHasOneOwnerWithBothSeamsOnTheCheapestPath) {
  using namespace galvo_kpass_test;
  // blank strips beside a vertical seam and beside the horizontal one
  const Picture pic = makePicture(QRectF(230, 140, 270, 170), [](double x, double y) {
    return (x >= 318 && x < 321 && y >= 170 && y < 290) ||
                   (y >= 228 && y < 231 && x >= 330 && x < 460)
               ? 0.0
               : 0.4;
  });
  const auto lattice = lattice90();
  GalvoKpassSeams::Params params;
  params.hseam_min_cost = true;
  const auto seams = GalvoKpassSeams::build(params, lattice, pic.images());
  const auto again = GalvoKpassSeams::build(params, lattice, pic.images());
  long dots = 0, owned = 0, out_of_field = 0, differ = 0, misplaced = 0;
  long cells[2][3] = {};
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      dots++;
      const int px = pic.rect.left() + x, py = pic.rect.top() + y;
      int c, r, c2, r2;
      seams->owner(px, py, &c, &r);
      again->owner(px, py, &c2, &r2);
      differ += c != c2 || r != r2;
      if (c < 3 || c > 5 || r < 2 || r > 3) continue;
      owned++;
      cells[r - 2][c - 3]++;
      const double mm_x = (px + 0.5) / kPpm, mm_y = (py + 0.5) / kPpm;
      out_of_field += std::abs(mm_x - c * 90.0) > 55 || std::abs(mm_y - r * 90.0) > 55;
      // the owner is the tile on this dot's side of its own pass's cuts
      const int pass = seams->passOf(py);
      const int row = mm_y >= seams->horizontalCut(0, px, pass) - 1e-9 ? 3 : 2;
      const int col = 3 + (mm_x >= seams->verticalCut(0, py, pass)) +
                      (mm_x >= seams->verticalCut(1, py, pass));
      misplaced += row != r || col != c;
      // and no further past its tile's square than a tile is said to reach
      out_of_field += std::abs(mm_y - r * 90.0) > 45 + seams->reachY() ||
                      std::abs(mm_x - c * 90.0) > 45 + seams->reachX();
    }
  }
  EXPECT_GT(dots, 0);
  EXPECT_EQ(owned, dots);  // every dot has a tile of the lattice ...
  EXPECT_EQ(cells[0][0] + cells[0][1] + cells[0][2] + cells[1][0] + cells[1][1] + cells[1][2], dots);  // ... and only one
  EXPECT_EQ(out_of_field, 0);
  EXPECT_EQ(misplaced, 0);
  EXPECT_EQ(differ, 0);
  EXPECT_EQ(seams->handovers().size(), 0);
  for (auto& row : cells) {
    for (long n : row) EXPECT_GT(n, 0);
  }
}

// --- a blank strip further out than the range the path has over ink ---------

TEST(GalvoKpassSeamsTest, APathReachesABlankStripPastItsRangeAndStaysInTheField) {
  using namespace galvo_kpass_test;
  // 3 x 3 tiles of 40 mm in a 50 mm field: 5 mm past a tile, of which the
  // vertical spread takes 3.75, leaving the path 1.25 over ink. A frame of ink
  // round the middle tile, blank inside from 3.6 mm past each seam.
  GalvoKpassSeams::Lattice l;
  l.step = QSizeF(40, 40);
  l.min_col = l.min_row = 1;
  l.max_col = l.max_row = 3;
  l.half_field = 25;
  l.px_per_mm_x = l.px_per_mm_y = kPpm;
  const Picture pic = makePicture(QRectF(48, 52, 62, 62), [](double x, double y) {
    const bool outer = x >= 48.65 && x < 109.4 && y >= 51.9 && y < 113.7;
    const bool hole = x >= 63.6 && x < 97.4 && y >= 63.0 && y < 97.4;
    return outer && !hole ? 0.6 : 0.0;
  });
  const auto seams = GalvoKpassSeams::build({}, l, pic.images());
  EXPECT_NEAR(seams->usedVWalk(), 1.25, 1e-9);        // over ink, as before
  EXPECT_NEAR(seams->usedVBlankRange(), 5, 1e-9);     // in a blank strip
  // Beside the hole the left seam sits in it, all four cuts on one line, past
  // the frame's inner edge (x 63.6) and inside what the left tile reaches (65).
  for (int mm = 70; mm <= 90; mm += 5) {
    const int row = qRound(mm * kPpm);
    const double first = seams->verticalCut(0, row, 0);
    for (int p = 1; p < 4; p++) {
      EXPECT_NEAR(seams->verticalCut(0, row + p, p), first, 1e-4);
    }
    EXPECT_GT(first, 63.6);
    EXPECT_LE(first, 65 + 1e-6);
    // ... and the right seam likewise, on its own side
    const double right = seams->verticalCut(1, row, 0);
    EXPECT_LT(right, 97.4);
    EXPECT_GE(right, 95 - 1e-6);
  }
  // Every dot within its tile's field, and the frame's sides wholly their
  // neighbours': the middle tile is left a small share of the dots.
  long total = 0, middle = 0, outside = 0;
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      const int px = pic.rect.left() + x, py = pic.rect.top() + y;
      int col, row;
      seams->owner(px, py, &col, &row);
      total++;
      middle += col == 2 && row == 2;
      const double mx = (px + 0.5) / kPpm, my = (py + 0.5) / kPpm;
      outside += std::abs(mx - col * 40) > 25 || std::abs(my - row * 40) > 25;
    }
  }
  EXPECT_EQ(outside, 0);
  EXPECT_LT(middle * 20, total);  // under 5 %
}

// --- out to the field's edge, but only with nothing beyond the path ---------

namespace galvo_kpass_test {
/** Ink from the left up to `ends` mm past the seam at x 315, and `beyond(x)`. */
inline Picture pastTheSeam(double ends, const std::function<bool(double)>& beyond) {
  return makePicture(QRectF(230, 140, 150, 170), [=](double x, double y) {
    (void)y;
    return x < 315 + ends || beyond(x) ? 0.5 : 0.0;
  });
}
inline long dotsOwnedBy(const GalvoKpassSeams& seams, const Picture& pic, int want_col) {
  long n = 0;
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      int col, row;
      seams.owner(pic.rect.left() + x, pic.rect.top() + y, &col, &row);
      n += col == want_col;
    }
  }
  return n;
}
}  // namespace galvo_kpass_test

TEST(GalvoKpassSeamsTest, WithNothingBeyondThePathGoesToTheFieldsEdge) {
  using namespace galvo_kpass_test;
  // The picture ends 7 mm past the seam: further than the 6 mm asked, inside
  // the 10 mm the field reaches. Nothing lies beyond, so the neighbour on the
  // left has all of it and the tile on the right is left nothing.
  const Picture pic = pastTheSeam(7, [](double) { return false; });
  const auto seams = GalvoKpassSeams::build({}, lattice90(), pic.images());
  EXPECT_NEAR(seams->usedVBlankRange(), 6, 1e-9);  // what was asked, unchanged
  EXPECT_EQ(dotsOwnedBy(*seams, pic, 4), 0);
  for (int mm = 160; mm <= 290; mm += 26) {
    const int row = qRound(mm * kPpm);
    const double first = seams->verticalCut(0, row, 0);
    EXPECT_GT(first, 322.0);        // past the last of the ink
    EXPECT_LE(first, 325 + 1e-6);   // inside the left tile's field
    for (int p = 1; p < 4; p++) {
      EXPECT_NEAR(seams->verticalCut(0, row + p, p), first, 1e-4);
    }
  }
}

TEST(GalvoKpassSeamsTest, WithInkBeyondThePathKeepsToWhatWasAsked) {
  using namespace galvo_kpass_test;
  // The same, but something else lies further out (from 12 mm past the seam):
  // the blank between is past the asked 6 mm and has ink on both sides, so the
  // path does not go there.
  const Picture pic = pastTheSeam(7, [](double x) { return x >= 327; });
  const auto seams = GalvoKpassSeams::build({}, lattice90(), pic.images());
  for (int mm = 150; mm <= 300; mm += 10) {
    const int row = qRound(mm * kPpm);
    for (int p = 0; p < 4; p++) {
      const double cut = seams->verticalCut(0, row + p, p);
      EXPECT_LE(cut, 315 + 6 + 3.75 + 1e-6);   // asked walk and half the spread
      EXPECT_GE(cut, 315 - 6 - 3.75 - 1e-6);
    }
    // the path itself (the middle of the four cuts) within the asked walk
    const double mid = (seams->verticalCut(0, row, 0) + seams->verticalCut(0, row + 3, 3)) / 2;
    EXPECT_LE(std::abs(mid - 315), 6 + 1e-6);
  }
  EXPECT_GT(dotsOwnedBy(*seams, pic, 4), 0);
}


// --- a blend band around the cuts (Params::blend) ----------------------------

namespace galvo_kpass_test {

/** Two 90 mm tiles side by side, 40 % tone, the seam at x 315 and straight. */
inline GalvoKpassSeams::Params straightSeam() {
  GalvoKpassSeams::Params p;
  p.passes = 1;
  p.vseam_walk = 0;
  p.vseam_spread = 0;
  p.min_cost = false;
  return p;
}

}  // namespace galvo_kpass_test

TEST(GalvoKpassSeamsTest, ABlendBandMixesOwnersAlongItsCurve) {
  using namespace galvo_kpass_test;
  const Picture pic = makePicture(QRectF(290, 150, 50, 60),
                                  [](double, double) { return 0.4; });
  GalvoKpassSeams::Lattice two = lattice90();
  two.max_col = 4;
  two.max_row = 2;
  GalvoKpassSeams::Params params = straightSeam();
  params.vseam_blend = 4;
  params.blend_curve = GalvoKpassSeams::Params::BlendCurve::Linear;
  const auto seams = GalvoKpassSeams::build(params, two, pic.images());
  const auto plain = GalvoKpassSeams::build(straightSeam(), two, pic.images());
  EXPECT_DOUBLE_EQ(seams->verticalBlend(), 4);
  EXPECT_DOUBLE_EQ(seams->horizontalBlend(), 0);
  // per 1 mm bin across the band: dots, and how many went to the right tile
  long total[4] = {}, right[4] = {};
  long outside_moved = 0, differ_from_plain = 0;
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      const int px = pic.rect.left() + x, py = pic.rect.top() + y;
      const double mm = (px + 0.5) / kPpm;
      int c, r, c0, r0;
      seams->owner(px, py, &c, &r);
      plain->owner(px, py, &c0, &r0);
      differ_from_plain += c != c0;
      if (std::abs(mm - 315) >= 2) {
        outside_moved += c != c0;  // past the band the cut alone decides
        continue;
      }
      const int bin = qBound(0, int(std::floor(mm - 313)), 3);
      total[bin]++;
      right[bin] += c == 4;
    }
  }
  EXPECT_EQ(outside_moved, 0);
  EXPECT_GT(differ_from_plain, 0);
  for (int b = 0; b < 4; b++) {
    ASSERT_GT(total[b], 500);
    EXPECT_NEAR(double(right[b]) / total[b], (b + 0.5) / 4, 0.05) << "bin " << b;
  }
}

TEST(GalvoKpassSeamsTest, ABlendBandFitsTheFieldWithTheCut) {
  using namespace galvo_kpass_test;
  const Picture pic = stripPicture();
  const auto lattice = lattice90();  // 10 mm of field past each tile
  GalvoKpassSeams::Params params;
  params.vseam_blend = 8;
  params.hseam_blend = 4;
  const auto seams = GalvoKpassSeams::build(params, lattice, pic.images());
  // each axis's cut gets what is left once its own band has its half: 6 / 8 mm
  EXPECT_LE(seams->usedVWalk() + seams->usedVSpread() / 2, 6 + 1e-9);
  EXPECT_LE(seams->usedVBlankRange(), 6 + 1e-9);
  EXPECT_LE(qMax(seams->usedHWalk(), seams->usedHRange()) + seams->usedHSpread() / 2, 8 + 1e-9);
  EXPECT_LE(seams->usedHBlankRange(), 8 + 1e-9);
  // the horizontal seams keep what they asked for (range 6 + spread 1 fits 8)
  EXPECT_DOUBLE_EQ(seams->usedHRange(), 6);
  EXPECT_DOUBLE_EQ(seams->lattice().half_field, 55);
  long out_of_field = 0, dots = 0;
  for (int y = 0; y < pic.rect.height(); y++) {
    const uchar* line = pic.dots.constScanLine(y);
    for (int x = 0; x < pic.rect.width(); x++) {
      if (line[x] == 255) continue;
      const int px = pic.rect.left() + x, py = pic.rect.top() + y;
      int c, r;
      seams->owner(px, py, &c, &r);
      dots++;
      out_of_field += std::abs((px + 0.5) / kPpm - c * 90.0) > 55 ||
                      std::abs((py + 0.5) / kPpm - r * 90.0) > 55;
    }
  }
  EXPECT_GT(dots, 0);
  EXPECT_EQ(out_of_field, 0);
  EXPECT_LE(seams->reachX(), 10 + 1 / kPpm + 1e-9);
  EXPECT_LE(seams->reachY(), 10 + 1 / kPpm + 1e-9);
}

TEST(GalvoKpassSeamsTest, BlendCurvesHandOverWhatTheOtherSideGivesUp) {
  using Curve = GalvoKpassSeams::Params::BlendCurve;
  for (Curve c : {Curve::Linear, Curve::Simple, Curve::Granular, Curve::SuperGranular}) {
    EXPECT_DOUBLE_EQ(GalvoKpassSeams::farShare(c, 0), 0);
    // the two tiles' shares at mirrored points of the band add up to one
    for (double p : {0.05, 0.2, 0.4, 0.6, 0.8, 0.95}) {
      EXPECT_NEAR(GalvoKpassSeams::farShare(c, p) + GalvoKpassSeams::farShare(c, 1 - p), 1,
                  1e-9)
          << int(c) << " at " << p;
    }
  }
  EXPECT_DOUBLE_EQ(GalvoKpassSeams::farShare(Curve::Linear, 0.3), 0.3);
}
