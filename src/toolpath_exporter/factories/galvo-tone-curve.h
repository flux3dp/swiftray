#pragma once

#include <QString>
#include <vector>

/**
 * Where a dithered image's grey lands as dot density on the galvo path: the
 * "tone curve" (galvo_tone_curve). Worked out apart from the exporter so it
 * can be tested without one.
 *
 * Dot density is not darkness on a CO2 glass tube: sparse dots hardly mark
 * and dense ones run together, so a density that simply follows the grey
 * leaves the light tones blank and the dark ones all alike. The curve is a
 * table of `grey:density` points -- grey 0 (black) .. 255 (white) ascending,
 * density 0 .. 1 of the sites that get a dot -- linear between its points
 * and held at the end values outside them.
 *
 * `linear` is no table at all: density = 1 - grey / 255, what the dither did
 * before there was a curve.
 */
class GalvoToneCurve {
 public:
  /**
   * The table the machine tests used: measured on HEXA G, playground test127,
   * with the start and end handling of dot runs on (GalvoDotRuns).
   */
  static const char* measuredTable();

  /** Linear. */
  GalvoToneCurve() = default;
  static GalvoToneCurve linear() { return GalvoToneCurve(); }
  /** measuredTable(), parsed. */
  static GalvoToneCurve measured();

  /**
   * Read `grey:density,grey:density,...`; `linear` or nothing at all is the
   * linear curve. Refused, leaving `curve` as it was, when an entry is not two
   * numbers, a grey is outside 0 .. 255 or not above the one before it, or a
   * density is outside 0 .. 1.
   */
  static bool parse(const QString& text, GalvoToneCurve* curve);

  bool isLinear() const { return grey_.empty(); }
  /** Density, 0 .. 1, for a grey of 0 (black) .. 255 (white). */
  double density(double grey) const;
  int points() const { return int(grey_.size()); }

 private:
  std::vector<double> grey_;
  std::vector<double> density_;
};
