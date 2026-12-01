#include "galvo-list.h"

#include <QDebug>
#include <QLineF>
#include <cmath>
#include <cstring>

#include "fcode-generator.h"

// Shortest segment worth emitting, mm. A tile's clip reaches a hair past its own
// edge so a seam cannot fall out of both neighbours, which leaves a sliver of a
// segment that merely starts on that seam; this drops it. 0.1 um is an order of
// magnitude below what the galvo can resolve across a 110 mm field, so nothing
// a drawing can legitimately ask for is lost.
constexpr double kMinSegmentMm = 1e-4;

void GalvoListWriter::emit(GalvoOp op, std::initializer_list<double> params) {
  gen_->write_galvo_command(uint16_t(op), params);
  list_command_count_++;
}

void GalvoListWriter::beginBlock(const QPointF& field_centre_mm,
                                 double half_field_mm,
                                 std::function<void()> on_first_record) {
  if (in_block_) {
    qWarning() << "GalvoListWriter::beginBlock() while a block is open";
    endBlock();
  }
  in_block_ = true;
  block_started_ = false;
  on_block_start_ = std::move(on_first_record);
  field_centre_ = field_centre_mm;
  half_field_mm_ = half_field_mm;
  block_distance_mm_ = 0;
  block_laser_enabled_ = false;
  enable_pending_ = false;
  split_pending_ = false;
  // The gantry move that parked the head is what put us here; the board itself
  // has no position yet, so the first emitted move has to be absolute (§19.4).
  emitted_valid_ = false;
  cur_ = field_centre_mm;
  cur_valid_ = true;
  laser_on_ = false;
}

void GalvoListWriter::endBlock() {
  if (!in_block_) {
    return;
  }
  split_pending_ = false;
  endList(true);
  if (block_laser_enabled_) {
    // Nothing above should leave the MO on: a full list is only split when the
    // next command arrives, so the last list of a block always has the geometry
    // that closes it. Should a path still get here, a list of nothing but the
    // epilogue switches the laser off rather than leaving it to the next block.
    qWarning() << "GalvoListWriter::endBlock() - laser still enabled, closing it in an empty list";
    list_armed_ = true;
    list_open_ = true;
    list_time_ms_ = 0;
    list_command_count_ = 0;
    endList(true);
  }
  in_block_ = false;
  on_block_start_ = nullptr;
}

void GalvoListWriter::setDotJitterActive(bool active) {
  dot_jitter_active_ = active;
  const bool want = active && params_.dot_jitter_mm > 0;
  if (!list_open_ || want == dot_jitter_sent_) {
    return;  // the next list's prologue will say it
  }
  // Between the dots already handed over and the ones to come.
  flushDotRuns();
  closeDotRecord();
  emit(GalvoOp::SET_DOT_JITTER, {want ? 1.0 : 0.0, params_.dot_jitter_mm});
  dot_jitter_sent_ = want;
}

void GalvoListWriter::dwell(double us) {
  // The wait falls after the dots already handed over, so a line being held
  // back goes out first -- and ends its run there, which a blank does anyway.
  flushDotRuns();
  if (us <= 0 || !in_block_ || !list_open_ || !emitted_valid_ ||
      split_pending_) {
    return;
  }
  closeDotRecord();
  emit(GalvoOp::LONG_DELAY, {us});
  list_time_ms_ += us / 1000;
  deficit_.wait(us);
}

void GalvoListWriter::pause(double seconds) {
  if (!in_block_ || !block_started_ || seconds <= 0 || !gen_) {
    return;
  }
  const bool armed = list_armed_ || list_open_;
  split_pending_ = false;
  endList(true);
  if (block_laser_enabled_) {
    // The armed list held nothing (a split had just closed the one before), so
    // the laser is still on: a list of nothing but the epilogue switches it
    // off, as endBlock() does.
    list_armed_ = true;
    list_open_ = true;
    list_time_ms_ = 0;
    list_command_count_ = 0;
    endList(true);
  }
  gen_->sleep(seconds);
  enable_pending_ = true;
  if (armed) {
    beginList();
  }
}

void GalvoListWriter::ensureBlockStarted() {
  if (block_started_) {
    return;
  }
  block_started_ = true;
  if (on_block_start_) {
    running_block_start_ = true;
    on_block_start_();
    running_block_start_ = false;
  }
}

void GalvoListWriter::beginList() {
  if (list_armed_ || list_open_) {
    qWarning() << "GalvoListWriter::beginList() while a list is open";
    endList();
  }
  list_armed_ = true;
  list_open_ = false;
  list_time_ms_ = 0;
  list_command_count_ = 0;
}

void GalvoListWriter::ensureListOpen() {
  if (split_pending_) {
    split_pending_ = false;
    if (list_open_) {
      // The list filled up on the last piece of geometry; this command is the
      // next one, so the split goes here. A fresh list knows no position, so it
      // opens with a jump to where the previous one stopped -- the beam is off
      // for it and it moves nowhere.
      const QPointF here = emitted_;
      const bool had_position = emitted_valid_;
      endList();
      beginList();
      openList();
      if (had_position) {
        jumpTo(here);
      }
      return;
    }
  }
  openList();
}

void GalvoListWriter::openList() {
  if (list_open_ || !list_armed_) {
    return;
  }
  const bool first_of_block = !block_started_;
  const bool enable_laser = first_of_block || enable_pending_;
  enable_pending_ = false;
  ensureBlockStarted();
  list_open_ = true;
  if (params_.emit_standby) {
    // First in the §19.3 order. Our bsl emits no set_standby_list of its own,
    // so if this is not here the board never gets a standby train.
    emit(GalvoOp::SET_STANDBY,
         {params_.standby_period_us,
          qMax(1.0, std::round(params_.standby_width_us))});
  }
  // §19.3: every list carries its own prologue, in this order. Nothing here may
  // be skipped because "the last list already set it" -- bsl keeps no state
  // across list boundaries and has no replay to fall back on.
  emit(GalvoOp::SET_JUMP_SPEED, {params_.jump_speed_mm_s});
  emit(GalvoOp::SET_MARK_SPEED, {params_.mark_speed_mm_s});
  emit(GalvoOp::SET_LASER_DELAYS,
       {params_.laser_on_delay_us, params_.laser_off_delay_us});
  emit(GalvoOp::SET_SCANNER_DELAYS,
       {params_.scanner_mark_delay_us, params_.scanner_polygon_delay_us});
  emit(GalvoOp::SET_LASER_POWER, {params_.power_pct});
  emitPulses();
  if (params_.wobble_mode != GalvoWobbleMode::DISABLE) {
    emit(GalvoOp::SET_WOBBLE, {params_.wobble_transversal_mm,
                               params_.wobble_longitudinal_mm,
                               params_.wobble_space_mm,
                               double(int(params_.wobble_mode))});
  }
  // bsl forgets it when a list opens, so every list asks again -- unless the
  // dots it opens for are to stay put (setDotJitterActive).
  dot_jitter_sent_ = params_.dot_jitter_mm > 0 && dot_jitter_active_;
  if (dot_jitter_sent_) {
    emit(GalvoOp::SET_DOT_JITTER, {1, params_.dot_jitter_mm});
  }
  if (enable_laser) {
    // Once per block, not per list: see GalvoParams::mo_delay_us. The MO stays
    // on through every list of the block until endBlock() closes the last one
    // -- or pause() switches it off for a wait, and the list after it comes
    // back through here.
    emit(GalvoOp::ENABLE_LASER, {qMax(0.0, params_.mo_delay_us)});
    list_time_ms_ += qMax(0.0, params_.mo_delay_us) / 1000;
    block_laser_enabled_ = true;
    if (first_of_block && params_.block_start_delay_us > 0) {
      // See GalvoParams::block_start_delay_us. Inside the list rather than an
      // fcode sleep before it, so the wait is the card's own and cannot be eaten
      // by the time the host spends handing the list over.
      emit(GalvoOp::LONG_DELAY, {params_.block_start_delay_us});
      list_time_ms_ += params_.block_start_delay_us / 1000;
    }
  }
  // A fresh list leaves the board's position unknown to us, so force the next
  // move to be absolute.
  emitted_valid_ = false;
  // Nor is anything known of the tube: the list's first run owes the cap.
  deficit_.reset();
  list_prologue_commands_ = list_command_count_;
  list_end_wait_due_ = false;
}

void GalvoListWriter::endList(bool closing_block) {
  if (!list_armed_) {
    return;
  }
  // A staged record belongs to the list that is closing, so it goes in ahead of
  // the epilogue. closeDotRecord() never splits, so this cannot come back here.
  closeDotRecord();
  list_armed_ = false;
  if (!list_open_) {
    // Nothing was ever emitted: no prologue, so no epilogue either.
    return;
  }
  writeListEndWait();
  if (closing_block && block_laser_enabled_) {
    // The block's one DISABLE_LASER. Between lists the MO stays on.
    emit(GalvoOp::DISABLE_LASER, {0});
    block_laser_enabled_ = false;
  }
  // §20.1: opcode 19 is the list boundary and carries this list's estimated run
  // time in ms. This diverges from the simulator, where it takes no parameter.
  emit(GalvoOp::SET_END_OF_LIST, {list_time_ms_});
  if (gen_) {
    gen_->add_time_cost(list_time_ms_ / 1000.0);
  }
  list_open_ = false;
  list_time_ms_ = 0;
  list_command_count_ = 0;
}

void GalvoListWriter::set_mark_speed(double mm_s) {
  if (mm_s <= 0 || mm_s == params_.mark_speed_mm_s) {
    return;
  }
  params_.mark_speed_mm_s = mm_s;
  if (list_open_) {
    emit(GalvoOp::SET_MARK_SPEED, {mm_s});
  }
}

void GalvoListWriter::emitPulses() {
  // Three parameters since 2026-09-18: period us, pulse length us, Mopa pulse
  // width ns. The board clamps the third to 1..65535, so keep it in range here
  // too rather than relying on that.
  double mopa_ns = params_.mopa_pulse_ns;
  if (mopa_ns < 1) {
    mopa_ns = 1;
  } else if (mopa_ns > 65535) {
    mopa_ns = 65535;
  }
  emit(GalvoOp::SET_LASER_PULSES, {params_.pulse_period_us,
                                   params_.effective_pulse_length_us(),
                                   mopa_ns});
}

void GalvoListWriter::set_power(double pct) {
  if (pct == params_.power_pct) {
    return;
  }
  params_.power_pct = pct;
  if (list_open_) {
    emit(GalvoOp::SET_LASER_POWER, {pct});
    if (params_.derive_pulse_from_power) {
      // A CO2 head's duty cycle is its power, and opcode 11 alone does not move
      // it: the board's galvo-list path calls lcs_set_laser_power and nothing
      // else. The pulses record has to follow every power change (§19 notice).
      emitPulses();
    }
  }
}

QPointF GalvoListWriter::toField(const QPointF& p) {
  QPointF local = p - field_centre_;
  if (std::fabs(local.x()) > half_field_mm_ ||
      std::fabs(local.y()) > half_field_mm_) {
    out_of_field_count_++;
  }
  // The field test above is on where the point is meant to land; what is
  // written is where the beam has to be aimed for it to land there.
  return corrected(local);
}

void GalvoListWriter::markPieces(const QPointF& p) {
  const QPointF a = emitted_;
  const double len = emitted_valid_ ? QLineF(a, p).length() : 0;
  if (!correcting() || len <= GalvoParams::kCorrectedPieceMm) {
    markTo(p);
    return;
  }
  const int n = int(std::ceil(len / GalvoParams::kCorrectedPieceMm));
  for (int k = 1; k <= n; k++) {
    const QPointF q = a + (p - a) * (double(k) / n);
    if (k > 1 && max_commands_per_list_ > 0 &&
        list_command_count_ >= max_commands_per_list_) {
      // A fresh list knows no position, so it opens with a jump to where the
      // previous one stopped -- the beam is off for it and moves nowhere.
      const QPointF here = emitted_;
      endList();
      beginList();
      jumpTo(here);
    }
    markTo(q);
  }
}

bool GalvoListWriter::clipSegment(QPointF& p0, QPointF& p1) const {
  // Liang-Barsky against clip_rect_.
  const double dx = p1.x() - p0.x();
  const double dy = p1.y() - p0.y();
  double t0 = 0, t1 = 1;
  const double p[4] = {-dx, dx, -dy, dy};
  const double q[4] = {p0.x() - clip_rect_.left(), clip_rect_.right() - p0.x(),
                       p0.y() - clip_rect_.top(), clip_rect_.bottom() - p0.y()};
  for (int i = 0; i < 4; i++) {
    if (p[i] == 0) {
      if (q[i] < 0) {
        return false;  // parallel to this edge and outside it
      }
      continue;
    }
    const double r = q[i] / p[i];
    if (p[i] < 0) {
      if (r > t1) return false;
      if (r > t0) t0 = r;
    } else {
      if (r < t0) return false;
      if (r < t1) t1 = r;
    }
  }
  const QPointF a(p0.x() + t0 * dx, p0.y() + t0 * dy);
  const QPointF b(p0.x() + t1 * dx, p0.y() + t1 * dy);
  p0 = a;
  p1 = b;
  return true;
}

void GalvoListWriter::jumpTo(const QPointF& p) {
  ensureListOpen();
  double dist = 0;
  if (emitted_valid_) {
    dist = QLineF(emitted_, p).length();
    if (dist == 0) {
      return;
    }
  }
  const QPointF local = toField(p);
  emit(GalvoOp::JUMP_ABS, {local.x(), local.y()});
  emitted_ = p;
  emitted_valid_ = true;
  // §14: a jump costs the traverse plus the delay the window gives it.
  list_time_ms_ +=
      dist / params_.jump_speed_mm_s * 1000 + params_.jump_delay_ms(dist);
  block_distance_mm_ += dist;
}

void GalvoListWriter::markTo(const QPointF& p) {
  ensureListOpen();
  const double dist = emitted_valid_ ? QLineF(emitted_, p).length() : 0;
  const QPointF local = toField(p);
  emit(GalvoOp::MARK_ABS, {local.x(), local.y()});
  emitted_ = p;
  emitted_valid_ = true;
  // §14: wobble stretches the path the beam actually walks.
  list_time_ms_ += dist * params_.wobble_k / params_.mark_speed_mm_s * 1000 +
                   params_.laser_delay_ms();
  block_distance_mm_ += dist;
  // The tube has just been on, as far as a run of dots after it is concerned.
  deficit_.pulses(1, 0);
}

void GalvoListWriter::returnToCentre() {
  if (!in_block_ || (!list_open_ && !list_armed_)) {
    return;
  }
  closeDotRecord();
  // The wait belongs on the last dot, not after the jump away from it.
  writeListEndWait();
  // jumpTo opens the list if it has only been armed, so a block that engraved
  // nothing still parks the mirrors rather than leaving them where the previous
  // block put them.
  jumpTo(field_centre_);
  cur_ = field_centre_;
}

void GalvoListWriter::moveTo(double x_mm, double y_mm) {
  if (!in_block_) {
    qWarning() << "GalvoListWriter::moveTo() outside a block";
    return;
  }
  closeDotRecord();
  QPointF p1(std::isnan(x_mm) ? cur_.x() : x_mm,
             std::isnan(y_mm) ? cur_.y() : y_mm);
  const QPointF p0 = cur_;
  cur_ = p1;
  cur_valid_ = true;

  if (!laser_on_) {
    // Travels emit nothing: the jump is deferred until something actually needs
    // the beam somewhere, which also collapses runs of travel into one jump.
    return;
  }
  if (params_.dotting_time_us > 0) {
    // One dot, uncompressed. Dots reach a galvo file through beginDotRun() /
    // dotAt() instead; this is what a packed record expands back into, and it
    // stays here as that reference and for a caller that dots one point.
    //
    // A dot has a position and no path, so the block either owns that position
    // or it does not -- clipping the approach to it, as a segment would be,
    // would slide the dot onto the block edge and burn it in the wrong place.
    if (clip_rect_.isValid() && !clip_rect_.contains(p1)) {
      return;
    }
    jumpTo(p1);
    ensureListOpen();
    emit(GalvoOp::LASER_ON, {params_.dotting_time_us});
    list_time_ms_ += params_.dot_ms(params_.dotting_time_us);
    splitIfFull();
    return;
  }
  QPointF a = p0;
  QPointF b = p1;
  if (clip_rect_.isValid() && !clipSegment(a, b)) {
    return;
  }
  if (QLineF(a, b).length() <= kMinSegmentMm) {
    return;
  }
  jumpTo(a);
  markPieces(b);
  splitIfFull();
}

void GalvoListWriter::splitIfFull() {
  if (max_commands_per_list_ <= 0 ||
      list_command_count_ < max_commands_per_list_) {
    return;
  }
  // Only ever between one piece of geometry and the next, never between a jump
  // and the mark it was the approach for: a list that opened would otherwise
  // start with a mark from a position the board has forgotten. The split itself
  // waits for the next command (ensureListOpen), so a block whose last piece of
  // geometry fills a list does not end on an empty one -- which matters now that
  // the block's DISABLE_LASER rides in its last list.
  split_pending_ = true;
}

int GalvoListWriter::remainingListCapacity() const {
  if (max_commands_per_list_ <= 0) {
    return INT_MAX;
  }
  return qMax(0, max_commands_per_list_ - list_command_count_);
}

void GalvoListWriter::beginDotRun(const QPointF& base_mm,
                                  const QPointF& step_mm,
                                  double dwell_us,
                                  bool image_dots) {
  if (run_open_) {
    qWarning() << "GalvoListWriter::beginDotRun() while a run is open";
    endDotRun();
  }
  const double len = QLineF(QPointF(0, 0), step_mm).length();
  if (len <= 0) {
    qWarning() << "GalvoListWriter::beginDotRun() with a zero step";
    return;
  }
  run_open_ = true;
  run_base_ = base_mm;
  run_step_ = step_mm;
  run_step_len_ = len;
  run_dwell_us_ = dwell_us;
  run_image_dots_ = image_dots;
  run_sites_.clear();
  // Two reasons to break a record on a long gap, and the shorter one wins. The
  // delay limit is the one that matters for correctness: below it the jump delay
  // is affine in distance, which is what lets a record's time be computed from
  // its header alone. The ceiling is only about size.
  const int by_delay = int(std::floor(params_.jump_delay_limit_mm / len));
  run_max_zero_gap_ = qMax(1, qMin(by_delay, kPackedDotGapCeiling));
  run_max_sites_ =
      correcting()
          ? qBound(1, int(std::floor(GalvoParams::kCorrectedPieceMm / len)) + 1, kPackedDotMaxSites)
          : kPackedDotMaxSites;
}

void GalvoListWriter::openDotRecord(int site) {
  // The prologue counts against the cap, so it has to be written before the
  // budget is read -- otherwise a record opening a fresh list would believe it
  // has room for the prologue's records as well as its own.
  ensureListOpen();
  if (remainingListCapacity() < 2) {
    endList();
    beginList();
    ensureListOpen();
  }
  std::memset(rec_mask_, 0, sizeof(rec_mask_));
  rec_origin_site_ = site;
  rec_last_site_ = site;
  rec_dots_ = 0;
  const int cap = remainingListCapacity();
  // Round up: the uncompressed path splits on reaching the cap, which is after
  // the dot that gets there, so the record holds that dot too and both put the
  // list boundary between the same two dots.
  rec_budget_ = cap == INT_MAX ? 0 : qMax(1, (cap + 1) / 2);
  rec_open_ = true;
}

void GalvoListWriter::closeDotRecord() {
  if (!rec_open_) {
    return;
  }
  rec_open_ = false;
  if (rec_dots_ <= 0) {
    return;
  }
  // The record ends on a dot, so there are never trailing zeros to trim.
  const int sites = rec_last_site_ - rec_origin_site_ + 1;
  const int slots = ((sites + 7) / 8 + 7) / 8;
  const QPointF origin = fieldLocal(
      run_base_ + QPointF(rec_origin_site_ * run_step_.x(),
                          rec_origin_site_ * run_step_.y()));
  // A record is a straight line of evenly spaced sites. Corrected, its ends
  // are moved and the step follows them; run_max_sites_ keeps the record short
  // enough for that straight line to stay on the bent one.
  QPointF step = run_step_;
  if (correcting() && sites > 1) {
    const QPointF end = fieldLocal(
        run_base_ + QPointF(rec_last_site_ * run_step_.x(),
                            rec_last_site_ * run_step_.y()));
    step = (end - origin) / double(sites - 1);
  }
  const double header[7] = {origin.x(),       origin.y(),
                            step.x(),         step.y(),
                            double(sites),    double(rec_dots_),
                            run_dwell_us_};
  if (gen_) {
    gen_->write_galvo_packed_dots(header, rec_mask_, size_t(slots));
  }
  // What the board will actually hold: a JUMP_ABS and a LASER_ON per dot. The
  // cap is the card's, so it is counted expanded or it is not counted at all.
  list_command_count_ += 2 * rec_dots_;
}

void GalvoListWriter::dotAt(int site) {
  if (!run_open_) {
    qWarning() << "GalvoListWriter::dotAt() outside a run";
    return;
  }
  if (!in_block_) {
    qWarning() << "GalvoListWriter::dotAt() outside a block";
    return;
  }
  if (rec_open_ && site <= rec_last_site_) {
    qWarning() << "GalvoListWriter::dotAt() site" << site << "is not ahead of"
               << rec_last_site_;
    return;
  }
  const QPointF p =
      run_base_ + QPointF(site * run_step_.x(), site * run_step_.y());
  // The same test the one-dot path makes: a dot has no path to clip, so a site
  // the block does not own is simply left out -- which is a zero in the mask.
  if (clip_rect_.isValid() && !clip_rect_.contains(p)) {
    return;
  }
  if (handlingRuns()) {
    // Held back: a run's warm-up pulses land on its own dots, so nothing of it
    // can be written before all of it is known.
    if (!run_sites_.empty() && site <= run_sites_.back()) {
      qWarning() << "GalvoListWriter::dotAt() site" << site << "is not ahead of"
                 << run_sites_.back();
      return;
    }
    run_sites_.push_back(site);
    return;
  }
  cur_ = p;
  cur_valid_ = true;
  packDot(site, p);
}

void GalvoListWriter::packDot(int site, const QPointF& p) {
  if (rec_open_) {
    const bool full = rec_budget_ > 0 && rec_dots_ >= rec_budget_;
    const bool too_long = site - rec_origin_site_ >= run_max_sites_;
    const bool too_sparse = site - rec_last_site_ > run_max_zero_gap_;
    if (full || too_long || too_sparse) {
      closeDotRecord();
      if (full) {
        splitIfFull();
      }
    }
  }
  if (!rec_open_) {
    openDotRecord(site);
  }

  const int bit = site - rec_origin_site_;
  rec_mask_[bit >> 3] |= uint8_t(0x80 >> (bit & 7));
  rec_dots_++;
  rec_last_site_ = site;

  // §14, charged exactly as the JUMP_ABS and LASER_ON this expands into would
  // charge it -- including jumpTo()'s rule that standing still emits nothing.
  const double dist = emitted_valid_ ? QLineF(emitted_, p).length() : 0;
  if (!emitted_valid_ || dist > 0) {
    toField(p);
    list_time_ms_ +=
        dist / params_.jump_speed_mm_s * 1000 + params_.jump_delay_ms(dist);
    block_distance_mm_ += dist;
    emitted_ = p;
    emitted_valid_ = true;
  }
  list_time_ms_ += params_.dot_ms(run_dwell_us_);
  if (run_image_dots_) {
    list_end_wait_due_ = true;
  }
}

void GalvoListWriter::endDotRun() {
  flushDotRuns();
  closeDotRecord();
  splitIfFull();
  run_open_ = false;
}

void GalvoListWriter::writeListEndWait() {
  if (!list_end_wait_due_) {
    return;
  }
  list_end_wait_due_ = false;
  if (params_.list_end_wait_us <= 0 || !list_open_) {
    return;
  }
  emit(GalvoOp::LONG_DELAY, {params_.list_end_wait_us});
  list_time_ms_ += params_.list_end_wait_us / 1000;
  deficit_.wait(params_.list_end_wait_us);
}

void GalvoListWriter::jumpForDot(const QPointF& p) {
  const double dist = emitted_valid_ ? QLineF(emitted_, p).length() : 0;
  const QPointF local = toField(p);
  emit(GalvoOp::JUMP_ABS, {local.x(), local.y()});
  // §14, as jumpTo() charges it.
  const double ms =
      dist / params_.jump_speed_mm_s * 1000 + params_.jump_delay_ms(dist);
  list_time_ms_ += ms;
  block_distance_mm_ += dist;
  emitted_ = p;
  emitted_valid_ = true;
  cur_ = p;
  cur_valid_ = true;
  // The off delay is the tube's idle time too, though §14 does not charge it.
  deficit_.jump(ms * 1000, dist > 1.5 * run_step_len_,
                params_.laser_off_delay_us);
}

void GalvoListWriter::writeDot(const QPointF& p, double us) {
  jumpForDot(p);
  emit(GalvoOp::LASER_ON, {us});
  list_time_ms_ += params_.dot_ms(us);
  deficit_.pulse(us);
  list_end_wait_due_ = true;
}

void GalvoListWriter::flushDotRuns() {
  if (run_sites_.empty()) {
    return;
  }
  std::vector<int> sites;
  sites.swap(run_sites_);
  if (!in_block_) {
    return;
  }
  for (const std::pair<int, int>& run : GalvoDotRuns::splitRuns(
           sites, run_step_len_, params_.dot_runs.run_gap_mm)) {
    writeHandledRun(sites.data() + run.first, run.second - run.first);
  }
}

void GalvoListWriter::writeHandledRun(const int* sites, int n) {
  // The fewest fired dots worth a packed record; under it they are written one
  // by one, as the machine tests did (itemfour.py, PACK_BODY).
  constexpr int kPackedBodyMinDots = 6;
  const GalvoDotRuns::Settings& s = params_.dot_runs;
  const double dwell_us = run_dwell_us_;
  auto at = [&](int i) {
    return run_base_ +
           QPointF(sites[i] * run_step_.x(), sites[i] * run_step_.y());
  };
  closeDotRecord();
  ensureListOpen();
  if (max_commands_per_list_ > 0) {
    // A list is never split inside a run: what the run can come to at most is
    // counted first, and a list it will not fit is closed before it starts.
    // The next list's first run owes the cap, hence the most warm-up pulses.
    // A run no list can hold is left to split where it fills one.
    const int need = 2 * (s.maxWarmup(dwell_us) + n) + 1;
    if (remainingListCapacity() < need &&
        list_command_count_ > list_prologue_commands_ &&
        need <= max_commands_per_list_ - list_prologue_commands_) {
      endList();
      beginList();
      openList();
    }
  }

  // The start: what the tube is owed after the time it has been idle, fired on
  // the run's own dots.
  const QPointF first = at(0);
  const double approach_mm =
      emitted_valid_ ? QLineF(emitted_, first).length() : 0;
  const double approach_us =
      approach_mm / params_.jump_speed_mm_s * 1e6 +
      params_.jump_delay_ms(approach_mm) * 1000;
  const int warmup = deficit_.startRun(
      s, emitted_valid_, approach_us, approach_mm > 1.5 * run_step_len_,
      params_.laser_off_delay_us, dwell_us);
  for (int index : GalvoDotRuns::pingpong(n, warmup)) {
    writeDot(at(index), dwell_us);
  }

  // The run itself, up to where its end handling takes over.
  const GalvoDotRuns::RunEnd end =
      GalvoDotRuns::planEnd(s, n, dwell_us, params_.laser_off_delay_us);
  if (end.fired >= kPackedBodyMinDots) {
    for (int i = 0; i < end.fired; i++) {
      const QPointF p = at(i);
      cur_ = p;
      cur_valid_ = true;
      packDot(sites[i], p);
    }
    closeDotRecord();
    deficit_.pulses(end.fired, dwell_us);
  } else {
    for (int i = 0; i < end.fired; i++) {
      writeDot(at(i), dwell_us);
    }
  }
  // The end: a long run's last dots are left to the afterglow, a short one
  // waits it out where it stands.
  for (int i = end.fired; i < n; i++) {
    jumpForDot(at(i));
    emit(GalvoOp::LONG_DELAY, {end.visit_us});
    list_time_ms_ += end.visit_us / 1000;
    deficit_.wait(end.visit_us);
  }
  if (end.hold_us > 0) {
    emit(GalvoOp::LONG_DELAY, {end.hold_us});
    list_time_ms_ += end.hold_us / 1000;
    deficit_.wait(end.hold_us);
  }
}
