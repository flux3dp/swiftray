#pragma once

#include <QPointF>
#include <QRectF>
#include <optional>

/**
 * How the gantry reaches a galvo park so that it always stands where it would
 * after moving +Y and then +X, whatever it did before.
 *
 * Backlash only shows when an axis turns round. So an axis backs off first --
 * to `ax` / `ay`, short of the park -- only when the move to the park would
 * run that axis in the minus direction. Coming from a park the gantry reached
 * the same way (`from`), an axis that does not move, or moves plus, is already
 * taken up and goes straight there: a row of parks left to right needs nothing,
 * and neither does the step down to the next row in Y. With `from` unknown (the
 * first park, or anything else moved the gantry meanwhile) both axes back off.
 *
 * An axis whose distance is zero is left alone, and so is one whose approach
 * point would sit within `clearance` of the low end of the travel, where the
 * gantry rebounds.
 */
struct GalvoApproach {
  bool back_x = false;
  bool back_y = false;
  double ax = 0;
  double ay = 0;
};

inline GalvoApproach planGalvoApproach(const QPointF& park,
                                       const std::optional<QPointF>& from,
                                       double backlash_x, double backlash_y,
                                       const QRectF& travel, double clearance,
                                       double epsilon) {
  GalvoApproach a;
  a.ax = qMax(travel.left() + clearance, park.x() - backlash_x);
  a.ay = qMax(travel.top() + clearance, park.y() - backlash_y);
  const bool minus_x = !from || park.x() < from->x() - epsilon;
  const bool minus_y = !from || park.y() < from->y() - epsilon;
  a.back_x = backlash_x > 0 && minus_x && a.ax < park.x() - epsilon;
  a.back_y = backlash_y > 0 && minus_y && a.ay < park.y() - epsilon;
  return a;
}
