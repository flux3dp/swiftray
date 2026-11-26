#pragma once

#include <QString>
#include <utility>
#include <vector>

/**
 * How the dots of a dithered image are started and ended on a CO2 glass tube
 * (HEXA G), worked out apart from the list writer so it can be tested without
 * one. The reference is the Python the machine tests ran, itemfour.py's run()
 * and pingpong(); the numbers are the 80 us ones those tests settled on.
 *
 * A *run* is the dots of one scan line with no gap wider than `run_gap_mm`
 * between neighbours. Two things go wrong at its ends:
 *
 *  - after about a millisecond without pulses the tube's first dots do not
 *    mark. The time it has been idle is turned into laser-on time it is *owed*
 *    (a table, linear between its points), and that much is fired as warm-up
 *    pulses on the run's own dots before the run;
 *  - after its last pulse the tube keeps glowing. A long run leaves its last
 *    few dots to that afterglow -- they are visited, not fired -- and a short
 *    one holds the beam on its last dot until the glow is over.
 */
namespace GalvoDotRuns {

struct Settings {
  /** Warm-up pulses before a run (galvo_start_comp). */
  bool start_comp = true;
  /** The table: laser-on time owed, us, after each idle time, ms. Ascending. */
  std::vector<double> idle_ms = {0.9, 1.4, 2.4, 5.4, 20.0};
  std::vector<double> gain_us = {0, 240, 320, 400, 400};
  /** Cap of what is owed, us; also what a list's first run owes. */
  double max_us = 480;
  /** A run of at least `end_skip_min_run` dots visits its last this-many. */
  int end_skip_dots = 3;
  int end_skip_min_run = 20;
  /**
   * How long the beam stands on a dot it only visits, us; 0 for the dot's own
   * dwell, so a visited dot keeps a fired dot's rhythm (the card adds its jump
   * delay to both). The machine tests up to test130 stood 40 us whatever the
   * dwell, a number nobody chose with care.
   */
  double end_skip_visit_us = 0;
  /**
   * A shorter run holds on its last dot until the gate has been closed this
   * many dwells; the laser off delay is part of that time already.
   */
  double short_run_off_factor = 5;
  /** mm. A gap between two dots of a line wider than this parts two runs. */
  double run_gap_mm = 0.5;

  /** False when none of the three is on: dots go out as they always did. */
  bool active() const {
    return start_comp || end_skip_dots > 0 || short_run_off_factor > 0;
  }
  /**
   * Replace the table. Refused, leaving it as it was, unless the two lists
   * have one length, at least one entry, and the idle times strictly ascend.
   */
  bool setTable(const std::vector<double>& idle, const std::vector<double>& gain);
  /** What `idle_us` without pulses adds to what is owed, us. */
  double gain(double idle_us) const;
  /** The most warm-up pulses a run of dots `dwell_us` long can be given. */
  int maxWarmup(double dwell_us) const;
};

/** "0.9,1.4, 2.4" -> numbers. `ok` is false on an empty or malformed list. */
std::vector<double> parseList(const QString& text, bool* ok);

/**
 * The dots, by index into the run, that `k` warm-up pulses land on: a walk
 * back and forth over the run's `n` dots that ends next to dot 0, so the run
 * itself starts with a jump of one pitch. n = 4, k = 10 gives (one-based)
 * 3 2 1 1 2 3 4 4 3 2. A run of one dot takes them all on that dot.
 */
std::vector<int> pingpong(int n, int k);

/**
 * Cut the sites of one line (in sweep order, strictly increasing) into runs.
 * Each pair is [first, one past last) as indices into `sites`.
 */
std::vector<std::pair<int, int>> splitRuns(const std::vector<int>& sites,
                                           double step_mm, double gap_mm);

/** What becomes of a run's `n` dots at its end. */
struct RunEnd {
  /** The first this-many dots are fired. */
  int fired = 0;
  /** The rest are jumped to and waited on `visit_us` each. */
  int visited = 0;
  double visit_us = 0;
  /** A wait on the last dot after it, us; 0 for none. */
  double hold_us = 0;
};
RunEnd planEnd(const Settings& s, int n, double dwell_us, double off_delay_us);

/**
 * The bookkeeping of one list: how long the tube has been idle and how much
 * laser-on time it is owed. Times in us.
 */
class Deficit {
 public:
  /** A list starts: nothing is known, and its first run will owe the cap. */
  void reset();
  /**
   * A jump that takes `us` (travel and jump delay). The card adds the laser
   * off delay when the jump follows a pulse and really moves the beam
   * (`real`, more than a pitch and a half); returns what was counted.
   */
  double jump(double us, bool real, double off_delay_us);
  void wait(double us);
  /** One pulse of `us`: the idle time starts over and `us` comes off the debt. */
  void pulse(double us) { pulses(1, us); }
  void pulses(int n, double us);
  /**
   * A run is about to start with a jump that takes `approach_us` to its first
   * dot. Settles what is owed and returns the warm-up pulses of `dwell_us` to
   * fire first -- 0 when the compensation is off, the debt is kept all the same.
   * `position_known` is false when the list has not placed the beam yet.
   */
  int startRun(const Settings& s, bool position_known, double approach_us,
               bool real, double off_delay_us, double dwell_us);

  bool owed_known() const { return owed_known_; }
  double owed() const { return owed_us_; }
  bool idle_known() const { return idle_known_; }
  double idle() const { return idle_us_; }

 private:
  bool owed_known_ = false;
  double owed_us_ = 0;
  bool idle_known_ = false;
  double idle_us_ = 0;
  /** The last thing the beam did was a pulse: no jump since. */
  bool fired_ = false;
};

}  // namespace GalvoDotRuns
