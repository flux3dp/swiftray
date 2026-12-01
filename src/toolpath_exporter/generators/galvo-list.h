#pragma once

#include <QPointF>
#include <QRectF>
#include <QtGlobal>
#include <climits>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <vector>

#include "galvo-dot-runs.h"
#include "galvo-field-correction.h"

class FCodeGenerator;

/**
 * Galvo (BSL) list emission for HEXA II, per HX2_GALVO_PROTOCOL.md §19.
 *
 * Everything handed to the galvo board travels in the FLUX fcode container as a
 * run of command byte 23, each carrying one record:
 *
 *     uint16 LE opcode | uint8 paramCount | paramCount x float64 LE
 *
 * The opcode table is the simulator's (§4.2); FLUX extensions start at 0x20.
 * Opcodes 17/18 are deliberately absent -- the protocol forbids them.
 */
enum class GalvoOp : uint16_t {
  JUMP_ABS = 1,            // x, y
  JUMP_REL = 2,            // dx, dy
  MARK_ABS = 3,            // x, y
  MARK_REL = 4,            // dx, dy
  LASER_ON = 5,            // period(us) -- this is a dot
  LONG_DELAY = 6,          // delay(us)
  SET_JUMP_SPEED = 7,      // mm/s
  SET_MARK_SPEED = 8,      // mm/s
  SET_LASER_DELAYS = 9,    // on(us), off(us)  -- may be negative
  SET_SCANNER_DELAYS = 10, // mark(us), polygon(us)
  SET_LASER_POWER = 11,    // 0-100
  SET_LASER_PULSES = 12,   // period(us), pulseLength(us), mopaPulse(ns)
  SET_STANDBY = 13,        // period(us), width(us)
  ENABLE_LASER = 14,       // moDelay(us)
  DISABLE_LASER = 15,      // moDelay(us)
  SET_WOBBLE = 16,         // transversal, longitudinal, space, mode
  SET_END_OF_LIST = 19,    // estimated list run time (ms) -- see §20.1
  // FLUX extensions (0x20 and up; 0x14-0x1F stay reserved for the simulator)
  AXIS_MOVE = 0x21,        // A axis only; Z never reaches the galvo board
  SET_IO = 0x22,           // mask, value
  SET_DOT_JITTER = 0x23,   // on, amplitude(mm): bsl moves every PACKED_DOTS dot after it
};

/** lcs_set_wobble_mode()'s mode argument. */
enum class GalvoWobbleMode : int {
  DISABLE = -1,
  WHEEL = 0,
};

/**
 * The parameter set a list's prologue carries. The speeds, delays, power and
 * pulses are re-sent at the head of every list (§19.3: a list stands on its
 * own, there is no state replay on the bsl side to lean on). The laser itself is
 * the exception since 2026-11-10: ENABLE_LASER goes out once, in a block's first
 * list, and DISABLE_LASER once, in its last -- the MO of a Mopa head takes
 * `mo_delay_us` to come up, and cycling it at every list boundary cost that wait
 * per list and left the first dots of each list weak. bsl no longer frames lists
 * with disable_laser of its own, so the state carries across the lists of a
 * block.
 */
struct GalvoParams {
  // --- written into the prologue -------------------------------------------
  double jump_speed_mm_s = 7000;
  double mark_speed_mm_s = 1000;
  double laser_on_delay_us = -680;
  double laser_off_delay_us = 200;
  double scanner_mark_delay_us = 100;
  double scanner_polygon_delay_us = 50;
  double power_pct = 0;
  // opcode 12, all three of them. The third is a real Mopa pulse width in ns
  // (lcsApi.h:1133, range 1..65535), not the flag the simulator's 2-parameter
  // definition made it look like -- see the change notice at the head of §19.
  double pulse_period_us = 31.25;  // 32 kHz
  double pulse_length_us = 0;
  double mopa_pulse_ns = 1;
  // CO2 heads have no separate power input: the duty cycle is the power, so
  // pulse_length_us is derived from power_pct and re-sent whenever power moves.
  // Mopa heads carry their own width and are set once per layer.
  bool derive_pulse_from_power = true;
  // Standby ("pre ionization") train. bsl only calls set_standby_list when a
  // file asks for it, so leaving this out means the board is never told at all.
  // CO2 only: pre-ionization is a CO2 notion, and the code this replaces was
  // guarded by if (!isMopaHead()).
  bool emit_standby = true;
  double standby_period_us = 100;
  // set_standby_list takes this as a uint32_t (lcsApi.h:1116), so it is rounded
  // to a whole microsecond and floored at 1 -- anything under 0.5 would reach
  // the SDK as 0, outside its documented 0.021~1365 range.
  double standby_width_us = 1;
  // ENABLE_LASER's one parameter: the MO delay in us, how long the card waits
  // after switching the laser's master oscillator on before the list goes on.
  // Emitted once per block (see above). 8 ms is the industry figure for a Mopa
  // source; on the factory EVT head 5 ms still missed a few dots and 10 ms was
  // complete. A CO2 head has no MO and ignores it.
  double mo_delay_us = 8000;
  // LONG_DELAY right after ENABLE_LASER in a block's first list. After the
  // gantry move that parks the head, the first list marks visibly weaker (2/3
  // of the darkness of the lists after it, test8 2026-11-03) unless something
  // waits about this long before marking; a sleep before the list cured it as
  // well as a delay inside it, so it is the time since arriving that matters.
  // 0 = none.
  double block_start_delay_us = 150000;
  // Wobble is only emitted when the mode is not DISABLE.
  GalvoWobbleMode wobble_mode = GalvoWobbleMode::DISABLE;
  double wobble_transversal_mm = 0;
  double wobble_longitudinal_mm = 0;
  double wobble_space_mm = 0;

  // Pre-distortion of every field coordinate written (galvo-field-correction.h).
  // Null or disabled: coordinates go out as computed. Shared because the params
  // are copied per layer and the table does not change within a job.
  std::shared_ptr<const GalvoFieldCorrection> field_correction;
  // With a correction, the longest straight piece a mark or a packed dot record
  // may span, mm: the correction bends lines, and a chord this long strays
  // from the bent line by curvature x L^2 / 8, about 3 um on the measured field.
  static constexpr double kCorrectedPieceMm = 4;

  // --- time estimation only, never emitted ---------------------------------
  // Multiplier for the extra path length wobble adds. 1 when wobble is off.
  double wobble_k = 1;
  // Non-zero switches marking to dotting: jump to the point, then LASER_ON.
  double dotting_time_us = 0;

  // The delay-mode window, as bsl hands it to the card. set_delay_mode is a
  // CONTROL instruction with no LIST form (§16-C), so it is called once per job
  // and no list can ask for anything else. These are the card's own numbers,
  // and what §14 requires this estimate to use.
  static constexpr double kJumpDelayMinUs = 200;
  static constexpr double kJumpDelayMaxUs = 400;
  // The jump length at which the delay reaches its maximum, in mm.
  static constexpr double kJumpDelayLimitMm = 10;
  // The window the job runs with. A job may ask the player for another one in
  // its metadata (GALVO_OPTICS.jumpDelay, written by the exporter when
  // galvo_jump_delay_* is sent); the estimate then has to follow it.
  double jump_delay_min_us = kJumpDelayMinUs;
  double jump_delay_max_us = kJumpDelayMaxUs;
  double jump_delay_limit_mm = kJumpDelayLimitMm;

  // --- dithered-image dots on a CO2 tube -----------------------------------
  // How a run of dots is started and ended (galvo-dot-runs.h). Only the dot
  // runs a caller opens for it are touched: beginDotRun()'s `image_dots`.
  GalvoDotRuns::Settings dot_runs;
  // LONG_DELAY after the last of those dots in a list, before the list ends:
  // without it a list's last run comes out weak (test120). 0 = none.
  double list_end_wait_us = 2000;
  // mm. Every dot of the list moves by its own offset, uniform in +/- this on
  // x and on y, worked out by bsl from the dot's nominal place when it expands
  // the packed records (SET_DOT_JITTER, sent in every list's prologue): the
  // file keeps the dots on their grid, so packing still applies. 0 = off.
  // Breaks up the lattice a fine Mopa spot otherwise lays bare at a seam.
  double dot_jitter_mm = 0;

  /**
   * §14's jump delay, for a jump of `distance_mm`.
   *
   * bsl enables the variable window (set_delay_mode's VarPoly is true), so the
   * delay is not the flat mean it was taken for: it rises with the jump from
   * the minimum to the maximum and saturates at the length limit. That matters
   * most where the jumps are short and many -- a stitched raster hops a tooth's
   * width at a time, a few millimetres, which the window charges near its floor
   * rather than its middle.
   */
  double jump_delay_ms(double distance_mm) const {
    const double reach =
        qBound(0.0, distance_mm / jump_delay_limit_mm, 1.0);
    return (jump_delay_min_us +
            (jump_delay_max_us - jump_delay_min_us) * reach) /
           1000;
  }
  double laser_delay_ms() const {
    return (laser_off_delay_us - laser_on_delay_us) / 1000;
  }
  /**
   * What one LASER_ON dot costs on the card: its dwell, plus the laser off
   * delay, which the card waits out after every dot (HEXA G Mopa, 2026-12-01:
   * the same job ran visibly faster with the off delay at 50 us than at 200,
   * and at 200 its dots took dwell + ~250 us against the dwell + ~35 this
   * model charged before). The negative on delay costs nothing here.
   */
  double dot_ms(double dwell_us) const {
    return (dwell_us + qMax(0.0, laser_off_delay_us)) / 1000;
  }

  /** opcode 12's param[1] for the current power, on a head that derives it. */
  double effective_pulse_length_us() const {
    return derive_pulse_from_power
               ? qMax(0.021, pulse_period_us * power_pct / 100)
               : pulse_length_us;
  }
};

/**
 * Builds the galvo command stream for one job.
 *
 * Coordinates arrive in machine mm (bed-aligned, the same frame the gantry
 * commands use) and leave as field-local mm relative to the block's lens centre
 * -- §3 moves that conversion to swiftray. Mirroring is not applied here; it
 * belongs at the SDK boundary (§18.6), so what lands in the file stays
 * bed-aligned.
 *
 * Lifecycle:
 *
 *     beginBlock(centre)      // gantry is already parked there
 *       beginList()           // prologue; the block's first list adds ENABLE_LASER
 *       ... moveTo / setLaserOn ...
 *       endList()             // SET_END_OF_LIST(ms)
 *     endBlock()              // closes the last list with DISABLE_LASER first
 */
class GalvoListWriter {
 public:
  explicit GalvoListWriter(FCodeGenerator* gen) : gen_(gen) {}

  GalvoParams& params() { return params_; }
  const GalvoParams& params() const { return params_; }

  /**
   * Open a galvo block centred on `field_centre_mm` (machine mm). Everything
   * emitted until endBlock() is expressed relative to that point.
   *
   * `on_first_record` runs immediately before the block's first record, so the
   * caller can park the gantry there. Deferring it means a block that turns out
   * to hold nothing costs no head travel at all -- which is most of them once a
   * sparse drawing is tiled across a large bed.
   */
  void beginBlock(const QPointF& field_centre_mm,
                  double half_field_mm,
                  std::function<void()> on_first_record = {});
  void endBlock();
  /**
   * False while `on_first_record` runs: the gantry commands it writes must reach
   * the generator instead of being folded back into the galvo list.
   */
  bool in_block() const { return in_block_ && !running_block_start_; }
  /** True once the block has actually written something. */
  bool block_started() const { return block_started_; }
  bool list_open() const { return list_open_; }

  /**
   * Arm a list. The §19.3 prologue is written when the first geometry command
   * arrives, so a block that turns out to be empty costs nothing; either way the
   * prologue is the first thing in the list.
   */
  void beginList();
  /**
   * Close a list: SET_END_OF_LIST(estimated ms), preceded by DISABLE_LASER(0)
   * when `closing_block` -- endBlock() is the one caller that passes it, so the
   * laser stays enabled across the lists of a block. Does nothing when the armed
   * list never received any geometry.
   */
  void endList(bool closing_block = false);

  /**
   * Hold the beam where it stands for `us` before whatever comes next, as a
   * LONG_DELAY in the list. For a CO2 tube, whose output trails the gate: a
   * jump made straight after a dot drags what is still coming out along the
   * way. Closes the packed record being built, since the wait falls between
   * two dots. Does nothing unless a list is open and the board has a position
   * in it -- across a list boundary there is no jump to wait before.
   */
  void dwell(double us);

  /**
   * A wait in the middle of a block, seconds: the laser is switched off, an
   * fcode sleep follows the list, and the next list switches the laser back on.
   * Longer than a LONG_DELAY is meant for, and the card is idle for it. Does
   * nothing in a block that has not written anything yet -- there is nothing
   * to wait after. A list is left armed, as before the call.
   */
  void pause(double seconds);

  /**
   * Restrict emission to `rect` (machine mm). Segments are clipped against it,
   * so a path crossing the edge is cut rather than dropped. An empty rect
   * clears the restriction.
   */
  void set_clip_rect(const QRectF& rect_mm) { clip_rect_ = rect_mm; }
  void clear_clip_rect() { clip_rect_ = QRectF(); }
  QRectF clip_rect() const { return clip_rect_; }

  /** Laser on -> subsequent moves mark (or dot); off -> they are travels. */
  void set_laser_on(bool on) { laser_on_ = on; }
  bool laser_on() const { return laser_on_; }

  /** Both take effect immediately, mid-list if need be (§5). */
  void set_mark_speed(double mm_s);
  /** On a CO2 head this also re-sends SET_LASER_PULSES, which carries the duty. */
  void set_power(double pct);

  /**
   * Whether the dots from here on take params().dot_jitter_mm (on unless
   * switched off). For marks that have to land where they are put -- the seam
   * ticks -- around a picture that is jittered: off before them, on after.
   * Mid-list it sends SET_DOT_JITTER at once; a list that opens while it is off
   * sends nothing, bsl having switched it off at the list's start.
   */
  void setDotJitterActive(bool active);

  /** Move to `x_mm`, `y_mm` in machine mm. NaN keeps that axis. */
  void moveTo(double x_mm, double y_mm);

  /**
   * A dot run: one unidirectional sweep along a fixed step, written as packed
   * records (opcode 0x20) rather than a JUMP_ABS + LASER_ON pair per dot.
   * See docs/galvo-packed-dots.md; this is the only way dots reach a galvo file.
   *
   * `base_mm` is site 0 of the sweep and `step_mm` the displacement per site,
   * which between them carry the axis, the direction and the pitch. The caller
   * contributes nothing but "this site is dark": every limit, record boundary,
   * list boundary and the whole time estimate are settled here, because this is
   * where the list state is.
   *
   * `image_dots` says the sweep is a line of a dithered image. Those get the
   * start and end handling of params().dot_runs when any of it is on: the line
   * is held back until endDotRun() (or a dwell()), cut into runs, and each run
   * goes out with its warm-up pulses and its visited-only dots written one by
   * one around a packed body. They are also what the list-end wait waits for.
   */
  void beginDotRun(const QPointF& base_mm,
                   const QPointF& step_mm,
                   double dwell_us,
                   bool image_dots = false);
  /** One dot, at `base_mm + site * step_mm`. Sites must strictly increase. */
  void dotAt(int site);
  void endDotRun();

  /**
   * Records this list can still take before it reaches its cap, counted the way
   * the board counts them -- expanded. INT_MAX when there is no cap.
   */
  int remainingListCapacity() const;
  /**
   * Bring the mirrors back to the middle of the field before the list closes,
   * so the galvo is left centred rather than wherever the last mark happened to
   * end. Not clipped -- the block owns its own centre by construction -- and
   * does nothing if the block never wrote anything.
   */
  void returnToCentre();

  /** Estimated run time of the list being built, in ms (§14). */
  double list_time_ms() const { return list_time_ms_; }
  /** Galvo distance covered since beginBlock(), for the travel_dist metadata. */
  double block_distance_mm() const { return block_distance_mm_; }

  /** Number of records written into the list being built. */
  int list_command_count() const { return list_command_count_; }
  /**
   * Split the current list after this many records (0 = never). The protocol
   * sets no upper bound (§19.7) and bsl no longer splits on its own (§20.2), so
   * this is off unless a machine profile asks for it.
   */
  void set_max_commands_per_list(int n) { max_commands_per_list_ = n; }
  /** Field-local points that fell outside +/- half_field, counted for the
   *  whole job (never reset; take differences to scope it). */
  int out_of_field_count() const { return out_of_field_count_; }

 private:
  void emit(GalvoOp op, std::initializer_list<double> params);
  /** Write the prologue if the armed list has not started yet. */
  void ensureListOpen();
  /** Write the prologue of the armed list. ensureListOpen() is the entry point. */
  void openList();
  /** Run the block-start callback, once per block. */
  void ensureBlockStarted();
  /** Move the board to `p` (machine mm) with a jump, if it is not there. */
  void jumpTo(const QPointF& p);
  void markTo(const QPointF& p);
  /**
   * Close the list and open the next if this one has reached its cap. Called
   * after every piece of geometry, a dot as much as a mark -- a dithered image
   * and a stitched band are where the records actually pile up.
   */
  void splitIfFull();
  void emitPulses();
  /**
   * Field-local coordinates of `p` as written to the file: pre-distorted when a
   * field correction is set, and counted if `p` falls outside the field.
   */
  QPointF toField(const QPointF& p);
  /** The same conversion without the counting, for a record's own header. */
  QPointF fieldLocal(const QPointF& p) const { return corrected(p - field_centre_); }
  QPointF corrected(const QPointF& local) const {
    return params_.field_correction ? params_.field_correction->predistort(local) : local;
  }
  bool correcting() const { return params_.field_correction && params_.field_correction->enabled(); }
  /** One straight mark, written as pieces short enough for the correction to bend. */
  void markPieces(const QPointF& p);
  /** Add the dot at `site`, which is at `p`, to the packed record being built. */
  void packDot(int site, const QPointF& p);
  /** Whether the run that is open gets the start and end handling. */
  bool handlingRuns() const { return run_image_dots_ && params_.dot_runs.active(); }
  /** Write the line held back in run_sites_, run by run. */
  void flushDotRuns();
  /** One run of a held-back line: `n` sites of the open sweep, in order. */
  void writeHandledRun(const int* sites, int n);
  /**
   * A jump to `p` for a dot written on its own. Unlike jumpTo() it is written
   * even when the beam already stands there: the card pays its jump delay for
   * it, which is what keeps two pulses on one dot apart.
   */
  void jumpForDot(const QPointF& p);
  /** JUMP_ABS + LASER_ON, one dot written out. */
  void writeDot(const QPointF& p, double us);
  /** The list-end wait, if a dot of an image has been written since the last. */
  void writeListEndWait();
  /** Stage a fresh packed record whose first site is `site`. */
  void openDotRecord(int site);
  /**
   * Write the staged record, if it holds anything. Deliberately does not split
   * the list: the callers that need a split ask for one, which keeps this
   * callable from endList() without recursing back into it.
   */
  void closeDotRecord();
  /**
   * Liang-Barsky clip of p0->p1 against clip_rect_. Returns false when the
   * segment lies entirely outside; otherwise p0/p1 are moved to the crossings.
   */
  bool clipSegment(QPointF& p0, QPointF& p1) const;

  FCodeGenerator* gen_ = nullptr;
  GalvoParams params_;

  bool in_block_ = false;
  bool block_started_ = false;
  bool running_block_start_ = false;
  std::function<void()> on_block_start_;
  bool list_armed_ = false;
  bool list_open_ = false;
  // SET_DOT_JITTER: wanted for the dots now (setDotJitterActive), and what
  // the open list has told bsl.
  bool dot_jitter_active_ = true;
  bool dot_jitter_sent_ = false;
  // ENABLE_LASER has gone out in this block and DISABLE_LASER has not yet.
  bool block_laser_enabled_ = false;
  // pause() switched the laser off mid-block; the next list switches it on.
  bool enable_pending_ = false;
  // splitIfFull() found the list full; the split happens when the next command
  // needs the list, so a block never ends on an armed list that holds nothing.
  bool split_pending_ = false;
  QPointF field_centre_;
  double half_field_mm_ = 55;
  QRectF clip_rect_;

  // Logical head position in machine mm: where the toolpath thinks it is,
  // whether or not anything was emitted for the last move.
  QPointF cur_;
  bool cur_valid_ = false;
  // Board position in machine mm: where the last emitted command left it.
  QPointF emitted_;
  bool emitted_valid_ = false;
  bool laser_on_ = false;

  double list_time_ms_ = 0;
  double block_distance_mm_ = 0;
  int list_command_count_ = 0;
  int max_commands_per_list_ = 0;
  int out_of_field_count_ = 0;

  // Packed dot runs. A record's parameter count is a uint8, so seven header
  // doubles leave 248 mask slots, i.e. 15872 sites -- 201 mm at 2000 DPI, which
  // is longer than any field. The staging buffer is that size and fixed: the
  // run is encoded as it is walked, so a mask is never built larger than what
  // gets written.
  static constexpr int kPackedDotSlots = 248;
  static constexpr int kPackedDotMaxSites = kPackedDotSlots * 64;
  // Where a fresh 60-byte record becomes cheaper than the zeros it would
  // replace. The jump-delay limit caps it further on a coarse pitch.
  static constexpr int kPackedDotGapCeiling = 480;

  bool run_open_ = false;
  QPointF run_base_;
  QPointF run_step_;
  double run_step_len_ = 0;
  double run_dwell_us_ = 0;
  int run_max_zero_gap_ = 0;
  // Longest record in sites: kPackedDotMaxSites, or what kCorrectedPieceMm
  // allows when a correction bends the run (a record is a straight line of sites).
  int run_max_sites_ = kPackedDotMaxSites;

  bool rec_open_ = false;
  int rec_origin_site_ = 0;
  int rec_last_site_ = 0;
  int rec_dots_ = 0;
  int rec_budget_ = 0;  // dots, 0 = no cap

  // Dithered-image dots (GalvoParams::dot_runs).
  bool run_image_dots_ = false;
  // The sites of the line being held back, in sweep order.
  std::vector<int> run_sites_;
  // Idle time and owed laser-on time of the list being built.
  GalvoDotRuns::Deficit deficit_;
  // Records in the list when its prologue ended; more than this, and the list
  // holds something a split before a run would close off.
  int list_prologue_commands_ = 0;
  // An image dot has been written since the last list-end wait.
  bool list_end_wait_due_ = false;
  uint8_t rec_mask_[kPackedDotSlots * 8] = {};
};
