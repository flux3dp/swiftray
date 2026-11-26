#include "galvo-tone-curve.h"

#include <QStringList>
#include <algorithm>

const char* GalvoToneCurve::measuredTable() {
  return "0:0.935,16:0.917,32:0.874,48:0.825,64:0.733,80:0.636,96:0.608,"
         "112:0.543,128:0.506,144:0.455,160:0.318,176:0.152,192:0.060,"
         "208:0.031,224:0.018,240:0.008,248:0.004,252:0.002,254:0.001,"
         "255:0.000";
}

GalvoToneCurve GalvoToneCurve::measured() {
  GalvoToneCurve curve;
  parse(QString::fromLatin1(measuredTable()), &curve);
  return curve;
}

bool GalvoToneCurve::parse(const QString& text, GalvoToneCurve* curve) {
  const QString trimmed = text.trimmed();
  if (trimmed.isEmpty() ||
      trimmed.compare(QLatin1String("linear"), Qt::CaseInsensitive) == 0) {
    *curve = GalvoToneCurve();
    return true;
  }
  std::vector<double> grey;
  std::vector<double> density;
  for (const QString& entry : trimmed.split(',')) {
    const QStringList pair = entry.split(':');
    if (pair.size() != 2) {
      return false;
    }
    bool grey_ok = false;
    bool density_ok = false;
    const double g = pair[0].trimmed().toDouble(&grey_ok);
    const double d = pair[1].trimmed().toDouble(&density_ok);
    // written so that a NaN fails too
    if (!grey_ok || !density_ok || !(g >= 0 && g <= 255) ||
        !(d >= 0 && d <= 1) || (!grey.empty() && !(g > grey.back()))) {
      return false;
    }
    grey.push_back(g);
    density.push_back(d);
  }
  curve->grey_ = grey;
  curve->density_ = density;
  return true;
}

double GalvoToneCurve::density(double grey) const {
  if (grey_.empty()) {
    return std::min(1.0, std::max(0.0, 1 - grey / 255.0));
  }
  if (grey <= grey_.front()) {
    return density_.front();
  }
  if (grey >= grey_.back()) {
    return density_.back();
  }
  // the first point above `grey`; the one before it is at or below
  const size_t i =
      std::upper_bound(grey_.begin(), grey_.end(), grey) - grey_.begin();
  const double t = (grey - grey_[i - 1]) / (grey_[i] - grey_[i - 1]);
  return density_[i - 1] + (density_[i] - density_[i - 1]) * t;
}
