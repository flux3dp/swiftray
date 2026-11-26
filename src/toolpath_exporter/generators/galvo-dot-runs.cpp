#include "galvo-dot-runs.h"

#include <QStringList>
#include <algorithm>
#include <cmath>

namespace GalvoDotRuns {

bool Settings::setTable(const std::vector<double>& idle,
                        const std::vector<double>& gain) {
  if (idle.empty() || idle.size() != gain.size()) {
    return false;
  }
  for (size_t i = 0; i < idle.size(); i++) {
    if (!std::isfinite(idle[i]) || !std::isfinite(gain[i]) || gain[i] < 0 ||
        (i > 0 && idle[i] <= idle[i - 1])) {
      return false;
    }
  }
  idle_ms = idle;
  gain_us = gain;
  return true;
}

double Settings::gain(double idle_us) const {
  if (idle_ms.empty() || idle_ms.size() != gain_us.size()) {
    return 0;
  }
  const double t = idle_us / 1000;
  // Nothing below the table's first idle time, its last value above the last.
  if (t < idle_ms.front()) {
    return 0;
  }
  if (t >= idle_ms.back()) {
    return gain_us.back();
  }
  const size_t hi =
      std::upper_bound(idle_ms.begin(), idle_ms.end(), t) - idle_ms.begin();
  const size_t lo = hi - 1;
  const double f = (t - idle_ms[lo]) / (idle_ms[hi] - idle_ms[lo]);
  return gain_us[lo] + (gain_us[hi] - gain_us[lo]) * f;
}

int Settings::maxWarmup(double dwell_us) const {
  if (!start_comp || dwell_us <= 0 || max_us <= 0) {
    return 0;
  }
  return int(std::ceil(max_us / dwell_us - 1e-9));
}

std::vector<double> parseList(const QString& text, bool* ok) {
  std::vector<double> out;
  bool good = !text.trimmed().isEmpty();
  if (good) {
    const QStringList parts = text.split(',');
    for (const QString& part : parts) {
      bool number = false;
      const double v = part.trimmed().toDouble(&number);
      if (!number || !std::isfinite(v)) {
        good = false;
        break;
      }
      out.push_back(v);
    }
  }
  if (ok) {
    *ok = good;
  }
  if (!good) {
    out.clear();
  }
  return out;
}

std::vector<int> pingpong(int n, int k) {
  std::vector<int> seq;
  if (n <= 0 || k <= 0) {
    return seq;
  }
  seq.reserve(k);
  // Walked away from the dot next to the first and written down backwards, so
  // the last pulse is the one beside where the run begins.
  int pos = n > 1 ? 1 : 0;
  int dir = 1;
  while (int(seq.size()) < k) {
    seq.push_back(pos);
    const int next = pos + dir;
    if (next < 0 || next >= n) {
      dir = -dir;  // an end takes two pulses running
    } else {
      pos = next;
    }
  }
  std::reverse(seq.begin(), seq.end());
  return seq;
}

std::vector<std::pair<int, int>> splitRuns(const std::vector<int>& sites,
                                           double step_mm, double gap_mm) {
  std::vector<std::pair<int, int>> runs;
  if (sites.empty()) {
    return runs;
  }
  // In whole sites, so a gap of exactly `gap_mm` falls the same side however
  // the pitch rounds: it does not part a run, one site more does.
  const int max_gap = step_mm > 0
                          ? std::max(1, int(std::floor(gap_mm / step_mm + 1e-6)))
                          : 1;
  int first = 0;
  for (int i = 1; i < int(sites.size()); i++) {
    if (sites[i] - sites[i - 1] > max_gap) {
      runs.emplace_back(first, i);
      first = i;
    }
  }
  runs.emplace_back(first, int(sites.size()));
  return runs;
}

RunEnd planEnd(const Settings& s, int n, double dwell_us,
               double off_delay_us) {
  RunEnd end;
  end.fired = std::max(0, n);
  if (n <= 0) {
    return end;
  }
  if (n >= s.end_skip_min_run) {
    // Long: the afterglow marks the last dots. One is always fired.
    end.visited = std::max(0, std::min(s.end_skip_dots, n - 1));
    end.fired = n - end.visited;
    end.visit_us = s.end_skip_visit_us > 0 ? s.end_skip_visit_us : dwell_us;
    return end;
  }
  if (s.short_run_off_factor > 0) {
    end.hold_us =
        std::max(0.0, s.short_run_off_factor * dwell_us - off_delay_us);
  }
  return end;
}

void Deficit::reset() {
  owed_known_ = false;
  owed_us_ = 0;
  idle_known_ = false;
  idle_us_ = 0;
  fired_ = false;
}

double Deficit::jump(double us, bool real, double off_delay_us) {
  if (real && fired_) {
    us += off_delay_us;
  }
  fired_ = false;
  if (idle_known_) {
    idle_us_ += us;
  }
  return us;
}

void Deficit::wait(double us) {
  if (idle_known_) {
    idle_us_ += us;
  }
}

void Deficit::pulses(int n, double us) {
  if (n <= 0) {
    return;
  }
  idle_known_ = true;
  idle_us_ = 0;
  fired_ = true;
  if (owed_known_) {
    owed_us_ = std::max(0.0, owed_us_ - n * us);
  }
}

int Deficit::startRun(const Settings& s, bool position_known,
                      double approach_us, bool real, double off_delay_us,
                      double dwell_us) {
  if (!owed_known_ || !idle_known_ || !position_known) {
    owed_us_ = s.max_us;
  } else {
    const double idle =
        idle_us_ + approach_us + (real && fired_ ? off_delay_us : 0);
    owed_us_ = std::min(s.max_us, owed_us_ + s.gain(idle));
  }
  owed_us_ = std::max(0.0, owed_us_);
  owed_known_ = true;
  if (!s.start_comp || dwell_us <= 0) {
    return 0;
  }
  return int(std::ceil(owed_us_ / dwell_us - 1e-9));
}

}  // namespace GalvoDotRuns
