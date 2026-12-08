#include "toolpath-exporter-fcode.h"
#include "toolpath_exporter/generators/galvo-layer-overrides.h"
#include "toolpath_exporter/factories/galvo-blue-noise.h"
#include "toolpath_exporter/factories/laser.h"
#include "toolpath_exporter/factories/printer-4c.h"
#include "toolpath_exporter/factories/printer.h"
#include "toolpath_exporter/factories/uv.h"
#include "toolpath_exporter/macros/beamo2.h"
#include "toolpath_exporter/macros/prespray.h"
#include "toolpath_exporter/macros/uv1.h"
#include "toolpath_exporter/toolpath-utils.h"
#include "windows/image-sharpen-dialog.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QFontMetrics>
#include <QPainter>
#include <cmath>
#include <QHash>
#include <stdexcept>
#include <optional>
#include <numeric>

// How far a galvo tile's clip reaches past its own edge, mm. Only has to beat
// floating-point noise on a seam; GalvoListWriter drops anything this short.
constexpr double kGalvoSeamEpsilonMm = 1e-6;

// What galvo_fix_backlash alone stands for, mm in X: how far short of a park
// the gantry goes first, so the park is reached moving +X. Measured on HEXA II
// (2026-11-02): a few millimetres take up the backlash, while running all the
// way to the end of the travel makes the gantry rebound off it and shifts the
// parks that follow -- so the approach is a short fixed step, not a far point.
constexpr double kGalvoBacklashOvershootMm = 5;
// The approach never goes closer than this to the low end of the travel, for
// the same reason.
constexpr double kGalvoBacklashTravelClearanceMm = 1;
// How far an object tiled by object may overrun the field and still be taken
// as fitting, mm: only the slack a bounding box computed two different ways
// needs, since the edge of the field is not trusted for anything more.
constexpr double kGalvoFieldToleranceMm = 0.001;

QString convertUnicode(const QString s) {
  QString result;
  for (int i = 0; i < s.size(); i++) {
    const char16_t unicode = s[i].unicode();
    if (unicode > 127) {
      result += QString("\\u%1").arg(unicode, 4, 16, QChar('0'));
    } else {
      result += s[i];
    }
  }
  return result;
}

ToolpathExporterFcode::ToolpathExporterFcode(
    const QJsonObject* param,
    const QString* thumbnail) noexcept {
  qInfo() << "ToolpathExporterFcode init";
  parseParam(*param);

  if (is_v2_) {
    if (is_rotary_task_ || has_job_origin_) {
      magic_number_ = 4;
    } else {
      magic_number_ = 3;
    }
  } else {
    magic_number_ = 1;
  }

  QString type = param->value("type").toString();
  if (type == "gcode") {
    proc.init(-1, nullptr);
  } else {
    proc.init(magic_number_, thumbnail);
  }
  proc.add_metadata("START_WITH_HOME", has_job_origin_ ? "0" : "1");
  proc.add_metadata("3D_CURVE_TASK", is_3d_task_ ? "1" : "0");
  proc.set_time_est_z_speed(hw_profile.z_speed);
  proc.set_travel_speed(config_.travel_speed);
  if (is_galvo_machine_ && proc.galvo()) {
    proc.galvo()->params() = config_.galvo_params;
    proc.galvo()->set_max_commands_per_list(config_.galvo_max_list_commands);
    if (config_.galvo_jump_delay_set) {
      // The player merges a job's GALVO_OPTICS over the machine's stored galvo
      // settings and turns jumpDelay into ";CONFIG jump_delay min max limit"
      // (BeamOS player_v4 galvo_optics.h); a job without it gets the card's
      // default back. The list times are estimated with the same three.
      const GalvoParams& g = config_.galvo_params;
      proc.add_metadata(
          "GALVO_OPTICS",
          QJsonObject{{"jumpDelay",
                       QJsonObject{{"min", g.jump_delay_min_us},
                                   {"max", g.jump_delay_max_us},
                                   {"limit", g.jump_delay_limit_mm}}}});
    }
  }

  if (hardware_ == HardwareType::BM2) {
    macros = std::make_shared<Beamo2Macros>(&proc, config_.travel_speed);
    if (param->contains("machine_limit_position")) {
      QJsonDocument machine_limit_position = QJsonDocument::fromJson(
          param->value("machine_limit_position").toString().toUtf8());
      if (hasattr(macros, MacroFunc::set_ref_position)) {
        macros->set_ref_position(
            machine_limit_position["x_left"].toDouble(NAN),
            machine_limit_position["y_max"].toDouble(NAN),
            machine_limit_position["y_lid"].toDouble(NAN),
            machine_limit_position["z_magnet"].toDouble(NAN),
            machine_limit_position["z_table"].toDouble(NAN),
            machine_limit_position["z_brush"].toDouble(NAN));
      }
    }
  } else if (hardware_ == HardwareType::UV) {
    macros = std::make_shared<UV1Macros>(&proc, config_.travel_speed);
  }
}

std::string ToolpathExporterFcode::toString() {
  return proc.to_string();
};

void ToolpathExporterFcode::save(QDataStream* out) {
  out->writeRawData(toString().c_str(), proc.total_length());
}

float ToolpathExporterFcode::getTimeCost() {
  return proc.get_time_cost();
}

QJsonObject ToolpathExporterFcode::getMetadata() {
  return proc.get_metadata();
}

void ToolpathExporterFcode::setTransform(QTransform transform) {
  global_transform_ = transform * transform_base_;
}

namespace {

/**
 * Set the seam up the way one of laser-phy-simulator's strategy ids does.
 *
 * The ids are taken verbatim (GeneratorStrategyId in fcodeGeneratorTypes.ts) so
 * that a strategy proved out there can be named here without translation. What
 * a caller cannot name is left untouched, and an id this end does not implement
 * says so rather than quietly engraving something else.
 *
 * Which of the two paths a job takes is not a choice here as it is there: the
 * simulator picks `mode`, whereas a dithered image is always dots and a
 * binarised or depth one always runs. So a line- id settles the run path and a
 * dot- id the dot path, and each leaves the other alone.
 */
void apply_galvo_strategy(const QString& id, Config* config);

/** One of the simulator's three density profiles, or `fallback` if unnamed. */
LaserRasterGalvoFactory::BlendProfile read_blend_profile(
    const QString& name,
    LaserRasterGalvoFactory::BlendProfile fallback) {
  if (name == "simple") {
    return LaserRasterGalvoFactory::BlendProfile::Simple;
  }
  if (name == "granular") {
    return LaserRasterGalvoFactory::BlendProfile::Granular;
  }
  if (name == "super-granular") {
    return LaserRasterGalvoFactory::BlendProfile::SuperGranular;
  }
  if (name == "linear") {
    return LaserRasterGalvoFactory::BlendProfile::Linear;
  }
  return fallback;
}

/** The dot band's profile as the K-pass seams' blend curve. */
GalvoKpassSeams::Params::BlendCurve to_blend_curve(
    LaserRasterGalvoFactory::BlendProfile profile) {
  using Curve = GalvoKpassSeams::Params::BlendCurve;
  switch (profile) {
    case LaserRasterGalvoFactory::BlendProfile::Linear:
      return Curve::Linear;
    case LaserRasterGalvoFactory::BlendProfile::Simple:
      return Curve::Simple;
    case LaserRasterGalvoFactory::BlendProfile::SuperGranular:
      return Curve::SuperGranular;
    case LaserRasterGalvoFactory::BlendProfile::Granular:
    default:
      return Curve::Granular;
  }
}

void apply_galvo_strategy(const QString& id,
                          Config* config) {
  using RunEmission = LaserRasterGalvoFactory::RunEmission;
  // Neither of these strategies blends: the line raster stops at the tile.
  if (id == "line-baseline" || id == "line-report-optimized") {
    config->galvo_line_blend_overlap = 0;
    return;
  }
  if (id == "line-overlap-pwm") {
    config->galvo_line_blend_emission = RunEmission::Pwm;
    return;
  }
  if (id == "line-overlap-segments") {
    config->galvo_line_blend_emission = RunEmission::Segments;
    return;
  }
  if (id == "line-overlap-scanlines") {
    config->galvo_line_blend_emission = RunEmission::Scanlines;
    return;
  }
  if (id == "line-overlap-checkerboard") {
    config->galvo_line_blend_emission = RunEmission::Checkerboard;
    return;
  }
  // The dot blend is what a dithered image does anyway; naming it only makes
  // sure the band is open.
  if (id == "dot-overlap-blend") {
    return;
  }
  if (id == "dot-blend-line-core") {
    config->galvo_band_dots = true;
    return;
  }
  // Not one of the simulator's: K passes per stop with wandering seams, proved
  // out on the machine itself (GalvoKpassSeams). It has no answer for a run
  // yet, so line rasters butt up at the tile, as the baseline does.
  if (id == "dot-kpass-walk") {
    config->galvo_kpass = true;
    config->galvo_line_blend_overlap = 0;
    return;
  }
  qWarning() << "[Export] galvo_strategy" << id
             << "is not implemented here; the seam settings are left as they"
                " were. Implemented:"
             << "line-baseline, line-report-optimized, line-overlap-pwm,"
                " line-overlap-segments, line-overlap-scanlines,"
                " line-overlap-checkerboard, dot-overlap-blend,"
                " dot-blend-line-core, dot-kpass-walk";
}

}  // namespace

void ToolpathExporterFcode::parseParam(const QJsonObject& param) {
  qInfo() << "Parsing parameters" << param;
  if (param.contains("job_origin")) {
    has_job_origin_ = true;
    config_.job_origin = QPointF(param["job_origin"].toArray()[0].toDouble(),
                                 param["job_origin"].toArray()[1].toDouble());
  }
  float spinning_axis_coord = param["spin"].toDouble(-1);
  if (spinning_axis_coord >= 0) {
    is_rotary_task_ = true;
    config_.spinning_axis_coord_mm = spinning_axis_coord / CANVAS_MM_RATIO - config_.job_origin.y();
    config_.rotary_y_ratio = param["rotary_y_ratio"].toDouble(1);
  }

  QString model = param["model"].toString();
  hardware_ = model_to_hardware_type(model);
  hw_profile = HW_PROFILE[hardware_];
  is_v2_ = hw_profile.fcode_version == 2;
  is_galvo_machine_ = hardware_ == HardwareType::HEXA2;
  if (SUPPORT_INFO.contains(hardware_)) {
    support_info = SUPPORT_INFO[hardware_];
  }
  QJsonObject workarea = param["workarea"].toObject();
  double width = workarea["width"].toDouble(hw_profile.width);
  double height = workarea["height"].toDouble(hw_profile.length);
  work_area_mm_ = QSizeF(width, height);
  qInfo() << "Canvas size" << work_area_mm_;

  if (!has_job_origin_) {
    config_.home_pos = hw_profile.home_position;
  }

  if (param.contains("prespray")) {
    QJsonArray prespray_arr = param["prespray"].toArray();
    config_.prespray =
        QRectF(prespray_arr[0].toDouble(), prespray_arr[1].toDouble(),
               prespray_arr[2].toDouble(), prespray_arr[3].toDouble());
  }

  if (support_info.MODULES) {
    QJsonObject offset_dict = param["mof"].toObject();
    for (QString module_key : offset_dict.keys()) {
      QJsonArray offset = offset_dict[module_key].toArray();
      config_.module_offsets[LayerModule(module_key.toInt())] =
          QPointF(offset[0].toDouble(), offset[1].toDouble());
    }
  }

  if (param.contains("diode")) {
    config_.enable_diode = true;
    QJsonArray diode_offset = param["diode"].toArray();
    config_.diode_offset =
        QPointF(diode_offset[0].toDouble(), diode_offset[1].toDouble());
  }
  config_.enable_autofocus = param["af"].toBool();
  config_.enable_custom_backlash = param["cbl"].toBool();
  config_.enable_fast_gradient = param["fg"].toBool();
  config_.enable_mock_fast_gradient = param["mfg"].toBool();
  config_.enable_pwm = !param["no_pwm"].toBool();
  config_.enable_multipass_compensation = param["mpc"].toBool();
  config_.enable_segmentation = param["segment"].toBool(true);
  config_.enable_rotary_z_move = param["rotary_z_motion"].toBool() && support_info.ROTARY_Z_MOTION;
  config_.is_one_way_printing = param["owp"].toBool();
  config_.is_diode_one_way_engraving = param["diode_owe"].toBool();
  config_.is_reverse_engraving = param["rev"].toBool();
  config_.skip_prespray = param["skip_prespray"].toBool();
  config_.burst_refresh = param["burst_refresh"].toBool();
  config_.prespray_times = param["prespray_times"].toInt(3);
  config_.color_order = param["ico"].toString();
  config_.min_speed = param["min_speed"].toDouble(3);
  config_.travel_speed = param["ts"].toDouble(7500);
  config_.a_travel_speed = param["ats"].toDouble(2000);
  config_.path_travel_speed = param["pts"].toDouble(7500);
  config_.vector_speed_limit = param["vsl"].toDouble(0);
  config_.curve_speed_limit = param["csl"].toDouble(0);
  config_.padding_acc = param["acc"].toDouble(4000);
  config_.min_engraving_padding = param["mep"].toDouble(NAN);
  config_.min_printing_padding = param["mpp"].toDouble(NAN);
  config_.z_offset = param["z_offset"].toDouble(0);
  config_.loop_compensation = param["loop_compensation"].toDouble() / CANVAS_MM_RATIO;
  config_.engraving_erode = param["engraving_erode"].toDouble(0);
  config_.printing_top_padding = param["ptp"].toInt(-1);
  config_.printing_bot_padding = param["pbp"].toInt(-1);
  config_.printing_slice_width = param["psw"].toInt(-1);
  config_.printing_slice_height = param["psh"].toInt(-1);
  config_.watt = param["watt"].toInt(0);
  config_.nozzle_voltage = param["nv"].toDouble(NAN);
  config_.nozzle_pulse_width = param["npw"].toDouble(NAN);
  config_.expected_module = MachineModules(param["expected_module"].toInt(0));
  config_.use_ga_reorder = param["use_ga_reorder"].toBool(true);
  config_.enable_s_curve = param["s_curve"].toBool(false);

  if (is_galvo_machine_) {
    // Galvo list parameters. Optical calibration, scanahead and the head type
    // are deliberately absent: they never travel in the fcode (§19.6), the
    // player pushes them out of band from the machine profile.
    config_.galvo_field_mm = param["galvo_field"].toDouble(110);
    // The block displacement follows the lens; a caller that has a better
    // number for its own machine sends galvo_block and overrides this.
    config_.galvo_block_size = get_galvo_block_size(config_.galvo_field_mm);
    config_.galvo_travel_speed = param["galvo_ts"].toDouble(6000);
    if (param.contains("galvo_boundary")) {
      const QJsonObject b = param["galvo_boundary"].toObject();
      config_.galvo_boundary = InwardRect{
          b["top"].toDouble(), b["right"].toDouble(), b["bottom"].toDouble(),
          b["left"].toDouble()};
    }
    // One of the simulator's own strategy ids, which settles the seam in a
    // single word -- what it names is a combination here, and having to
    // assemble that by hand is exactly where a reproduction goes wrong. The
    // individual keys are read afterwards, so one of them still overrides.
    const QString strategy = param["galvo_strategy"].toString();
    if (!strategy.isEmpty()) {
      apply_galvo_strategy(strategy, &config_);
    }
    // The dot path and the line path each get their own band and falloff, the
    // way the simulator keeps dotBlend* apart from lineBlend*. They default
    // differently on purpose: a run pays a jump at every step of the staircase,
    // so the finer profile belongs to the dots.
    config_.galvo_dot_blend_overlap = param["galvo_dot_blend_overlap"].toDouble(
        config_.galvo_dot_blend_overlap);
    config_.galvo_dot_blend_profile =
        read_blend_profile(param["galvo_dot_blend_profile"].toString(),
                           config_.galvo_dot_blend_profile);
    config_.galvo_dot_blend_grain = qMax(
        0.0, param["galvo_dot_blend_grain"].toDouble(config_.galvo_dot_blend_grain));
    config_.galvo_tone_min =
        qBound(0.0, param["galvo_tone_min"].toDouble(config_.galvo_tone_min), 1.0);
    config_.galvo_tone_max =
        qBound(config_.galvo_tone_min,
               param["galvo_tone_max"].toDouble(config_.galvo_tone_max), 1.0);
    config_.galvo_threshold =
        qBound(1, param["galvo_threshold"].toInt(config_.galvo_threshold), 255);
    // Grey -> dot density for a dithered image, "grey:density,..." or
    // "linear". Unsent, or sent and not a table, it is the measured one.
    if (param.contains("galvo_tone_curve")) {
      const QString curve = param["galvo_tone_curve"].toString();
      if (!param["galvo_tone_curve"].isString() ||
          !GalvoToneCurve::parse(curve, &config_.galvo_tone_curve)) {
        qWarning() << "[Export] galvo_tone_curve" << param["galvo_tone_curve"]
                   << "is not \"linear\" or a list of grey:density points "
                      "(grey 0..255 ascending, density 0..1) -- using the "
                      "default table";
        config_.galvo_tone_curve = GalvoToneCurve::measured();
      }
    }
    const QString dither = param["galvo_dither"].toString();
    if (dither == "fs") {
      config_.galvo_dither_blue_noise = false;
    } else if (!dither.isEmpty() && dither != "blue-noise") {
      qWarning() << "[Export] galvo_dither" << dither
                 << "is not known; using blue-noise";
    }
    config_.galvo_blank_jump_wait = qMax(
        0.0, param["galvo_blank_jump_wait"].toDouble(config_.galvo_blank_jump_wait));
    config_.galvo_blank_jump_min = param["galvo_blank_jump_min"].toDouble(
        config_.galvo_blank_jump_min);
    if (config_.galvo_blank_jump_min <= 0) {
      config_.galvo_blank_jump_min = 0.5;
    }
    // The K-pass walk's own knobs; read whether or not the strategy is on, as
    // the others are, and only used when it is.
    GalvoKpassSeams::Params& kpass = config_.galvo_kpass_params;
    kpass.passes = qMax(1, param["galvo_passes"].toInt(kpass.passes));
    kpass.directions = param["galvo_pass_directions"].toString(kpass.directions);
    kpass.vseam_walk =
        qMax(0.0, param["galvo_vseam_walk"].toDouble(kpass.vseam_walk));
    kpass.vseam_spread =
        qMax(0.0, param["galvo_vseam_spread"].toDouble(kpass.vseam_spread));
    kpass.hseam_walk =
        qMax(0.0, param["galvo_hseam_walk"].toDouble(kpass.hseam_walk));
    kpass.hseam_spread =
        qMax(0.0, param["galvo_hseam_spread"].toDouble(kpass.hseam_spread));
    kpass.walk_length =
        param["galvo_seam_walk_length"].toDouble(kpass.walk_length);
    kpass.min_cost = param["galvo_seam_min_cost"].toBool(kpass.min_cost);
    // The same for the horizontal seams, within a range of its own. Off until
    // it has been run on a machine.
    kpass.hseam_min_cost =
        param["galvo_hseam_min_cost"].toBool(kpass.hseam_min_cost);
    kpass.hseam_min_cost_range =
        qMax(0.0, param["galvo_hseam_min_cost_range"].toDouble(
                      kpass.hseam_min_cost_range));
    // A band around every cut where a dot goes to either tile at random
    // (GalvoKpassSeams::Params::vseam_blend / hseam_blend), a width per seam
    // direction; 0 is the plain cut. Its curve is the dot band's own
    // galvo_dot_blend_profile, read above.
    kpass.vseam_blend =
        qMax(0.0, param["galvo_vseam_blend"].toDouble(kpass.vseam_blend));
    kpass.hseam_blend =
        qMax(0.0, param["galvo_hseam_blend"].toDouble(kpass.hseam_blend));
    kpass.blend_curve = to_blend_curve(config_.galvo_dot_blend_profile);
    config_.galvo_pass_pause =
        qMax(0.0, param["galvo_pass_pause"].toDouble(0));
    config_.galvo_line_blend_overlap = param["galvo_line_blend_overlap"].toDouble(
        config_.galvo_line_blend_overlap);
    config_.galvo_line_blend_profile =
        read_blend_profile(param["galvo_line_blend_profile"].toString(),
                           config_.galvo_line_blend_profile);
    config_.galvo_line_blend_segment = param["galvo_line_blend_segment"].toDouble(
        config_.galvo_line_blend_segment);
    // The simulator's four overlap line strategies, by their own names.
    const QString emission = param["galvo_line_blend_emission"].toString();
    if (emission == "overlap-segments") {
      config_.galvo_line_blend_emission =
          LaserRasterGalvoFactory::RunEmission::Segments;
    } else if (emission == "overlap-scanlines") {
      config_.galvo_line_blend_emission =
          LaserRasterGalvoFactory::RunEmission::Scanlines;
    } else if (emission == "overlap-pwm") {
      config_.galvo_line_blend_emission =
          LaserRasterGalvoFactory::RunEmission::Pwm;
    }
    // The simulator's 'dot-blend-line-core' strategy.
    config_.galvo_band_dots =
        param["galvo_dot_blend_line_core"].toBool(config_.galvo_band_dots);
    // The simulator's processDot block, which the hybrid reads and no other
    // strategy does. Each member falls back to what the layer already carries,
    // so naming none of them leaves the band dots on the layer's own settings.
    LaserRasterGalvoFactory::Blend::DotProcess& dot = config_.galvo_dot_process;
    dot.power_pct = param["galvo_process_dot_power"].toDouble(0);
    dot.pitch_mm = param["galvo_process_dot_pitch"].toDouble(0);
    dot.pulse_period_us = param["galvo_process_dot_pulse_period"].toDouble(0);
    dot.pulse_on_time_us =
        param["galvo_process_dot_pulse_on_time"].toDouble(0);
    dot.jump_speed_mm_s = param["galvo_process_dot_jump_speed"].toDouble(0);
    dot.laser_on_delay_us =
        param["galvo_process_dot_laser_on_delay"].toDouble(qQNaN());
    dot.laser_off_delay_us =
        param["galvo_process_dot_laser_off_delay"].toDouble(qQNaN());
    config_.galvo_debug_image = param["galvo_debug_image"].toString();
    // The backlash approach, per axis. galvo_fix_backlash is what a caller from
    // before the two distances sends: true stands for X alone.
    const bool fix_backlash =
        param["galvo_fix_backlash"].toBool(config_.galvo_fix_backlash);
    config_.galvo_backlash_x = qMax(
        0.0, param["galvo_backlash_x"].toDouble(
                 fix_backlash ? kGalvoBacklashOvershootMm : 0));
    config_.galvo_backlash_y =
        qMax(0.0, param["galvo_backlash_y"].toDouble(0));
    // What is left of the flag: whether rows run one way or serpentine.
    config_.galvo_fix_backlash =
        config_.galvo_backlash_x > 0 || config_.galvo_backlash_y > 0;
    config_.galvo_tile_pause =
        qMax(0.0, param["galvo_tile_pause"].toDouble(0));
    config_.galvo_mark_seams = param["galvo_mark_seams"].toBool(false);
    if (param.contains("galvo_block")) {
      const QJsonArray block = param["galvo_block"].toArray();
      if (block.size() == 2) {
        config_.galvo_block_size =
            QSizeF(block[0].toDouble(), block[1].toDouble());
      }
    }
    GalvoParams& g = config_.galvo_params;
    // Defaults from the seam and streak tests on HEXA G (2026-11): at 4000 the
    // tail a CO2 tube leaves behind a dot is dragged further into the blank it
    // jumps across, and -680 / 200 are the delays every test ran with.
    g.jump_speed_mm_s = param["galvo_jump_speed"].toDouble(7000);
    g.laser_on_delay_us = param["galvo_laser_on_delay"].toDouble(-680);
    g.laser_off_delay_us = param["galvo_laser_off_delay"].toDouble(200);
    g.scanner_mark_delay_us = param["galvo_scanner_mark_delay"].toDouble(100);
    g.scanner_polygon_delay_us =
        param["galvo_scanner_polygon_delay"].toDouble(50);
    g.emit_standby = param["galvo_standby"].toBool(true);
    g.standby_period_us = param["galvo_standby_period"].toDouble(100);
    g.standby_width_us = param["galvo_standby_width"].toDouble(1);
    // ms here, us inside the writer.
    g.block_start_delay_us =
        qMax(0.0, param["galvo_block_start_delay"].toDouble(150)) * 1000;
    // ENABLE_LASER's MO delay, us, once per block (GalvoParams::mo_delay_us).
    g.mo_delay_us = qMax(0.0, param["galvo_mo_delay"].toDouble(8000));
    // The head's measured field distortion, pre-distorted away
    // (galvo-field-correction.h). Beam Studio sends it from the machine's galvo
    // settings; absent or malformed, coordinates go out uncorrected.
    if (param["galvo_field_correction"].isObject()) {
      auto correction = std::make_shared<const GalvoFieldCorrection>(
          GalvoFieldCorrection::fromJson(param["galvo_field_correction"].toObject()));
      if (correction->enabled()) {
        g.field_correction = correction;
      } else {
        qWarning() << "galvo_field_correction is malformed; not applied";
      }
    }
    // opcode 12's second parameter on a Mopa head, where it is not derived
    // from power. 0 is what the execution end has used for this head.
    g.pulse_length_us = param["galvo_mopa_pulse_length"].toDouble(0);
    config_.galvo_max_list_commands =
        param["galvo_max_list_commands"].toInt(10000);
    // How the runs of a dithered image's dots are started and ended on the CO2
    // tube (galvo-dot-runs.h). Beam Studio sends none of these untouched, so
    // the defaults are the values the 80 us tests settled on, and all of it is
    // on unless the caller switches it off: galvo_start_comp false and the
    // other three 0 give the output there was before.
    GalvoDotRuns::Settings& runs = g.dot_runs;
    runs.start_comp = param["galvo_start_comp"].toBool(runs.start_comp);
    if (param.contains("galvo_start_comp_idle") ||
        param.contains("galvo_start_comp_gain")) {
      // The two lists are one table: both are read, each falling back to its
      // default, and a pair that does not fit together is refused whole.
      bool idle_ok = true;
      bool gain_ok = true;
      const std::vector<double> idle =
          param.contains("galvo_start_comp_idle")
              ? GalvoDotRuns::parseList(
                    param["galvo_start_comp_idle"].toString(), &idle_ok)
              : runs.idle_ms;
      const std::vector<double> gain =
          param.contains("galvo_start_comp_gain")
              ? GalvoDotRuns::parseList(
                    param["galvo_start_comp_gain"].toString(), &gain_ok)
              : runs.gain_us;
      if (!idle_ok || !gain_ok || !runs.setTable(idle, gain)) {
        qWarning() << "[Export] galvo_start_comp_idle / _gain are not two "
                      "lists of one length with ascending idle times; the "
                      "default table is used";
      }
    }
    runs.max_us =
        qMax(0.0, param["galvo_start_comp_max"].toDouble(runs.max_us));
    runs.end_skip_dots =
        qMax(0, param["galvo_end_skip_dots"].toInt(runs.end_skip_dots));
    runs.end_skip_min_run =
        qMax(1, param["galvo_end_skip_min_run"].toInt(runs.end_skip_min_run));
    // us; 0 = the dot's own dwell.
    runs.end_skip_visit_us = qMax(
        0.0, param["galvo_end_skip_visit"].toDouble(runs.end_skip_visit_us));
    runs.short_run_off_factor = qMax(
        0.0, param["galvo_short_run_off_factor"].toDouble(
                 runs.short_run_off_factor));
    // A run is parted by the same blank a jump waits before.
    runs.run_gap_mm = config_.galvo_blank_jump_min;
    g.list_end_wait_us = qMax(
        0.0, param["galvo_list_end_wait"].toDouble(g.list_end_wait_us));
    // Developer: whole-image dot jitter, done by bsl (GalvoParams::dot_jitter_mm).
    g.dot_jitter_mm = qBound(0.0, param["galvo_dot_jitter"].toDouble(g.dot_jitter_mm), 1.0);
    // The card's jump delay. Only a job that sends one of the three has it
    // written into its metadata; any other runs at the card's own window.
    if (param.contains("galvo_jump_delay_min") ||
        param.contains("galvo_jump_delay_max") ||
        param.contains("galvo_jump_delay_limit")) {
      // The player takes whole microseconds, 0..65535, max not below min.
      const double lo = std::round(qBound(
          0.0, param["galvo_jump_delay_min"].toDouble(g.jump_delay_min_us),
          65535.0));
      const double hi = std::round(qBound(
          lo, param["galvo_jump_delay_max"].toDouble(g.jump_delay_max_us),
          65535.0));
      const double limit =
          param["galvo_jump_delay_limit"].toDouble(g.jump_delay_limit_mm);
      g.jump_delay_min_us = lo;
      g.jump_delay_max_us = qMax(lo, hi);
      if (limit > 0) {
        g.jump_delay_limit_mm = limit;
      }
      config_.galvo_jump_delay_set = true;
    }
  }

  if (param.contains("acc_override")) {
    QJsonObject acc_obj = param["acc_override"].toObject();
    if (acc_obj.contains("fill")) {
      config_.fill_acc.updateFromJson(acc_obj["fill"].toObject());
    }
    if (acc_obj.contains("path")) {
      config_.path_acc.updateFromJson(acc_obj["path"].toObject());
    }
  } else if (PATH_ACCELERATION_DATA.contains(hardware_)) {
    config_.path_acc = PATH_ACCELERATION_DATA[hardware_];
  }

  QJsonArray clip = param["mask"].toArray();
  if (clip.size() == 4) {
    config_.workarea_clip.top = clip[0].toDouble();
    config_.workarea_clip.right = clip[1].toDouble();
    config_.workarea_clip.bottom = clip[2].toDouble();
    config_.workarea_clip.left = clip[3].toDouble();
  }

  is_3d_task_ = proc.set_curve_engraving_data(
      param["curve_engraving"].toObject(), config_.job_origin,
      QSizeF(hw_profile.width, hw_profile.length), config_.workarea_clip);
  if (is_3d_task_) {
    if (Z_PREMOVE_DATA.contains(hardware_)) {
      proc.set_z_premove(Z_PREMOVE_DATA[hardware_]);
    }
    config_.z_acc = param["curve_engraving"].toObject()["acceleration"].toDouble(NAN);
  }
}

InwardRect ToolpathExporterFcode::moduleBoundary(LayerModule module) const {
  // A caller that knows the machine's own work range may say so, and then it
  // says so for every module -- what arrives is already the union over them,
  // not one module's strip to be combined with the rest.
  return config_.galvo_boundary.has_value() ? *config_.galvo_boundary
                                            : get_boundary(hardware_, module);
}

InwardRect ToolpathExporterFcode::getClipRect(InwardRect current,
                                              QPointF offset,
                                              LayerModule module,
                                              bool rotary) {
  InwardRect res = {current.top, current.right, current.bottom, current.left};
  if (support_info.MODULES) {
    InwardRect module_clip = moduleBoundary(module);
    // get_boundary is the strip of travel the module costs the gantry. A galvo
    // then reaches half a field past wherever the gantry can put its lens, so
    // the strip it actually costs the drawing is that much smaller -- often
    // nothing at all, since half a field dwarfs the clearance.
    const double reach =
        is_galvo_machine_ && is_galvo_module(module) ? config_.galvo_field_mm / 2 : 0;
    module_clip.right = qMax(module_clip.right - offset.x() - reach, 0.0);
    module_clip.left = qMax(module_clip.left + offset.x() - reach, 0.0);
    if (rotary) {
      module_clip.top = 0;
      module_clip.bottom = 0;
    } else {
      module_clip.top = qMax(module_clip.top + offset.y() - reach, 0.0);
      module_clip.bottom = qMax(module_clip.bottom - offset.y() - reach, 0.0);
    }
    res.top = qMax(res.top, module_clip.top);
    res.right = qMax(res.right, module_clip.right);
    res.bottom = qMax(res.bottom, module_clip.bottom);
    res.left = qMax(res.left, module_clip.left);
  }
  return res;
}

bool ToolpathExporterFcode::convertStack(const QList<LayerPtr>& layers,
                                         QProgressDialog* dialog) {
  // Step 1. Initialize
  QElapsedTimer t;
  t.start();
  Q_ASSERT_X(!layers.empty(), "ToolpathExporterFcode", "Must input at least one layer");
  total_layer_cnt_ = layers.size();
  galvo_gantry_at_.reset();
  galvo_gantry_module_ = -1;

  progress_ = 0;
  dialog_ = dialog;
  if (dialog != nullptr) {
    connect(dialog, &QProgressDialog::canceled, this, &ToolpathExporterFcode::handleCancel);
  }

  for (auto& layer : layers) {
    LayerModule layer_module = LayerModule(layer->module());
    all_modules_.insert(layer_module);
    if (!has_printing_task_)
      has_printing_task_ = is_printing_module(layer_module);
  }

  // Step 2. Handle pre-task
  if (is_v2_) {
    proc.start_task_script_block("xMIN", "0003");
    if (support_info.PRINTING_SCRIPTS) {
      if ((support_info.MODULES && has_printing_task_) ||
          (is_rotary_task_ && config_.enable_rotary_z_move)) {
        // recording the z position
        proc.grbl_system_cmd(1);  // $HZ
        proc.sync_grbl_motion(0);
        if (!(is_rotary_task_ && config_.enable_rotary_z_move)) {
          proc.sync_motion_type2(185, 0.0);  // move back to z position
          proc.sync_grbl_motion(0);
        }
      }
    } else if (is_rotary_task_ && config_.enable_rotary_z_move) {
      homeZAxis();
    }
    proc.miscellaneous_cmd(1);
    if (magic_number_ >= 4 && !has_job_origin_) {
      proc.grbl_system_cmd(0);
    }
  } else {
    proc.home();
  }
  proc.set_toolhead_pwm(0);
  if (is_v2_) {
    backToHome();
  }
  if (is_3d_task_) {
    if (is_v2_) {
      // M137P179q5 to make sure z-axis homed
      proc.sync_motion_type2(179, 5.0);
    }
    if (!isnan(proc.curve_engraving_data->safe_height)) {
      NamedArgs args = NamedArgs().rz(proc.curve_engraving_data->safe_height);
      if (proc.z_premove_.speed) {
        args.f = proc.z_premove_.speed;
      }
      proc.moveto(args);
    }
  }

  // Supporting for spinning axis
  if (is_rotary_task_) {
    proc.set_travel_speed(config_.a_travel_speed, true);
    if (is_v2_) {
      if (!config_.enable_rotary_z_move) {
        proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm + 1).set_is_travel().set_force_y());
        proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm - 1).set_is_travel().set_force_y());
        proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm).set_is_travel().set_force_y());
        proc.pause(false);
      }
      proc.set_a_mode(true);
    } else {
      proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm + 1).set_is_travel());
      proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm - 1).set_is_travel());
      proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm).set_is_travel());
      // Set rotary mode in beambox-firmware
      proc.pause(false);
    }
    proc.set_rotary_axis(config_.spinning_axis_coord_mm);
    if (config_.rotary_y_ratio != 1) {
      proc.set_rotary_y_ratio(config_.rotary_y_ratio);
    }
  }

  // Enable GCode Boost in beambox-firmware
  proc.pause(true);

  if (is_v2_) {
    proc.miscellaneous_cmd(0);
  }

  proc.set_time_est_acc(config_.padding_acc);

  // End of pre-task script
  if (is_v2_) {
    proc.end_task_script_block();
  }
  if (cancelled_) {
    return false;
  }

  // Step 3. check_intersection
  if (!has_job_origin_) {
    if (hasattr(macros, MacroFunc::set_should_retract_table)) {
      QSet<CollisionRegions> res = check_intersection(
          layers, hardware_, all_modules_, config_.padding_acc,
          config_.module_offsets, config_.min_printing_padding,
          config_.min_engraving_padding);
      if (!res.contains(CollisionRegions::FBM2_SLIDING_TABLE)) {
        macros->set_should_retract_table(false);
      }
    }
  }

  // Step 4. Handle each layer in reverse order
  for (auto layer = layers.crbegin(); layer != layers.crend(); layer++) {
    current_layer_ = *layer;
    layer++;
    if (layer != layers.crend() &&
        current_layer_->type() == Layer::Type::Line &&
        (*layer)->type() != Layer::Type::Line &&
        current_layer_->name() + "-filled" == (*layer)->name()) {
      // Swiftray create two layers for line + filled path, handle them together
      current_layer_2_ = *layer;
      qInfo() << "[Export] Handle layers together" << current_layer_->name() << current_layer_2_->name();
    } else {
      layer--;
      current_layer_2_ = nullptr;
    }
    convertLayer();
    if (cancelled_) {
      break;
    }
    total_repeat_times_ = processed_repeat_times_ = 1;
    onProgressChanged(0, true);
    processed_layer_cnt_++;
  }

  if (cancelled_) {
    return false;
  }

  // Step 5. Handle printing test, prespray task if needed
  outputPrintingTestFcode();
  if (cancelled_) {
    return false;
  }

  // Step 6. Write additional metadata
  if (support_info.MODULE_CHECK_METADATA && is_galvo_machine_) {
    // HEXA II galvo: the CO2 galvo head is always fitted, so only the optional
    // MOPA head is checked, the way BM2 checks its 4C / 1064 add-ons.
    bool has_mopa = all_modules_.contains(LayerModule::GALVO_MOPA);
    proc.add_metadata("REQUIRED_HEADTYPE",
                      int(has_mopa ? MachineModules::GALVO_MOPA : MachineModules::NONE));
    // A document without MOPA enabled is laid out for a machine without it: the
    // parked MOPA head costs the gantry more travel than the CO2 one.
    if (config_.expected_module == MachineModules::GALVO_CO2) {
      proc.add_metadata("FORBIDDEN_HEADTYPE", int(MachineModules::GALVO_MOPA));
    }
  } else if (support_info.MODULE_CHECK_METADATA) {
    bool has_4c = all_modules_.contains(LayerModule::PRINTER_4C);
    bool has_1064 = all_modules_.contains(LayerModule::LASER_1064);
    MachineModules required_module = MachineModules::NONE;
    if (has_4c && has_1064) {
      required_module = MachineModules::PRINTER_4C_WITH_1064;
    } else if (has_4c) {
      required_module = MachineModules::PRINTER_4C;
    } else if (has_1064) {
      required_module = MachineModules::LASER_1064;
    }
    proc.add_metadata("REQUIRED_HEADTYPE", int(required_module));
    if (!config_.color_order.isEmpty()) {
      // 4C ink per cartridge slot, so readers can map payload nibble bits back to inks
      proc.add_metadata("COLOR_ORDER", config_.color_order);
    }

    // Always written, as fluxclient does: a plain laser document (NONE) forbids the 4C / 1064
    // add-ons, which the firmware reads as "run on the laser head only".
    MachineModules forbidden_headtype = MachineModules::NONE;
    if (config_.expected_module == MachineModules::NONE) {
      forbidden_headtype = MachineModules::PRINTER_4C_WITH_1064;
    } else if (config_.expected_module == MachineModules::PRINTER_4C) {
      forbidden_headtype = MachineModules::LASER_1064;
    } else if (config_.expected_module == MachineModules::LASER_1064) {
      forbidden_headtype = MachineModules::PRINTER_4C;
    }
    proc.add_metadata("FORBIDDEN_HEADTYPE", int(forbidden_headtype));
  }

  // Step 7. Handle post-task
  if (is_v2_) {
    proc.start_task_script_block("xMIN", "0004");
  }
  if (is_3d_task_ && !isnan(proc.curve_engraving_data->safe_height)) {
    NamedArgs args = NamedArgs().rz(proc.curve_engraving_data->safe_height);
    if (proc.z_premove_.speed) {
      args.f = proc.z_premove_.speed;
    }
    proc.moveto(args);
    // Clear curve engraving data to avoid z moving when homing
    proc.clear_curve_engraving_data();
  }
  if (is_rotary_task_) {
    if (is_v2_) {
      if (config_.enable_rotary_z_move) {
        proc.moveto(NamedArgs().rz(1));
      }
      proc.moveto(NamedArgs().ry(config_.spinning_axis_coord_mm).set_is_travel());
      proc.moveto(NamedArgs().ry(config_.home_pos.y()).set_is_travel().set_force_y());
      proc.sync_grbl_motion(36);
      proc.set_a_mode(false);
      backToHome();
    } else {
      proc.moveto(NamedArgs().rx(0).ry(config_.spinning_axis_coord_mm).set_is_travel());
    }
    if (config_.rotary_y_ratio != 1) {
      proc.set_rotary_y_ratio(1);
    }
  } else {
    backToHome();
  }
  proc.write_boundary_to_metadata();
  if (is_v2_) {
    if (is_rotary_task_ && config_.enable_rotary_z_move) {
      proc.sync_motion_type2(185, 0.0);
    } else {
      proc.sync_motion_type2(179, 3.0);
    }
    proc.end_task_script_block();
    proc.end_content();
    proc.write_post_config(post_config_);
  }
  proc.terminated();
  qInfo() << "[Export] Took " << t.elapsed() << " milliseconds";
  return true;
}

void ToolpathExporterFcode::convertLayer() {
  qInfo() << "[Export] convert layer: " << current_layer_->name();
  layer_repeat_ = current_layer_->repeat();
  total_repeat_times_ = layer_repeat_;  // For processing progress
  processed_repeat_times_ = 0;
  element_cnt_[0] = 0, element_cnt_[1] = 0;
  if (!current_layer_->isVisible() || total_repeat_times_ == 0) {
    progress_++;
    onProgressChanged(0, true);
    return;
  }

  current_layer_id_++;
  galvo_layer_parked_ = false;
  layer_module_ = support_info.MODULES ? LayerModule(current_layer_->module())
                                       : LayerModule::UNIVERSAL_LASER;
  // A layer of another module moves the gantry on its own account (its work,
  // or the transition to it): the last galvo park says nothing after that.
  if (static_cast<int>(layer_module_) != galvo_gantry_module_) {
    galvo_gantry_at_.reset();
    galvo_gantry_module_ = static_cast<int>(layer_module_);
  }
  is_printing_layer_ = is_printing_module(layer_module_);
  is_uv_layer_ = is_uv_module(layer_module_);
  is_laser_layer_ = !is_printing_layer_ && !is_uv_layer_;
  layer_is_galvo_ = is_galvo_machine_ && is_laser_layer_ &&
                    is_galvo_module(layer_module_);
  layer_galvo_auto_ = layer_is_galvo_ && current_layer_->galvoTiling() ==
                                             Layer::GalvoTiling::Auto;
  layer_galvo_by_object_ =
      layer_is_galvo_ &&
      current_layer_->galvoTiling() != Layer::GalvoTiling::Grid;
  layer_pwm_scale_ = 1 - current_layer_->minPower() / current_layer_->power();
  if (layer_pwm_scale_ <= 0) {
    layer_pwm_scale_ = 1;
  }
  layer_speed_ = qMax(is_printing_layer_ ? current_layer_->printingSpeed()
                                         : current_layer_->speed(),
                      config_.min_speed) * 60;  // mm/min
  if (is_3d_task_ && config_.curve_speed_limit > 0 &&
      layer_speed_ > config_.curve_speed_limit) {
    layer_speed_ = config_.curve_speed_limit;
  }
  layer_path_speed_ = layer_speed_;
  if (config_.vector_speed_limit > 0 &&
      layer_path_speed_ > config_.vector_speed_limit) {
    layer_path_speed_ = config_.vector_speed_limit;
  }
  layer_backlash_ = config_.enable_custom_backlash
                        ? current_layer_->xBacklash()
                        : get_backlash_compensation(hardware_, layer_speed_, config_.expected_module);
  if (is_3d_task_) {
    // curve_engraving_z_speed_limit
    double curve_z_limit = current_layer_->ceZLimit();
    if (curve_z_limit > 0) {
      QString key = "z_speed_limit";
      proc.set_curve_engraving_data_by_key(key, curve_z_limit);
    }
  }

  if (is_v2_) {
    proc.write_string("TASK", 4);
  }
  // transition script
  if (is_v2_) {
    proc.start_task_script_block("TRAN", nullptr);
    if (support_info.MODULES) {
      if (support_info.MODULE_TRANSITION) {
        if (is_rotary_task_ && config_.enable_rotary_z_move) {
          proc.moveto(NamedArgs().rz(1));
        }
        QPointF tran_pos;
        if (has_job_origin_) {
          tran_pos = QPointF(0, 0);
        } else if (hw_profile.tran_pos.has_value()) {
          tran_pos = *hw_profile.tran_pos;
        } else {
          tran_pos = QPointF(hw_profile.width / 2, hw_profile.length / 2);
        }
        if (is_rotary_task_ && config_.enable_rotary_z_move) {
          proc.moveto(NamedArgs().ry(config_.home_pos.y()).set_is_travel().set_force_y());
          proc.moveto(NamedArgs().rx(tran_pos.x()).set_is_travel().set_force_y());
          proc.moveto(NamedArgs().ry(tran_pos.y()).set_is_travel().set_force_y());
        } else {
          proc.moveto(NamedArgs().rx(tran_pos.x()).ry(tran_pos.y()).set_is_travel().set_force_y());
          proc.sync_motion_type2(179, 3.0);
        }
      }
      proc.sync_grbl_motion(0);
      if (support_info.MODULE_TRANSITION) {
        proc.flux_custom_cmd(168);
        proc.flux_custom_cmd(174);
      }
      proc.user_selection_cmd(0);
      if (support_info.MODULE_TRANSITION) {
        if (!has_job_origin_) {
          proc.grbl_system_cmd(0);
        }
        proc.sync_grbl_motion(0);
      }
      proc.miscellaneous_cmd(0);
    }
    proc.end_task_script_block();
  }

  if (support_info.MODULES) {
    layer_offset_ = config_.module_offsets.value(layer_module_);
  } else if (config_.enable_diode && current_layer_->isUseDiode()) {
    layer_offset_ = config_.diode_offset;
  } else {
    layer_offset_ = QPointF(0, 0);
  }

  if (is_v2_) {
    proc.start_task_script_block("MAIN", nullptr);
    if (is_rotary_task_) {
      if (config_.enable_rotary_z_move) {
        proc.set_rotary_wait_move(true, config_.spinning_axis_coord_mm - layer_offset_.y());
      } else {
        proc.moveto(NamedArgs()
                        .ry(config_.spinning_axis_coord_mm - layer_offset_.y())
                        .set_is_travel()
                        .set_force_y());
      }
      layer_offset_.setY(0);
    } else {
      proc.sync_motion_type2(179, 2.0);
    }
    proc.sync_grbl_motion(0);
    proc.miscellaneous_cmd(1);
  }
  if (config_.enable_diode) {
    proc.set_toolhead_laser_module(current_layer_->isUseDiode());
  }

  layer_clip_ = getClipRect(config_.workarea_clip, layer_offset_, layer_module_, is_rotary_task_);
  if (has_job_origin_) {
    // perform after clip rect calculation
    layer_offset_ += config_.job_origin;
  }

  float layer_height = current_layer_->targetHeight();
  float focus = current_layer_->focus();
  float focus_step = current_layer_->focusStep();
  bool has_focus_adjust = support_info.REL_Z_MOVE && !is_printing_layer_ &&
                          (focus > 0 || focus_step > 0);
  int laser_frequency_hz = support_info.LASER_FREQUENCY && layer_module_ == LayerModule::UNIVERSAL_LASER
                               ? qRound(current_layer_->laserFrequency() * 1000)
                               : 0;
  if (has_focus_adjust && focus > 0) {
    proc.sync_motion_type2(184, focus);
  } else if (config_.enable_autofocus && layer_height > 0) {
    if (!did_home_z_) {
      homeZAxis();
      did_home_z_ = true;
    }
  }

  proc.set_toolhead_pwm(-current_layer_->power() / 100);

  int laser_air_assist = -1;  // -1: not set (printing, uv)
  proc.set_is_main_task(true);
  if (is_printing_layer_ || is_uv_layer_) {
    layer_color_ = get_color(current_layer_->color().name());
    convertPrintingLayer();
  } else {
    preprocessLaserLayer();

    if (support_info.LASER_DELAY) {
      int laser_delay = current_layer_->laserDelay();
      if (laser_delay == 0) {
        laser_delay = get_laser_delay(hardware_, config_.watt, layer_speed_ / 60.0);
      }
      if (laser_delay > 0) {
        proc.sync_motion_type2(153, laser_delay);
      }
    }
    if (laser_frequency_hz > 0) {
      proc.sync_motion_type2(158, laser_frequency_hz);
    }
    laser_air_assist = current_layer_->airAssist();
    float z_step = current_layer_->stepHeight();
    for (int r = 0; r < layer_repeat_; r++) {
      processed_repeat_times_ = r;  // For processing progress
      if (has_focus_adjust && focus_step > 0 && r > 0) {
        proc.sync_motion_type2(184, focus_step);
      } else if (config_.enable_autofocus && layer_height > 0) {
        float target_z = 17.0 - layer_height - config_.z_offset + r * z_step;
        target_z = round(qMax(0.0f, qMin(17.0f, target_z)) * 100) / 100;
        proc.moveto(NamedArgs().rz(target_z));
      }
      if (layer_is_galvo_) {
        convertGalvoLaserLayer();
      } else {
        convertLaserLayer();
      }
      proc.set_toolhead_pwm(0);
    }
    // Their factories hold the layer's images; nothing after the repeats needs them.
    galvo_clusters_.clear();
    galvo_stitched_.reset();
    proc.moveto(NamedArgs().rs(0));
    if (has_focus_adjust && focus_step > 0 && layer_repeat_ > 1) {
      float total_moved = (layer_repeat_ - 1) * focus_step;
      proc.sync_motion_type2(184, -total_moved);
    }
  }
  proc.set_is_main_task(false);

  if (has_focus_adjust && focus > 0) {
    proc.sync_motion_type2(184, -focus);
  }
  if (laser_frequency_hz > 0) {
    // reset to machine default
    proc.sync_grbl_motion(159);
  }
  if (is_v2_) {
    proc.end_task_script_block();
  }
  if (is_v2_) {
    // Write task info
    QJsonObject submodule{{"color", "None"}};
    QString submodule_type = "None";
    if (layer_module_ == LayerModule::PRINTER) {
      submodule_type = "Solvent";
      submodule["color"] = COLOR_NAME_MAP.value(layer_color_, "black");
    }
    submodule["type"] = submodule_type;
    QJsonObject task_info{
        {"idx", current_layer_id_},
        {"name", convertUnicode(current_layer_->name())},
        // Note: Force head_type to 4C for UV layer
        {"head_type", int(is_uv_layer_ ? LayerModule::PRINTER_4C : layer_module_)},
        {"display_color", current_layer_->color().name().toUpper()},
        {"submodule", submodule}};
    proc.write_task_info(task_info);
    writePreviewImage();
    // Update post script
    bool need_transition = false;
    if (support_info.PRINTING_SCRIPTS) {
      if (last_module_ == LayerModule::NONE) {
        // first layer
        need_transition = true;
      } else if (last_module_ != layer_module_) {
        need_transition = true;
      }
    } else if ((last_module_ != layer_module_) ||
               (last_module_ == LayerModule::PRINTER &&
                (last_color_ != layer_color_ ||
                 last_sub_type_ != submodule_type))) {
      need_transition = true;
    }
    QJsonObject layer_post_config = {
        {"idx", current_layer_id_},
        {"tran", need_transition ? 1 : 0},
        {"feedrate", std::round(layer_speed_ / 6) / 10},  // mm/s with one decimal place
    };
    if (laser_air_assist >= 0) {
      layer_post_config.insert("air_assist", laser_air_assist * 10);
    }
    post_config_.append(layer_post_config);
    last_module_ = layer_module_;
    last_color_ = layer_color_;
    last_sub_type_ = submodule_type;
  }
}

void ToolpathExporterFcode::preprocessLaserLayer() {
  /*
  Note: For laser layers, objects are processed in the following order:
    1. (first layer) paths: sorted and optimized by PathUtils
    2. (second layer) filled paths: draw all paths with one factory and handled
  by get_bounding_boxes
    3. (second layer) bitmaps: sorted in reverse order, each bitmap handled
  separately
  */

  layer_is_high_quality_ = current_layer_->isHighQuality() && hardware_ == HardwareType::RF;
  int dpmm_y = current_layer_->dpmm() > 0 ? current_layer_->dpmm()
                                          : 10;  // fallback to medium
  int dpmm_x = qMin(dpmm_y, hw_profile.max_pixel_per_mm_x);

  layer_texture_enabled_ = current_layer_->hasTexture();
  if (layer_texture_enabled_) {
    layer_texture_params_ = {
        current_layer_->textureMode(),
        current_layer_->textureRandomIntensity(),
        current_layer_->textureStripeAngle(),
        current_layer_->textureStripeInterval(),
        current_layer_->textureStripeIntensity(),
        1.0 / dpmm_x,
        1.0 / dpmm_y,
    };
  }

  // use y to determine auto shrink or not because dpmm_y >= dpmm_x
  int kernel_size_y = dpmm_y >= 10 ? std::round(2 * config_.engraving_erode * dpmm_y) + 1 : 0;
  if (kernel_size_y > 1) {
    int kernel_size_x = dpmm_x >= 10 ? std::round(2 * config_.engraving_erode * dpmm_x) + 1 : 1;
    kernel_ = cv::getStructuringElement(cv::MORPH_ELLIPSE,
                                        cv::Size(kernel_size_x, kernel_size_y));
  } else {
    kernel_.release();
  }

  FactoryKwargs kwargs;
  kwargs.workspaces = &workspaces_;
  kwargs.proc = &proc;
  kwargs.offset = layer_offset_;
  kwargs.pixel_per_mm = dpmm_y;
  kwargs.work_area_mm = work_area_mm_;
  kwargs.clip_rect_mm = layer_clip_;
  kwargs.onProgressChanged = [this](double v, bool a) {
    this->onProgressChanged(v, a);
  };
  kwargs.split_bbox = config_.enable_segmentation;
  kwargs.one_way = current_layer_->isOneWayEngraving() ||
                   layer_is_high_quality_ ||
                   (config_.enable_diode && current_layer_->isUseDiode() &&
                    config_.is_diode_one_way_engraving);
  kwargs.one_way_reversed = current_layer_->isOneWayEngravingReversed();
  if (layer_is_high_quality_ && !current_layer_->isOneWayEngraving()) {
    qInfo() << "High quality: force one-way engraving";
  }
  kwargs.fg_pwm_limit = hw_profile.fg_pwm_limit;

  // Note: convert path without dpmm_x
  laser_kwargs_ = kwargs;
  if (layer_is_galvo_) {
    createGalvoFactories();
  } else {
    laser_path_factory_ = std::make_unique<LaserPathFactory>(kwargs);
    laser_path_factory_->set_loop_compensation(config_.loop_compensation);
    laser_path_factory_->set_use_ga(config_.use_ga_reorder);
    laser_hatch_factory_.reset();
    laser_raster_factory_.reset();
    laser_depth_factory_.reset();
  }
  kwargs.pixel_per_mm_x = dpmm_x;
  factory_ = std::make_unique<LaserBitmapFactory>(kwargs);
  laser_filled_factory_ = std::make_unique<LaserBitmapFactory>(kwargs);
  laser_filled_factory_->set_default_workspace(1);

  setTransform();
  laser_bitmaps_.clear();
  galvo_clusters_.clear();
  galvo_stitched_.reset();
  if (layer_galvo_by_object_) {
    // Each stop gets factories of its own instead of sharing the layer's.
    const LayerPtr line_layer = current_layer_;
    if (planGalvoObjectClusters(line_layer, current_layer_2_)) {
      // Leave current_layer_ where the shared pass below would have.
      if (current_layer_2_) {
        current_layer_ = current_layer_2_;
      }
      onProgressChanged(0.05, true);
      return;
    }
    // An Auto layer with nothing to keep whole is a grid layer, down to the
    // order its shapes reach the factories: take the shared pass.
    layer_galvo_by_object_ = false;
  }
  // First pass: Generate path list and bitmap list and draw filled path with
  // factory
  convert_target_ = ConvertTarget::NON_BITMAP;
  for (auto& shape : current_layer_->children()) {
    convertShape(shape);
  }
  if (current_layer_2_) {
    current_layer_ = current_layer_2_;
    for (auto& shape : current_layer_->children()) {
      convertShape(shape);
    }
  }

  // Note: do this only for filled paths, bitmaps will be handled when
  // converting
  auto workspace = laser_filled_factory_->get_workspace();
  if (!workspace->get_dirty_area().isEmpty()) {
    dilateBinaryBitmap(workspace->get_bitmap());
    texturizeLaserImage(workspace->get_bitmap(), true);
  }

  if (this->cancelled_)
    return;

  element_cnt_[0] = laser_path_factory_->get_size();
  if (laser_filled_factory_->is_workspace_valid()) {
    element_cnt_[1] += 1;
  }
  total_element_cnt_ = element_cnt_[0] + element_cnt_[1];

  onProgressChanged(0.05, true);
}

void ToolpathExporterFcode::convertLaserLayer() {
  convert_target_ = ConvertTarget::NON_BITMAP;
  // Part 1: Generate path fcode
  outputLayerPathFcode();
  if (this->cancelled_)
    return;
  onProgressChanged(0.05 + 0.95 * element_cnt_[0] / total_element_cnt_, true);

  // Part 2: Generate filled path fcode
  outputBitmapFcode();
  if (this->cancelled_)
    return;
  onProgressChanged(
      0.05 + 0.95 * (element_cnt_[0] + element_cnt_[1]) / total_element_cnt_,
      true);

  // Second pass
  // Part 3: Generate bitmap fcode
  convert_target_ = ConvertTarget::BITMAP_ONLY;
  for (auto& shape : laser_bitmaps_) {
    // Note: Bitmap list is already reversed for first-depth shapes
    // When converting group, reverse order of children and ignore paths
    convertShape(shape);
  }
}

void ToolpathExporterFcode::emitGalvoSeamMarks(const GalvoBlock& block,
                                               const QVector<GalvoBlock>& blocks,
                                               const QRectF& around) {
  GalvoListWriter* galvo = proc.galvo();
  // Laid like the dithered image's own dots, so they mark whatever it marks.
  // Not galvo->params().dotting_time_us: the raster factory sets that only
  // while it lays an image and puts it back to 0 after, and the ticks come
  // before the content.
  double dwell = laser_raster_factory_ ? laser_raster_factory_->dotting_time() : 0;
  if (dwell <= 0) {
    dwell = galvo->params().dotting_time_us;
  }
  if (dwell <= 0) {
    qWarning() << "[Export] galvo seam marks: the layer has no dotting time to"
                  " mark them with -- none marked";
    return;
  }
  constexpr double kGapMm = 1;        // from the content's edge
  constexpr double kLineTickMm = 3;   // on the lattice line
  constexpr double kBandTickMm = 1.5; // on an edge of the blend band
  constexpr double kPitchMm = 0.025;  // two rows of dots this far apart
  const double half_field = config_.galvo_field_mm / 2;
  // Every seam once: the right edge of a block with a neighbour there is a
  // vertical seam, the bottom edge one with a neighbour below a horizontal one.
  auto unique = [](QVector<double> v) {
    std::sort(v.begin(), v.end());
    QVector<double> out;
    for (double x : v) {
      if (out.isEmpty() || x - out.last() > kGalvoSeamEpsilonMm) out.append(x);
    }
    return out;
  };
  QVector<double> xs, ys;
  for (const GalvoBlock& b : blocks) {
    if (b.has_right) xs.append(b.region.right());
    if (b.has_bottom) ys.append(b.region.bottom());
  }
  xs = unique(xs);
  ys = unique(ys);
  const double vband = config_.galvo_kpass ? config_.galvo_kpass_params.vseam_blend : 0;
  const double hband = config_.galvo_kpass ? config_.galvo_kpass_params.hseam_blend : 0;
  struct Tick {
    QPointF from;
    QPointF to;  // along one axis only
  };
  QVector<Tick> ticks;
  auto across = [&](double at, double band, bool vertical) {
    QVector<QPair<double, double>> lines = {{at, kLineTickMm}};
    if (band > 0) {
      lines.append({at - band / 2, kBandTickMm});
      lines.append({at + band / 2, kBandTickMm});
    }
    for (const auto& [pos, len] : lines) {
      if (vertical) {
        ticks.append({{pos, around.top() - kGapMm - len}, {pos, around.top() - kGapMm}});
        ticks.append({{pos, around.bottom() + kGapMm}, {pos, around.bottom() + kGapMm + len}});
      } else {
        ticks.append({{around.left() - kGapMm - len, pos}, {around.left() - kGapMm, pos}});
        ticks.append({{around.right() + kGapMm, pos}, {around.right() + kGapMm + len, pos}});
      }
    }
  };
  for (double x : xs) across(x, vband, true);
  for (double y : ys) across(y, hband, false);

  // A tick goes to the block whose tile holds its middle -- on a seam line,
  // the one to the left or above -- or, outside the lattice, to the nearest.
  auto owner = [&](const QPointF& mid) {
    const QPointF probe = mid - QPointF(kGalvoSeamEpsilonMm * 10, kGalvoSeamEpsilonMm * 10);
    int best = -1;
    double best_d = 0;
    for (int i = 0; i < blocks.size(); i++) {
      const QRectF& r = blocks[i].region;
      const double dx = qMax(qMax(r.left() - probe.x(), 0.0), probe.x() - r.right());
      const double dy = qMax(qMax(r.top() - probe.y(), 0.0), probe.y() - r.bottom());
      const double d = std::hypot(dx, dy);
      if (best < 0 || d < best_d - kGalvoSeamEpsilonMm) {
        best = i;
        best_d = d;
      }
    }
    return best;
  };
  galvo->clear_clip_rect();  // the ticks lie outside every tile's content
  // The ticks show where the seam is: the whole-image jitter, if any, is for
  // the picture alone, so it waits until they are done.
  galvo->setDotJitterActive(false);
  int marked = 0;
  for (const Tick& t : ticks) {
    const int i = owner((t.from + t.to) / 2);
    if (i < 0 || blocks[i].col != block.col || blocks[i].row != block.row) {
      continue;
    }
    const QPointF park = block.park;
    if (qMax(std::abs(t.from.x() - park.x()), std::abs(t.to.x() - park.x())) > half_field ||
        qMax(std::abs(t.from.y() - park.y()), std::abs(t.to.y() - park.y())) > half_field) {
      qWarning() << "[Export] galvo seam mark" << t.from << "->" << t.to
                 << "is outside the field of the block at" << park << "-- skipped";
      continue;
    }
    const bool vertical = std::abs(t.to.x() - t.from.x()) < kGalvoSeamEpsilonMm;
    const double len = vertical ? t.to.y() - t.from.y() : t.to.x() - t.from.x();
    const int n = qMax(1, int(std::round(len / kPitchMm)));
    const QPointF step = vertical ? QPointF(0, kPitchMm) : QPointF(kPitchMm, 0);
    const QPointF row = vertical ? QPointF(kPitchMm, 0) : QPointF(0, kPitchMm);
    for (int r = 0; r < 2; r++) {
      galvo->beginDotRun(t.from + row * (r - 0.5), step, dwell);
      for (int k = 0; k <= n; k++) {
        galvo->dotAt(k);
      }
      galvo->endDotRun();
    }
    marked++;
  }
  galvo->setDotJitterActive(true);
  if (blocks.size() > 1) {
    galvo->set_clip_rect(block.clip);
  }
  if (marked > 0) {
    qInfo() << "[Export] galvo block" << block.col << block.row << "marks"
            << marked << "seam tick(s)";
  }
}

void ToolpathExporterFcode::emitGalvoBlocks(
    const QVector<GalvoBlock>& blocks,
    const std::function<void()>& emit_content,
    double progress_from,
    double progress_to,
    bool centre_when_done,
    const QRectF& seam_marks_around) {
  GalvoListWriter* galvo = proc.galvo();
  const double half_field = config_.galvo_field_mm / 2;
  // The extent of the lattice, which a dithered raster needs: to work out who
  // owns a site it weighs its neighbours too, and a cell at the edge of the
  // lattice has fewer of them.
  int min_col = 0, max_col = 0, min_row = 0, max_row = 0;
  if (!blocks.isEmpty()) {
    min_col = max_col = blocks.first().col;
    min_row = max_row = blocks.first().row;
    for (const GalvoBlock& block : blocks) {
      min_col = qMin(min_col, block.col);
      max_col = qMax(max_col, block.col);
      min_row = qMin(min_row, block.row);
      max_row = qMax(max_row, block.row);
    }
  }
  // Where the gantry may stand, for the backlash approach below.
  const QRectF travel = galvoHeadTravel();
  for (int i = 0; i < blocks.size(); i++) {
    const GalvoBlock& block = blocks[i];
    const QPointF centre = block.park;
    // Park the gantry, then wait for the motion to finish before anything goes
    // to the galvo board. Without the sync the ok is only an ack, not a
    // completed move (§10 step 2). This runs on the block's first record, so a
    // tile the drawing never reaches costs no head travel -- most of them do
    // not, once a sparse drawing is tiled across the bed.
    galvo->beginBlock(centre, half_field, [this, centre, block, travel]() {
      if (config_.galvo_tile_pause > 0 && galvo_layer_parked_) {
        // Between two tiles that both have work, for the exhaust.
        proc.sleep(config_.galvo_tile_pause);
      }
      galvo_layer_parked_ = true;
      if (block.has_approach) {
        // Every park stands where moving +Y and then +X leaves the gantry.
        // An axis backs off first only when it would otherwise arrive moving
        // minus (generators/galvo-approach.h): Y, then X. No sync here: the
        // moves run in order, and only the park itself has to have landed
        // before the galvo board starts.
        const GalvoApproach a = planGalvoApproach(
            centre, galvo_gantry_at_, config_.galvo_backlash_x,
            config_.galvo_backlash_y, travel, kGalvoBacklashTravelClearanceMm,
            kGalvoSeamEpsilonMm);
        if (a.back_y) {
          proc.moveto(NamedArgs()
                          .rx(a.back_x ? a.ax : centre.x())
                          .ry(a.ay)
                          .set_is_travel());
        }
        if (a.back_x) {
          proc.moveto(NamedArgs().rx(a.ax).ry(centre.y()).set_is_travel());
        }
      }
      proc.moveto(NamedArgs().rx(centre.x()).ry(centre.y()).set_is_travel());
      proc.sync_grbl_motion(0);
      galvo_gantry_at_ = centre;
    });
    galvo->beginList();
    if (blocks.size() > 1) {
      galvo->set_clip_rect(block.clip);
    }
    if (laser_raster_factory_ || laser_depth_factory_) {
      // Raster works to a band wider than its cell and settles ownership of
      // each site by weight, so a seam interlocks rather than butting up. A
      // dithered image fades across it site by site; a run changes hands in
      // coarser stretches, since alternating per pixel would shred it.
      LaserRasterGalvoFactory::Blend blend;
      // Whether either path blends is settled per path further in, from its own
      // overlap; this only says the lattice has more than one block to blend
      // between.
      blend.active = blocks.size() > 1;
      // The layer's own switches, not the factory's one_way: that one is also
      // forced on by settings a galvo layer does not have.
      blend.one_way = current_layer_->isOneWayEngraving();
      blend.one_way_reversed = current_layer_->isOneWayEngravingReversed();
      blend.step = config_.galvo_block_size;
      blend.col = block.col;
      blend.row = block.row;
      blend.min_col = min_col;
      blend.max_col = max_col;
      blend.min_row = min_row;
      blend.max_row = max_row;
      blend.dot_overlap = config_.galvo_dot_blend_overlap;
      blend.dot_profile = config_.galvo_dot_blend_profile;
      blend.dot_grain = config_.galvo_dot_blend_grain;
      blend.line_overlap = config_.galvo_line_blend_overlap;
      blend.line_profile = config_.galvo_line_blend_profile;
      blend.segment_length = config_.galvo_line_blend_segment;
      blend.line_emission = config_.galvo_line_blend_emission;
      blend.band_dots = config_.galvo_band_dots;
      blend.dot_process = config_.galvo_dot_process;
      blend.kpass.enabled = config_.galvo_kpass;
      blend.kpass.params = config_.galvo_kpass_params;
      blend.kpass.pass_pause = config_.galvo_pass_pause;
      blend.kpass.half_field = half_field;
      blend.blank_jump_wait = config_.galvo_blank_jump_wait;
      blend.blank_jump_min = config_.galvo_blank_jump_min;
      if (laser_raster_factory_) {
        laser_raster_factory_->set_blend(blend);
      }
      if (laser_depth_factory_) {
        laser_depth_factory_->set_blend(blend);
      }
    }
    if (config_.galvo_mark_seams && blocks.size() > 1 &&
        !seam_marks_around.isEmpty()) {
      emitGalvoSeamMarks(block, blocks, seam_marks_around);
    }
    emit_content();
    galvo->clear_clip_rect();
    // Park the mirrors centred after every block that engraved something, so
    // they are centred when the last of the galvo work is done whichever block
    // that turns out to be. It used to be done once, in the last block planned
    // -- and a planned block can turn out empty (a seam may give all of a
    // tile's dots to its neighbour), in which case the centring opened its list
    // and the gantry went there for nothing but that. A block with no work is
    // not started at all now.
    if (centre_when_done && galvo->block_started()) {
      galvo->returnToCentre();
    }
    galvo->endBlock();  // closes the last list: DISABLE_LASER + SET_END_OF_LIST(ms)

    // §15-S8: the galvo's own travel belongs in travel_dist too.
    proc.add_travel_dist(galvo->block_distance_mm());
    if (this->cancelled_) {
      return;
    }
    onProgressChanged(progress_from + (progress_to - progress_from) *
                                          (i + 1.0) / blocks.size(),
                      true);
  }
}

void ToolpathExporterFcode::convertGalvoDepthBitmaps(const GalvoBlock* fixed_block,
                                                     bool centre_when_done,
                                                     double progress_from,
                                                     double progress_to) {
  if (galvo_depth_bitmaps_.isEmpty() || !laser_depth_factory_) {
    return;
  }
  // A layer tiled by object has its stop already, and its approach is made
  // once: by whichever pass reaches the stop first.
  std::optional<GalvoBlock> fixed;
  if (fixed_block) {
    fixed = *fixed_block;
  }
  // Depth is cut as a stack of binary passes, each one taking a little more of
  // the image than the last, with the head dropping between them -- the same
  // shape as ToolpathExporter::rasterBitmapDepthMode(). It is the gcode
  // treatment rather than the fcode PWM one because a galvo has no per-pixel
  // power to modulate.
  const double span = (progress_to - progress_from) / galvo_depth_bitmaps_.size();
  double progress = progress_from;
  int remaining = galvo_depth_bitmaps_.size();
  for (const BitmapShape* bmp : galvo_depth_bitmaps_) {
    remaining--;
    QTransform transform =
        global_transform_ * laser_depth_factory_->get_transform();
    QRectF bbox_px = transform.mapRect(bmp->boundingRect());
    transform = bmp->transform() * transform;
    QImage image = bmp->sourceImage()
                       .transformed(transform, Qt::SmoothTransformation)
                       .convertToFormat(QImage::Format_ARGB32);
    bbox_px.setWidth(image.width());
    bbox_px.setHeight(image.height());
    // The pixel range decides the thresholds, and it is taken before the
    // transparency is flattened: a transparent corner is not part of the
    // picture and must not drag the lightest value to white. Done here rather
    // than through findMinMaxPixel(), which reads QRgb and so insists on an
    // ARGB32 image that is already grey.
    int darkest = 256;
    int lightest = 0;
    for (int y = 0; y < image.height(); y++) {
      const QRgb* row = reinterpret_cast<const QRgb*>(image.constScanLine(y));
      for (int x = 0; x < image.width(); x++) {
        if (qAlpha(row[x]) == 0) {
          continue;
        }
        const int grey = qGray(row[x]);
        darkest = qMin(darkest, grey);
        lightest = qMax(lightest, grey);
      }
    }
    if (darkest > 255) {
      continue;  // nothing but transparency
    }
    clearTransparent(&image);
    image = image.convertToFormat(QImage::Format_Grayscale8);
    const int passes = qMax(bmp->depthPass(), 1);
    const double z_step = bmp->depthZStep();
    const double threshold_step = double(lightest - darkest) / passes;
    qInfo() << "[Export] Galvo depth bitmap: pixels" << darkest << ".."
            << lightest << "over" << passes << "pass(es), z step" << z_step;

    laser_depth_factory_->clear();
    laser_depth_factory_->add_bitmap(image, bbox_px, false);
    QVector<GalvoBlock> blocks =
        fixed ? QVector<GalvoBlock>{*fixed}
              : planGalvoBlocks(laser_depth_factory_->get_bounds_mm());

    bool transposed = false;
    for (int pass = 0; pass < passes; pass++) {
      if (pass != 0 && z_step != 0) {
        // Between passes, and so outside any block: Z never reaches the galvo
        // board (§4.4), and this is the only place the gantry can take it.
        proc.sync_motion_type2(184, -z_step);
      }
      const int threshold =
          passes <= 1 ? (lightest + darkest) / 2
                      : int(lightest - pass * threshold_step);
      emitGalvoBlocks(
          blocks,
          [&]() {
            laser_depth_factory_->generate_task_code(layer_speed_, threshold,
                                                     transposed);
          },
          progress + span * pass / passes,
          progress + span * (pass + 1.0) / passes,
          centre_when_done && remaining == 0 && pass == passes - 1);
      if (this->cancelled_) {
        return;
      }
      if (fixed) {
        fixed->has_approach = false;
        blocks.first().has_approach = false;
      }
      // Cross the passes over each other, as the gcode depth pass does.
      transposed = !transposed;
    }
    if (passes > 1 && z_step != 0) {
      // Put the head back where the layer left it, so a second depth bitmap
      // does not start out of focus.
      proc.sync_motion_type2(184, z_step * (passes - 1));
    }
    progress += span;
  }
}

void ToolpathExporterFcode::prepareGalvoBitmaps() {
  if (!laser_raster_factory_ || laser_bitmaps_.isEmpty()) {
    return;
  }
  // The same second pass the gantry path runs, except convertBitmap hands the
  // images to the raster factory instead of painting them into a workspace.
  const ConvertTarget previous = convert_target_;
  convert_target_ = ConvertTarget::BITMAP_ONLY;
  setTransform();
  for (auto& shape : laser_bitmaps_) {
    convertShape(shape);
    if (this->cancelled_) {
      break;
    }
  }
  convert_target_ = previous;
}

void ToolpathExporterFcode::applyGalvoLayerParams() {
  GalvoParams& g = proc.galvo()->params();
  g = config_.galvo_params;  // start from the machine baseline every layer
  // A parameter test coupon's layer carries its own values for some of them.
  // Before the Mopa branch below, which switches the dot run handling off
  // whatever a layer asks for.
  if (!current_layer_->galvoOverrides().isEmpty()) {
    const QStringList ignored =
        applyGalvoLayerOverrides(g, current_layer_->galvoOverrides());
    if (!ignored.isEmpty()) {
      qWarning() << "[Export] layer" << current_layer_->name()
                 << "galvo overrides not applied:" << ignored;
    }
  }
  g.mark_speed_mm_s = layer_path_speed_ / 60;  // mm/min -> mm/s
  g.power_pct = current_layer_->power();
  // Layer frequency is in kHz, so the period is 1000 / f microseconds. This is
  // the same conversion the execution end makes for the text "Q" command.
  int frequency_khz = current_layer_->frequency();
  if (frequency_khz > 0) {
    g.pulse_period_us = 1000.0 / frequency_khz;
  }
  if (layer_module_ == LayerModule::GALVO_MOPA) {
    // The Mopa head carries its own width on opcode 12's third parameter (ns),
    // set once here for the layer. Its second parameter stays at the value the
    // execution end has always used for this head.
    g.derive_pulse_from_power = false;
    g.mopa_pulse_ns = current_layer_->pulseWidth();
    // Standby is pre-ionization, which is a CO2 notion; the Mopa head skips the
    // call, as the text path did before it was removed.
    g.emit_standby = false;
    // So are the start and end handling of dot runs and the list-end wait:
    // they answer a glass tube's slow rise and afterglow, measured on the CO2
    // head only.
    g.dot_runs.start_comp = false;
    g.dot_runs.end_skip_dots = 0;
    g.dot_runs.short_run_off_factor = 0;
    g.list_end_wait_us = 0;
  } else {
    // The CO2 head has no separate power input: its duty cycle is the power, so
    // the writer derives opcode 12's second parameter and re-sends it whenever
    // power moves. The third parameter means nothing here; 1 is the SDK floor.
    g.derive_pulse_from_power = true;
    g.mopa_pulse_ns = 1;
  }
  // Dotting is not a vector-path setting: on the old text path it was armed
  // only around gradient bitmaps. Raster has no galvo path in phase 1 (§19.5),
  // so nothing here ever dots and layer dottingTime() stays unread.
  g.dotting_time_us = 0;
  double wobble_step = current_layer_->wobbleStep();
  double wobble_diameter = current_layer_->wobbleDiameter();
  if (wobble_step > 0 && wobble_diameter > 0) {
    // SDK order is (transversal, longitudinal, space, mode); the execution end
    // passes the diameter for both axes.
    g.wobble_mode = GalvoWobbleMode::WHEEL;
    g.wobble_transversal_mm = wobble_diameter;
    g.wobble_longitudinal_mm = wobble_diameter;
    g.wobble_space_mm = wobble_step;
  } else {
    g.wobble_mode = GalvoWobbleMode::DISABLE;
  }
  g.wobble_k = calculate_wobble_k(wobble_step, wobble_diameter);
}

QRectF ToolpathExporterFcode::galvoHeadTravel() const {
  // The module's margins are what it costs the gantry, so what is left of the
  // work area is where the head itself can stand. No field reach comes off
  // here, unlike the layer clip: the reach is what the beam adds on top of
  // wherever the head is standing, not somewhere the head can go.
  const InwardRect b = moduleBoundary(layer_module_);
  const double w = work_area_mm_.width() - b.left - b.right;
  const double h = work_area_mm_.height() - b.top - b.bottom;
  return QRectF(b.left, b.top, qMax(w, 0.0), qMax(h, 0.0));
}

QVector<ToolpathExporterFcode::GalvoBlock> ToolpathExporterFcode::planGalvoBlocks(
    const QRectF& content) const {
  // The gantry cannot stop wherever it likes. A block displacement is a whole
  // count of X and Y full steps, so the head only ever stands on multiples of
  // it measured from the machine origin -- and since the layer frame is the
  // main head's own frame, those multiples are the lattice below.
  //
  // A head owns the displacement-sized cell centred on itself. The galvo
  // reaches half a field either way, which is wider than the displacement, so
  // neighbouring blocks overlap and the outermost ones can stretch past their
  // cell to wherever the beam still reaches.
  QVector<GalvoBlock> blocks;
  if (content.isEmpty()) {
    return blocks;
  }
  const double sx = config_.galvo_block_size.width();
  const double sy = config_.galvo_block_size.height();
  const double half = config_.galvo_field_mm / 2;
  if (sx > config_.galvo_field_mm || sy > config_.galvo_field_mm) {
    // The block displacement is derived from the field for exactly this reason
    // -- a smaller lens needs a smaller one -- so this means they disagree.
    qWarning() << "[Export] galvo block displacement" << config_.galvo_block_size
               << "is wider than the" << config_.galvo_field_mm
               << "mm field; a head cannot reach its own cell";
  }
  if (sx <= 0 || sy <= 0) {
    qWarning() << "[Export] galvo block displacement" << config_.galvo_block_size
               << "is not usable; falling back to one block";
    blocks.append({content, content, content.center()});
    return blocks;
  }
  const QRectF travel = galvoHeadTravel();
  // Lattice points the head can actually stand on.
  const int i_lo = int(std::ceil(travel.left() / sx - kGalvoSeamEpsilonMm));
  const int i_hi = int(std::floor(travel.right() / sx + kGalvoSeamEpsilonMm));
  const int j_lo = int(std::ceil(travel.top() / sy - kGalvoSeamEpsilonMm));
  const int j_hi = int(std::floor(travel.bottom() / sy + kGalvoSeamEpsilonMm));
  if (i_lo > i_hi || j_lo > j_hi) {
    qWarning() << "[Export] no galvo head position on the" << config_.galvo_block_size
               << "lattice lies within the travel" << travel;
    return blocks;
  }
  // Index of the cell a coordinate falls in, since cell k spans k*s +/- s/2.
  auto cell_of = [](double v, double s, int lo, int hi) {
    return qBound(lo, int(std::floor(v / s + 0.5)), hi);
  };
  // Whether to split at all is the field's call, not the block displacement's:
  // a drawing that fits inside one field is done from a single head position,
  // and that position is free. The lattice only governs how a split is laid
  // out, so it does not apply here.
  if (content.width() <= config_.galvo_field_mm &&
      content.height() <= config_.galvo_field_mm) {
    const QPointF park(
        qBound(travel.left(), content.center().x(), travel.right()),
        qBound(travel.top(), content.center().y(), travel.bottom()));
    if (qAbs(content.left() - park.x()) <= half &&
        qAbs(content.right() - park.x()) <= half &&
        qAbs(content.top() - park.y()) <= half &&
        qAbs(content.bottom() - park.y()) <= half) {
      blocks.append({content, content, park});
      return blocks;
    }
  }
  const int i0 = cell_of(content.left(), sx, i_lo, i_hi);
  const int j0 = cell_of(content.top(), sy, j_lo, j_hi);
  // The far edges are nudged inwards first. A cell keeps its right and bottom
  // edges and gives up its left and top, so content ending exactly on a
  // boundary belongs to the cell before it -- ask for the cell at the boundary
  // itself and the answer is a column that owns nothing but that one line.
  const int i1 = qMax(i0, cell_of(content.right() - kGalvoSeamEpsilonMm, sx,
                                  i_lo, i_hi));
  const int j1 = qMax(j0, cell_of(content.bottom() - kGalvoSeamEpsilonMm, sy,
                                  j_lo, j_hi));
  // The gantry has backlash, so a park reached moving -X stands somewhere else
  // than the same park reached moving +X, and the seam between two rows tears
  // by that much. Every row therefore runs left to right, and every park is
  // approached from the same side on both axes (emitGalvoBlocks()).
  const bool has_approach = config_.galvo_fix_backlash;
  blocks.reserve((i1 - i0 + 1) * (j1 - j0 + 1));
  for (int j = j0; j <= j1; j++) {
    for (int c = i0; c <= i1; c++) {
      // Left to right on every row (see above), or a serpentine with the
      // backlash fix off.
      const int i = config_.galvo_fix_backlash || (j - j0) % 2 == 0
                        ? c
                        : (i0 + i1 - c);
      const QPointF park(i * sx, j * sy);
      // Once split, a block engraves its own cell and no more, even though the
      // field reaches further. The head sits at the cell's centre.
      const QRectF region(park.x() - sx / 2, park.y() - sy / 2, sx, sy);
      const bool has_left = i > i0;
      const bool has_right = i < i1;
      const bool has_top = j > j0;
      const bool has_bottom = j < j1;
      // Geometry lying along a seam goes to the tile above or to the left of
      // it. A tile therefore reaches just past its right and bottom edges, and
      // starts just inside its left and top ones unless it opens a row or
      // column. The slack is also what keeps rounding from dropping a point
      // that sits on a seam out of both neighbours.
      const QRectF clip =
          region.adjusted(has_left ? kGalvoSeamEpsilonMm : -kGalvoSeamEpsilonMm,
                          has_top ? kGalvoSeamEpsilonMm : -kGalvoSeamEpsilonMm,
                          kGalvoSeamEpsilonMm, kGalvoSeamEpsilonMm);
      blocks.append({region, clip, park, i, j, has_left, has_right, has_top,
                     has_bottom, park, has_approach});
    }
  }
  // The lattice is anchored at the machine origin and its cells span the whole
  // work area, so this only bites when the travel keeps the head off the
  // lattice points an edge of the drawing needs. Losing geometry silently would
  // be far worse than saying so.
  QRectF covered;
  for (const GalvoBlock& block : blocks) {
    covered = covered.united(block.region);
  }
  if (!covered.contains(content)) {
    qWarning() << "[Export] galvo blocks cover" << covered << "but the layer needs"
               << content << "-- geometry outside that will not be engraved";
  }
  return blocks;
}

void ToolpathExporterFcode::writeGalvoDebugImage(const QVector<GalvoBlock>& blocks,
                                                 const QRectF& content) const {
  // Drawn in the design frame, the one the work area is in. The gantry's own
  // coordinates are the main head's position in that frame, so a park is
  // plotted as it stands -- but the lens is a module offset away from it, and
  // everything the beam does hangs off the lens, not the head. With a big
  // enough offset the head can even stand outside the area its own beam covers,
  // which is exactly the thing worth being able to see.
  constexpr double kPxPerMm = 2;
  const double half = config_.galvo_field_mm / 2;
  QImage image(qRound(work_area_mm_.width() * kPxPerMm),
               qRound(work_area_mm_.height() * kPxPerMm),
               QImage::Format_ARGB32);
  image.fill(Qt::white);
  QPainter painter(&image);
  painter.setRenderHint(QPainter::Antialiasing, true);
  painter.scale(kPxPerMm, kPxPerMm);
  // Widths are in mm because the painter is scaled; one pixel is 1/kPxPerMm mm.
  auto pen = [](QColor color, double width, Qt::PenStyle style = Qt::SolidLine) {
    QPen p(color);
    p.setWidthF(width);
    p.setStyle(style);
    return p;
  };
  const double hairline = 1 / kPxPerMm;

  // Geometry reaches this function in the frame the factory emits, which is the
  // design frame less the module offset; adding it back puts the beam where the
  // drawing actually is.
  const QPointF lens = layer_offset_;

  painter.setBrush(Qt::NoBrush);
  painter.setPen(pen(QColor(170, 170, 170), hairline));
  // inset by half a line so the border is not half outside the image
  painter.drawRect(QRectF(QPointF(0, 0), work_area_mm_)
                       .adjusted(hairline / 2, hairline / 2, -hairline / 2,
                                 -hairline / 2));
  // where the head itself can stand -- a head position, so no offset
  painter.setPen(pen(QColor(70, 110, 200), hairline, Qt::DashLine));
  painter.drawRect(galvoHeadTravel());

  for (const GalvoBlock& block : blocks) {
    const QPointF centre = block.park + lens;
    const QRectF reach(centre.x() - half, centre.y() - half, half * 2,
                       half * 2);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(255, 140, 0, 26));
    painter.drawRect(reach);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(pen(QColor(230, 120, 0, 160), hairline));
    painter.drawRect(reach);
    // the slice of that reach this head is actually responsible for
    // green: a stop or tile of the layer; purple: a lattice tile of an Auto
    // layer's stitched batch
    painter.setPen(pen(block.stitched ? QColor(130, 60, 190)
                                      : QColor(0, 140, 70),
                       hairline * 2));
    painter.drawRect(block.region.translated(lens));
    // how far the lens sits from the head that carries it
    painter.setPen(pen(QColor(150, 150, 150), hairline));
    painter.drawLine(block.park, centre);
    // and where that head stands to do it
    painter.setPen(pen(QColor(200, 0, 0), hairline * 2));
    painter.drawLine(QPointF(block.park.x() - 3, block.park.y()),
                     QPointF(block.park.x() + 3, block.park.y()));
    painter.drawLine(QPointF(block.park.x(), block.park.y() - 3),
                     QPointF(block.park.x(), block.park.y() + 3));
  }

  painter.setPen(pen(QColor(0, 0, 0), hairline * 2));
  painter.setBrush(Qt::NoBrush);
  painter.drawRect(content.translated(lens));

  painter.resetTransform();
  painter.setFont(QFont(painter.font().family(), 11));
  const QStringList legend = {  // NOLINT
      QString("%1 blocks, field %2 mm, displacement %3 x %4 mm")
          .arg(blocks.size())
          .arg(config_.galvo_field_mm)
          .arg(config_.galvo_block_size.width())
          .arg(config_.galvo_block_size.height()),
      QString("module offset %1, %2 mm: the lens is that far from the head")
          .arg(lens.x())
          .arg(lens.y()),
      "red cross = gantry position   orange = galvo reach from its lens",
      "green = block engraved   black = layer content   blue dash = head travel"};
  // on its own backing, since it sits over the drawing
  int width = 0;
  const QFontMetrics metrics(painter.font());
  for (const QString& line : legend) {
    width = qMax(width, metrics.horizontalAdvance(line));
  }
  painter.setPen(Qt::NoPen);
  painter.setBrush(QColor(255, 255, 255, 225));
  painter.drawRect(QRect(0, 0, width + 16, 15 * legend.size() + 10));
  int y = 18;
  for (const QString& line : legend) {
    painter.setPen(QColor(60, 60, 60));
    painter.drawText(8, y, line);
    y += 15;
  }
  painter.end();

  const QString path =
      galvoDebugPath(QString("-layer%1").arg(current_layer_id_));
  if (image.save(path)) {
    qInfo() << "[Export] galvo tiling image ->" << path;
  } else {
    qWarning() << "[Export] could not write the galvo tiling image to" << path;
  }
}

QString ToolpathExporterFcode::galvoDebugPath(const QString& suffix) const {
  const QString path = config_.galvo_debug_image;
  const int dot = path.lastIndexOf('.');
  return dot > path.lastIndexOf('/') ? path.left(dot) + suffix + path.mid(dot)
                                     : path + suffix + ".png";
}

void ToolpathExporterFcode::writeGalvoDebugBitmap(const QImage& image,
                                                  const QString& stage) {
  if (config_.galvo_debug_image.isEmpty()) return;
  const QString path = galvoDebugPath(QString("-layer%1-bitmap%2-%3")
                                          .arg(current_layer_id_)
                                          .arg(galvo_debug_bitmap_)
                                          .arg(stage));
  if (image.save(path)) {
    qInfo() << "[Export] galvo bitmap" << stage << "->" << path;
  } else {
    qWarning() << "[Export] could not write the galvo bitmap to" << path;
  }
}

/**
 * Holds the layer's acceleration override for as long as a galvo layer is being
 * written, and puts it back however the layer ends -- there are two early
 * returns, and a machine left on a path acceleration it was never told to leave
 * would take it into whatever runs next.
 */
class ToolpathExporterFcode::GalvoPathAcc {
 public:
  explicit GalvoPathAcc(ToolpathExporterFcode* owner) : owner_(owner) {
    AccelerationData acc = owner_->config_.path_acc;
    if (!isnan(owner_->config_.z_acc)) {
      acc.is_valid = true;
      acc.z = owner_->config_.z_acc;
    }
    if (!acc.is_valid) {
      return;
    }
    valid_ = true;
    qInfo() << "[Export] Set galvo layer acc" << acc.x << acc.y << acc.z
            << acc.a;
    owner_->proc.set_acceleration_override(acc.x, acc.y, acc.z, acc.a);
    if (!isnan(acc.x)) {
      // The estimate has to be made against what the gantry was actually told
      // to do, not against the job default it no longer has.
      owner_->proc.set_time_est_acc(acc.x);
    }
  }
  ~GalvoPathAcc() {
    if (!valid_) {
      return;
    }
    owner_->proc.sync_grbl_motion(151);
    owner_->proc.set_time_est_acc(owner_->config_.padding_acc);
  }
  GalvoPathAcc(const GalvoPathAcc&) = delete;
  GalvoPathAcc& operator=(const GalvoPathAcc&) = delete;

 private:
  ToolpathExporterFcode* owner_;
  bool valid_ = false;
};

void ToolpathExporterFcode::createGalvoFactories() {
  laser_path_factory_ = std::make_unique<LaserPathFactory>(laser_kwargs_);
  laser_path_factory_->set_loop_compensation(config_.loop_compensation);
  laser_path_factory_->set_use_ga(config_.use_ga_reorder);
  laser_raster_factory_ = std::make_unique<LaserRasterGalvoFactory>(laser_kwargs_);
  laser_raster_factory_->set_dotting_time(current_layer_->dottingTime());
  laser_depth_factory_ = std::make_unique<LaserRasterGalvoFactory>(laser_kwargs_);
  galvo_depth_bitmaps_.clear();
  laser_hatch_factory_ = std::make_unique<LaserPathFilledFactory>(laser_kwargs_);
  laser_hatch_factory_->set_fill_params(
      {current_layer_->fillInterval(), current_layer_->fillAngle(),
       current_layer_->fillBidirectional(),
       current_layer_->fillHatch() ? 2 : 1});
}

bool ToolpathExporterFcode::planGalvoObjectClusters(const LayerPtr& line_layer,
                                                    const LayerPtr& fill_layer) {
  // An object is a first-level element of the layer, which the loader recorded
  // on every shape it flattened out of one (Shape::itemKey). Its outline and
  // its fill land in the two halves of the layer but share the key.
  struct Item {
    QRectF bounds;
    bool has_bounds = false;
    QList<ShapePtr> line_shapes;
    QList<ShapePtr> fill_shapes;
  };
  // QRectF::united() drops a rect with no width and no height, and a lone dot
  // or a straight line is exactly that: it still has a position to fit.
  auto unite = [](const QRectF& a, const QRectF& b) {
    return QRectF(QPointF(qMin(a.left(), b.left()), qMin(a.top(), b.top())),
                  QPointF(qMax(a.right(), b.right()),
                          qMax(a.bottom(), b.bottom())));
  };
  QVector<Item> items;
  QHash<QString, int> index_of;
  setTransform();
  auto collect = [&](const LayerPtr& layer, bool fill) {
    if (!layer) {
      return;
    }
    for (const ShapePtr& shape : layer->children()) {
      // Same frame as the factories' get_bounds_mm(): design mm, less the
      // module offset.
      const QRectF bounds = global_transform_.mapRect(shape->boundingRect())
                                .translated(-layer_offset_);
      int index;
      if (shape->itemKey().isEmpty()) {
        index = items.size();  // a shape no loader grouped stands alone
        items.append(Item());
      } else {
        auto found = index_of.constFind(shape->itemKey());
        if (found == index_of.constEnd()) {
          index = items.size();
          index_of.insert(shape->itemKey(), index);
          items.append(Item());
        } else {
          index = found.value();
        }
      }
      Item& item = items[index];
      item.bounds = item.has_bounds ? unite(item.bounds, bounds) : bounds;
      item.has_bounds = true;
      (fill ? item.fill_shapes : item.line_shapes).append(shape);
    }
  };
  collect(line_layer, false);
  collect(fill_layer, true);
  if (items.isEmpty()) {
    return true;
  }

  const double field = config_.galvo_field_mm;
  const double half = field / 2;
  const QString layer_name = line_layer->name();
  auto fits = [&](const QRectF& r) {
    return r.width() <= field + kGalvoFieldToleranceMm &&
           r.height() <= field + kGalvoFieldToleranceMm;
  };
  // Where the head stands for a set of objects: over their middle, unless the
  // travel stops it short, in which case it still has to reach every edge.
  const QRectF travel = galvoHeadTravel();
  auto park_for = [&](const QRectF& r) -> std::optional<QPointF> {
    const QPointF park(qBound(travel.left(), r.center().x(), travel.right()),
                       qBound(travel.top(), r.center().y(), travel.bottom()));
    const double reach = half + kGalvoFieldToleranceMm;
    if (r.left() < park.x() - reach || r.right() > park.x() + reach ||
        r.top() < park.y() - reach || r.bottom() > park.y() + reach) {
      return std::nullopt;
    }
    return park;
  };
  // Tiled by object, neither of these may be fixed by splitting the object --
  // not splitting it is the whole point of the setting -- so the conversion
  // fails instead, with what Worker::handleAction hands back to the caller.
  // Auto splits it: such an object joins the batch tiled on the lattice.
  QVector<bool> stitched(items.size(), false);
  int stitched_count = 0;
  int stitched_with_lines = 0;
  for (int i = 0; i < items.size(); i++) {
    const Item& item = items[i];
    if (layer_galvo_auto_) {
      if (!fits(item.bounds) || !park_for(item.bounds)) {
        stitched[i] = true;
        stitched_count++;
        const auto is_line = [](const ShapePtr& shape) {
          return shape->type() != Shape::Type::Bitmap;
        };
        if (std::any_of(item.line_shapes.begin(), item.line_shapes.end(),
                        is_line) ||
            std::any_of(item.fill_shapes.begin(), item.fill_shapes.end(),
                        is_line)) {
          stitched_with_lines++;
        }
      }
      continue;
    }
    if (!fits(item.bounds)) {
      throw std::runtime_error(
          QString("Galvo layer \"%1\" is tiled by object, but one of its objects "
                  "is %2 x %3 mm, larger than the %4 mm field.")
              .arg(layer_name)
              .arg(item.bounds.width(), 0, 'f', 3)
              .arg(item.bounds.height(), 0, 'f', 3)
              .arg(field)
              .toStdString());
    }
    if (!park_for(item.bounds)) {
      throw std::runtime_error(
          QString("Galvo layer \"%1\" is tiled by object, but an object at "
                  "(%2, %3) mm lies where no head position within the travel "
                  "reaches all of it.")
              .arg(layer_name)
              .arg(item.bounds.left(), 0, 'f', 3)
              .arg(item.bounds.top(), 0, 'f', 3)
              .toStdString());
    }
  }

  // Objects close enough to share a field share a stop. Taken in reading order,
  // each stop absorbs whatever later object still leaves its union inside one
  // reachable field; the document order says nothing about where things are.
  QVector<int> order(items.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    const QRectF& ra = items[a].bounds;
    const QRectF& rb = items[b].bounds;
    return ra.top() != rb.top() ? ra.top() < rb.top() : ra.left() < rb.left();
  });
  if (stitched_count == items.size()) {
    qInfo() << "[Export] Galvo layer" << layer_name
            << "auto tiling: none of its" << items.size()
            << "object(s) fits one" << field << "mm field -- tiled as a grid";
    return false;
  }
  QVector<bool> taken = stitched;  // a stitched object joins no stop
  struct Plan {
    QRectF bounds;
    QPointF park;
    QVector<int> members;
  };
  QVector<Plan> plans;
  for (int a = 0; a < order.size(); a++) {
    if (taken[order[a]]) {
      continue;
    }
    Plan plan{items[order[a]].bounds, *park_for(items[order[a]].bounds),
              {order[a]}};
    taken[order[a]] = true;
    for (int b = a + 1; b < order.size(); b++) {
      if (taken[order[b]]) {
        continue;
      }
      const QRectF joined = unite(plan.bounds, items[order[b]].bounds);
      if (!fits(joined)) {
        continue;
      }
      const std::optional<QPointF> park = park_for(joined);
      if (!park) {
        continue;
      }
      plan.bounds = joined;
      plan.park = *park;
      plan.members.append(order[b]);
      taken[order[b]] = true;
    }
    plans.append(plan);
  }
  // Stops run by Y, then X: the gantry then never backs up in Y within a pass,
  // and the X backlash is taken care of where they are emitted.
  std::stable_sort(plans.begin(), plans.end(), [](const Plan& a, const Plan& b) {
    return a.park.y() != b.park.y() ? a.park.y() < b.park.y()
                                    : a.park.x() < b.park.x();
  });

  // Fresh factories per stop, filled the way the shared pass fills the
  // layer's: outlines and fills first, then the images.
  auto build = [&](const QVector<int>& members, const QRectF& bounds,
                   const QPointF& park) {
    createGalvoFactories();
    laser_bitmaps_.clear();
    convert_target_ = ConvertTarget::NON_BITMAP;
    setTransform();
    for (int member : members) {
      current_layer_ = line_layer;
      for (const ShapePtr& shape : items[member].line_shapes) {
        convertShape(shape);
      }
      if (fill_layer) {
        current_layer_ = fill_layer;
      }
      for (const ShapePtr& shape : items[member].fill_shapes) {
        convertShape(shape);
      }
    }
    current_layer_ = line_layer;
    prepareGalvoBitmaps();
    GalvoObjectCluster cluster;
    cluster.bounds = bounds;
    cluster.park = park;
    swapGalvoCluster(cluster);  // the factories just built move into it
    return cluster;
  };
  galvo_clusters_.reserve(plans.size());
  for (const Plan& plan : plans) {
    galvo_clusters_.push_back(build(plan.members, plan.bounds, plan.park));
    if (this->cancelled_) {
      break;
    }
  }
  if (stitched_count > 0 && !this->cancelled_) {
    // One set of factories for everything that is tiled, built once like the
    // stops' and so not re-filled on every repeat the way the grid's are.
    QVector<int> members;
    QRectF bounds;
    for (int i = 0; i < items.size(); i++) {
      if (stitched[i]) {
        bounds = members.isEmpty() ? items[i].bounds
                                   : unite(bounds, items[i].bounds);
        members.append(i);
      }
    }
    galvo_stitched_ = std::make_unique<GalvoObjectCluster>(
        build(members, bounds, bounds.center()));
    if (stitched_with_lines > 0) {
      // Lines only butt up at a seam under the K-pass strategy, which shows
      // any misregistration between two stops.
      qWarning() << "[Export] Galvo layer" << layer_name << "auto tiling:"
                 << stitched_with_lines
                 << "object(s) with line content are stitched across stops";
    }
  }
  laser_bitmaps_.clear();
  qInfo() << "[Export] Galvo layer" << layer_name
          << (layer_galvo_auto_ ? "auto tiling:" : "tiled by object:")
          << items.size() << "object(s) ->" << galvo_clusters_.size()
          << "stop(s)," << stitched_count << "stitched on the grid, field"
          << field << "mm";
  return true;
}

void ToolpathExporterFcode::swapGalvoCluster(GalvoObjectCluster& cluster) {
  std::swap(laser_path_factory_, cluster.path);
  std::swap(laser_hatch_factory_, cluster.hatch);
  std::swap(laser_raster_factory_, cluster.raster);
  std::swap(laser_depth_factory_, cluster.depth);
  std::swap(galvo_depth_bitmaps_, cluster.depth_bitmaps);
}

void ToolpathExporterFcode::convertGalvoObjectLayer() {
  // As convertGalvoLaserLayer(): gantry speed and acceleration for the whole layer.
  proc.set_travel_speed(config_.galvo_travel_speed);
  const GalvoPathAcc acc(this);
  if (galvo_clusters_.empty()) {
    proc.set_travel_speed(config_.travel_speed);
    onProgressChanged(1.0, true);
    return;
  }
  GalvoListWriter* galvo = proc.galvo();
  const int out_of_field_before = galvo->out_of_field_count();
  applyGalvoLayerParams();

  // The same backlash rule as the grid: every stop is approached from the same
  // side on both axes (emitGalvoBlocks()).
  QRectF content;
  for (const GalvoObjectCluster& cluster : galvo_clusters_) {
    content = content.united(cluster.bounds);
  }
  // The batch tiled on the lattice, planned now so the debug image shows both.
  QVector<GalvoBlock> stitched_blocks;
  QRectF stitched_content;  // what stitched_blocks cover, for the seam marks
  bool stitched_hatch = false;
  bool stitched_raster = false;
  if (galvo_stitched_) {
    swapGalvoCluster(*galvo_stitched_);
    stitched_hatch = !laser_hatch_factory_->is_empty();
    stitched_raster = !laser_raster_factory_->is_empty();
    if (laser_path_factory_->get_size() > 0 || stitched_hatch ||
        stitched_raster) {
      QRectF tiled = laser_path_factory_->get_bounds_mm();
      if (stitched_hatch) {
        tiled = tiled.united(laser_hatch_factory_->get_bounds_mm());
      }
      if (stitched_raster) {
        tiled = tiled.united(laser_raster_factory_->get_bounds_mm());
      }
      stitched_blocks = planGalvoBlocks(tiled);
      stitched_content = tiled;
      for (GalvoBlock& block : stitched_blocks) {
        block.stitched = true;
      }
      content = content.united(tiled);
      qInfo() << "[Export] Galvo layer" << current_layer_->name()
              << "stitched content" << tiled << "->" << stitched_blocks.size()
              << "block(s), displacement" << config_.galvo_block_size;
    }
    swapGalvoCluster(*galvo_stitched_);
  }
  QVector<GalvoBlock> blocks;
  blocks.reserve(galvo_clusters_.size());
  for (size_t i = 0; i < galvo_clusters_.size(); i++) {
    const GalvoObjectCluster& cluster = galvo_clusters_[i];
    GalvoBlock block;
    // A stop engraves all of its objects and nothing else: one block, so no
    // clip and no seam blending.
    block.region = cluster.bounds;
    block.clip = cluster.bounds;
    block.park = cluster.park;
    block.approach = cluster.park;
    block.has_approach = config_.galvo_fix_backlash;
    blocks.append(block);
  }
  if (!config_.galvo_debug_image.isEmpty()) {
    writeGalvoDebugImage(blocks + stitched_blocks, content);
  }

  convert_target_ = ConvertTarget::NON_BITMAP;
  const double n = galvo_clusters_.size() + (galvo_stitched_ ? 1 : 0);
  for (size_t i = 0; i < galvo_clusters_.size(); i++) {
    GalvoObjectCluster& cluster = galvo_clusters_[i];
    swapGalvoCluster(cluster);
    // The stitched batch runs after the stops, and the mirrors are parked by
    // whatever runs last.
    const bool last = i + 1 == galvo_clusters_.size() && !galvo_stitched_;
    const double from = 0.05 + 0.95 * i / n;
    const double to = 0.05 + 0.95 * (i + 1) / n;
    const bool has_depth = !galvo_depth_bitmaps_.isEmpty();
    const double mid = has_depth ? (from + to) / 2 : to;
    GalvoBlock block = blocks[i];
    const bool has_hatch = !laser_hatch_factory_->is_empty();
    const bool has_raster = !laser_raster_factory_->is_empty();
    if (laser_path_factory_->get_size() > 0 || has_hatch || has_raster) {
      emitGalvoBlocks(
          {block},
          [&]() {
            laser_path_factory_->generate_task_code(layer_path_speed_);
            if (has_hatch) {
              laser_hatch_factory_->generate_task_code(layer_speed_);
            }
            if (has_raster) {
              laser_raster_factory_->generate_task_code(layer_speed_);
            }
          },
          from, mid, last && !has_depth);
      block.has_approach = false;  // made, if it was needed
    }
    if (has_depth && !this->cancelled_) {
      convertGalvoDepthBitmaps(&block, last, mid, to);
    }
    swapGalvoCluster(cluster);  // back where the next repeat finds them
    if (this->cancelled_) {
      return;
    }
  }

  if (galvo_stitched_) {
    // What a grid layer holding only these objects would emit: the lattice
    // tiles with their clips and seam blending, each row approached from the
    // left on its own (planGalvoBlocks), then the depth images tile by tile.
    swapGalvoCluster(*galvo_stitched_);
    const double from = 0.05 + 0.95 * (n - 1) / n;
    const bool has_depth = !galvo_depth_bitmaps_.isEmpty();
    const double mid = has_depth ? (from + 1.0) / 2 : 1.0;
    if (!stitched_blocks.isEmpty()) {
      emitGalvoBlocks(
          stitched_blocks,
          [&]() {
            laser_path_factory_->generate_task_code(layer_path_speed_);
            if (stitched_hatch) {
              laser_hatch_factory_->generate_task_code(layer_speed_);
            }
            if (stitched_raster) {
              laser_raster_factory_->generate_task_code(layer_speed_);
            }
          },
          from, mid, !has_depth, stitched_content);
      if (!this->cancelled_) {
        writeGalvoSeamsImage(stitched_blocks);
      }
    }
    if (has_depth && !this->cancelled_) {
      convertGalvoDepthBitmaps(nullptr, true, mid, 1.0);
    }
    swapGalvoCluster(*galvo_stitched_);
    if (this->cancelled_) {
      return;
    }
  }

  proc.set_travel_speed(config_.travel_speed);
  const int out_of_field = galvo->out_of_field_count() - out_of_field_before;
  if (out_of_field > 0) {
    qWarning() << "[Export] layer" << current_layer_->name() << "put"
               << out_of_field << "galvo points outside +/-"
               << config_.galvo_field_mm / 2 << "mm";
  }
}

void ToolpathExporterFcode::convertGalvoLaserLayer() {
  if (layer_galvo_by_object_) {
    convertGalvoObjectLayer();
    return;
  }
  // The gantry only ever positions in a galvo job, so it runs at its own speed
  // for the whole layer. Inside a block this has no effect anyway: those
  // travels are galvo jumps and take SET_JUMP_SPEED instead.
  proc.set_travel_speed(config_.galvo_travel_speed);
  // Acceleration is set once around the whole layer rather than per path, the
  // way an ordinary layer does it. Every gantry move here is a park between
  // blocks, and the command that sets acceleration is a gantry command: emitted
  // per block it would land inside a byte-23 run and end it (§19.1). Out here
  // there is no run to break, and one setting covers every park in the layer.
  const GalvoPathAcc acc(this);

  prepareGalvoBitmaps();
  const bool has_hatch =
      laser_hatch_factory_ && !laser_hatch_factory_->is_empty();
  const bool has_raster =
      laser_raster_factory_ && !laser_raster_factory_->is_empty();
  if (laser_path_factory_->get_size() == 0 && !has_hatch && !has_raster) {
    convertGalvoDepthBitmaps();
    proc.set_travel_speed(config_.travel_speed);
    onProgressChanged(1.0, true);
    return;
  }

  GalvoListWriter* galvo = proc.galvo();
  const int out_of_field_before = galvo->out_of_field_count();
  applyGalvoLayerParams();
  const double half_field = config_.galvo_field_mm / 2;
  QRectF content = laser_path_factory_->get_bounds_mm();
  if (has_hatch) {
    content = content.united(laser_hatch_factory_->get_bounds_mm());
  }
  if (has_raster) {
    content = content.united(laser_raster_factory_->get_bounds_mm());
  }
  const QVector<GalvoBlock> blocks = planGalvoBlocks(content);
  qInfo() << "[Export] Galvo layer" << current_layer_->name() << "content"
          << content << "->" << blocks.size() << "block(s), field"
          << config_.galvo_field_mm << "mm, displacement"
          << config_.galvo_block_size;
  if (!config_.galvo_debug_image.isEmpty()) {
    writeGalvoDebugImage(blocks, content);
  }

  convert_target_ = ConvertTarget::NON_BITMAP;
  emitGalvoBlocks(
      blocks,
      [&]() {
        // Not outputLayerPathFcode(): its acceleration override writes gantry
        // commands, and a galvo block has to stay one unbroken run of byte 23
        // (§19.1). Acceleration is a gantry notion anyway.
        laser_path_factory_->generate_task_code(layer_path_speed_);
        if (has_hatch) {
          // Same clip, so the hatch splits across blocks exactly as the
          // outlines do.
          laser_hatch_factory_->generate_task_code(layer_speed_);
        }
        if (has_raster) {
          laser_raster_factory_->generate_task_code(layer_speed_);
        }
      },
      0.05, galvo_depth_bitmaps_.isEmpty() ? 1.0 : 0.5,
      galvo_depth_bitmaps_.isEmpty(), content);
  if (this->cancelled_) {
    return;
  }
  writeGalvoSeamsImage(blocks);
  convertGalvoDepthBitmaps();

  proc.set_travel_speed(config_.travel_speed);
  const int out_of_field = galvo->out_of_field_count() - out_of_field_before;
  if (out_of_field > 0) {
    qWarning() << "[Export] layer" << current_layer_->name() << "put"
               << out_of_field << "galvo points outside +/-" << half_field
               << "mm";
  }
}

void ToolpathExporterFcode::outputLayerPathFcode() {
  if (laser_path_factory_->get_size() == 0) {
    return;
  }
  AccelerationData acc_override_object = config_.path_acc;
  if (!isnan(config_.z_acc)) {
    acc_override_object.is_valid = true;
    acc_override_object.z = config_.z_acc;
  }
  if (acc_override_object.is_valid) {
    qInfo() << "Set path acc" << acc_override_object.x << acc_override_object.y << acc_override_object.z << acc_override_object.a;
    proc.set_acceleration_override(acc_override_object.x, acc_override_object.y,
                                   acc_override_object.z, acc_override_object.a);
  }
  proc.set_travel_speed(config_.path_travel_speed);
  laser_path_factory_->generate_task_code(layer_path_speed_);
  proc.set_travel_speed(config_.travel_speed);
  // Reset path_acc
  if (acc_override_object.is_valid) {
    proc.sync_grbl_motion(151);
    proc.set_time_est_acc(config_.padding_acc);
  }
}

void ToolpathExporterFcode::outputBitmapFcode() {
  BaseBitmapFactory* factory = convert_target_ == ConvertTarget::NON_BITMAP
                                   ? laser_filled_factory_.get()
                                   : factory_.get();
  if (!factory->is_workspace_valid()) {
    return;
  }
  auto workspace = factory->get_workspace();
  if (workspace->get_dirty_area().isEmpty()) {
    return;
  }
  float padding_acc = config_.padding_acc;

  // Resolve s-curve parameters for this layer. When a manual override is
  // provided (a_max/jerk > 0) use it, otherwise fall back to the hardware
  // defaults. s_curve_a is used to override the fill acceleration on x.
  std::optional<SCurveParameters> s_curve_params;
  double s_curve_padding = NAN;
  double s_curve_a = NAN;
  if (config_.enable_s_curve && current_layer_->sCurveEnable()) {
    if (current_layer_->sCurveAMax() > 0 && current_layer_->sCurveJerk() > 0) {
      s_curve_params = SCurveParameters{current_layer_->sCurveA0(),
                                        current_layer_->sCurveAMax(),
                                        current_layer_->sCurveJerk()};
    } else {
      s_curve_params = get_s_curve_parameters(hardware_, layer_speed_ / 60.0);
    }
    if (s_curve_params) {
      s_curve_padding = calculate_s_curve_padding_dist(
          layer_speed_ / 60.0, s_curve_params->a0, s_curve_params->a_max,
          s_curve_params->jerk);
      if (s_curve_padding > 0) {
        s_curve_a = floor(pow(layer_speed_ / 60.0, 2) / (2.0 * s_curve_padding));
      }
      qInfo() << "Enable S-Curve a0:" << s_curve_params->a0
              << "a_max:" << s_curve_params->a_max
              << "jerk:" << s_curve_params->jerk << "a:" << s_curve_a
              << "padding:" << s_curve_padding << "mm";
    }
  }

  AccelerationData acc_override_object;
  if (config_.fill_acc.is_valid) {
    acc_override_object = config_.fill_acc;
  } else if (hardware_ == HardwareType::RF) {
    if (layer_is_high_quality_) {
      // 0.8G
      acc_override_object.is_valid = true;
      acc_override_object.x = 8000;
      acc_override_object.y = 2000;
    } else if (layer_speed_ > 500 * 60 && layer_speed_ <= 1200 * 60) {
      // 2.5G
      acc_override_object.is_valid = true;
      acc_override_object.x = 25000;
      acc_override_object.y = 2000;
    }
  }
  if (!isnan(config_.z_acc)) {
    acc_override_object.is_valid = true;
    acc_override_object.z = config_.z_acc;
  }
  // Override fill acc-x for s-curve
  if (s_curve_params) {
    acc_override_object.is_valid = true;
    acc_override_object.x = s_curve_a;
  }
  if (acc_override_object.is_valid) {
    qInfo() << "Set fill acc" << acc_override_object.x << acc_override_object.y << acc_override_object.z << acc_override_object.a;
    proc.set_acceleration_override(acc_override_object.x, acc_override_object.y,
                                   acc_override_object.z, acc_override_object.a);
    if (!isnan(acc_override_object.x)) {
      padding_acc = acc_override_object.x;
      proc.set_time_est_acc(padding_acc);
    }
  }

  double min_padding = isnan(config_.min_engraving_padding)
                           ? get_default_min_padding(hardware_, layer_module_, config_.expected_module, layer_is_high_quality_)
                           : config_.min_engraving_padding;

  double padding_dist =
      get_padding_dist(min_padding, layer_speed_ / 60, padding_acc);
  if (s_curve_params) {
    padding_dist = s_curve_padding;
    qInfo() << "Turn on s-curve";
    // Emits motion params 154/155/157; enable is implied by the params.
    proc.set_s_curve_params(s_curve_params->a0, s_curve_params->a_max,
                            s_curve_params->jerk);
    proc.set_s_curve_enabled(true);
  }

  GenerateTaskKwargs task_kwargs;
  task_kwargs.support_fast_gradient = config_.enable_fast_gradient;
  task_kwargs.reverse_y = config_.is_reverse_engraving;
  task_kwargs.speed = layer_speed_;
  task_kwargs.mock_fast_gradient = config_.enable_mock_fast_gradient;
  task_kwargs.padding_dist = padding_dist;
  task_kwargs.backlash = layer_backlash_;
  task_kwargs.pwm_scale = layer_pwm_scale_;
  factory->generate_task_code(task_kwargs);

  if (acc_override_object.is_valid) {
    // Reset fill_acc
    proc.sync_grbl_motion(151);
    proc.set_time_est_acc(config_.padding_acc);
  }
  if (s_curve_params) {
    qInfo() << "Turn off s-curve";
    proc.sync_grbl_motion(156);
    proc.set_s_curve_enabled(false);
  }
}

void ToolpathExporterFcode::convertPrintingLayer() {
  // Note: For printing-like layers, objects are drawn on same canvas and
  // handled all together
  convert_target_ = ConvertTarget::ALL;
  // Overwrite repeat, count progress as a whole
  processed_repeat_times_ = 0, total_repeat_times_ = 1;

  // Initialize Factory
  HalftoneParams halftone_params;
  halftone_params.smoother = current_layer_->smooth();
  int halftone = current_layer_->halftone();
  if (halftone > 1) {
    halftone = 2;
    halftone_params.density = current_layer_->amDensity();
  }
  FactoryKwargs kwargs;
  kwargs.workspaces = &workspaces_;
  kwargs.work_area_mm = work_area_mm_;
  kwargs.clip_rect_mm = layer_clip_;
  kwargs.proc = &proc;
  kwargs.onProgressChanged = [this](double v, bool a) {
    this->onProgressChanged(v, a);
  };
  kwargs.offset = layer_offset_;
  kwargs.one_way = config_.is_one_way_printing;
  kwargs.halftone = halftone;
  kwargs.halftone_params = &halftone_params;
  kwargs.split_bbox = config_.enable_segmentation;
  if (is_printing_layer_) {
    prespray_module_ = layer_module_;
    if (layer_module_ == LayerModule::PRINTER_4C) {
      halftone_params.color_multipliers = {
          {PrintingColor::CYAN, current_layer_->cRatio() / 100},
          {PrintingColor::MAGENTA, current_layer_->mRatio() / 100},
          {PrintingColor::YELLOW, current_layer_->yRatio() / 100},
          {PrintingColor::BLACK, current_layer_->kRatio() / 100},
      };
      factory_ = std::make_unique<PrinterBitmapFactory4C>(kwargs);
      if (!config_.color_order.isEmpty()) {
        qInfo() << "Color Order:" << config_.color_order;
        factory_->set_color_order(config_.color_order);
      }
      if (hw_profile.reverse_4c) {
        factory_->set_reversed(true);
      }
      if (macros) {
        factory_->set_macros(macros);
      }
      factory_->set_am_angle_map(current_layer_->rawAmAngleMap());
      factory_->set_color_curves_map(current_layer_->rawColorCurvesMap());
      factory_->set_refresh_interval(current_layer_->refreshInterval());
      factory_->set_burst_refresh(config_.burst_refresh);
      factory_->set_nozzle_mode(current_layer_->nozzleMode());
      factory_->set_nozzle_offset(NozzleMode::RIGHT,
                                  QPointF(current_layer_->nozzleOffsetX(),
                                          current_layer_->nozzleOffsetY()));
      factory_->set_refresh_x_mm(config_.prespray.x());
    } else {
      halftone_params.multiplier = current_layer_->printingStrength() / 100;
      kwargs.color_curve = COLOR_CURVES_MAP[halftone - 1][layer_color_];
      halftone_params.angle = AM_ANGLE_MAP.value(layer_color_, 75);
      factory_ = std::make_unique<PrinterBitmapFactory>(kwargs);
    }
    factory_->set_slice_width(config_.printing_slice_width);
    factory_->set_slice_height(config_.printing_slice_height);
    // layer padding (data-printingTopPadding / data-printingBotPadding) overrides global
    int layer_top_padding = current_layer_->printingTopPadding();
    int layer_bot_padding = current_layer_->printingBotPadding();
    factory_->set_slice_top_padding(layer_top_padding >= 0 ? layer_top_padding : config_.printing_top_padding);
    factory_->set_slice_bot_padding(layer_bot_padding >= 0 ? layer_bot_padding : config_.printing_bot_padding);
  } else if (is_uv_layer_) {
    kwargs.interpolation = current_layer_->interpolation();
    factory_ = std::make_unique<UVBitmapFactory>(kwargs);
    if (layer_module_ == LayerModule::WHITE_INK) {
      factory_->set_uv_type(UVType::WHITE_INK);
    } else if (layer_module_ == LayerModule::VARNISH) {
      factory_->set_uv_type(UVType::VARNISH);
    }
    factory_->set_uv_x_step(current_layer_->uvXStep());
    factory_->set_uv_light_strength(current_layer_->uvStrength());
    if (current_layer_->uvCuringAfter() > 0) {
      factory_->set_uv_curing_after(true);
      int uv_printing_repeat = current_layer_->uvPrintingRepeat();
      int uv_curing_repeat = current_layer_->uvCuringRepeat();
      if (uv_printing_repeat != 1) {
        factory_->set_printing_repeat(uv_printing_repeat);
      }
      factory_->set_uv_curing_repeat(uv_curing_repeat);
    }
  } else {
    Q_ASSERT_X(false, "ToolpathExporterFcode::convertPrintingLayer",
               "Should be printing or UV layer");
  }

  // Add image
  setTransform();
  for (auto& shape : current_layer_->children()) {
    convertShape(shape);
  }
  if (this->cancelled_)
    return;
  element_cnt_[1] = 1;

  // Generate task
  proc.enter_printer_mode();
  float ink = current_layer_->ink();
  int multipass = current_layer_->multipass();
  float black_ratio, actual_saturation;
  if (layer_module_ == LayerModule::PRINTER_4C) {
    // for 4c, saturation 100 means saturation 3 in printer
    black_ratio = 3 * ink / 100.0;
    if (config_.enable_multipass_compensation) {
      QVector<double> extra_factors = {0.6,  0.85, 1,    1.15, 1.3,
                                       1.43, 1.55, 1.65, 1.75, 1.85};
      double extra_factor_4c = extra_factors[qMin(multipass - 1, 9)];
      black_ratio = black_ratio / multipass * extra_factor_4c;
    }
    actual_saturation = 1;
  } else if (is_uv_layer_) {
    actual_saturation = 1;
    // ink: 0 ~ 100
    black_ratio = qMin(ink / (config_.enable_multipass_compensation ? multipass : 1) / 100, 1.0f);
  } else if (config_.enable_multipass_compensation) {
    actual_saturation = qMin(int(std::ceil(ink / multipass)), 9);
    black_ratio = qMin(ink / (multipass * actual_saturation), 1.0f);
  } else {
    actual_saturation = ink;
    black_ratio = 1;
  }

  if (layer_module_ == LayerModule::PRINTER) {
    // only need for printer
    QByteArray nozzle_settings_payload = generate_nozzle_setting_payload(
        actual_saturation, config_.nozzle_voltage, config_.nozzle_pulse_width);
    proc.write_printer_packet(17, nozzle_settings_payload);
  }

  double right_padding = is_uv_layer_ ? current_layer_->rightPadding() : 0;
  double min_padding;
  if (!isnan(config_.min_printing_padding)) {
    min_padding = config_.min_printing_padding;
  } else {
    min_padding = get_default_min_padding(hardware_, layer_module_, config_.expected_module);
  }

  GenerateTaskKwargs printing_kwargs;
  printing_kwargs.reverse_y = config_.is_reverse_engraving;
  printing_kwargs.multipass = multipass;
  printing_kwargs.black_ratio = black_ratio;
  printing_kwargs.repeat = layer_repeat_;
  printing_kwargs.speed = layer_speed_;
  printing_kwargs.padding_dist =
      get_padding_dist(min_padding, layer_speed_ / 60, config_.padding_acc);
  printing_kwargs.padding_dist_right =
      get_padding_dist(right_padding, layer_speed_ / 60, config_.padding_acc);
  factory_->generate_task_code(printing_kwargs);
  proc.exit_printer_mode();
  proc.set_toolhead_pwm(0);
  proc.moveto(NamedArgs().rs(0));
}

void ToolpathExporterFcode::outputPrintingTestFcode() {
  if (support_info.PRINTING_SCRIPTS) {
    if (has_printing_task_) {
      // 0002: pure prespray task
      if (!config_.skip_prespray && !config_.burst_refresh &&
          hasattr(macros, MacroFunc::test_cartridge)) {
        proc.start_task_script_block("xMIN", "0002");
        qInfo() << "Prespray" << config_.prespray_times << "times";
        macros->test_cartridge(config_.prespray_times);
        proc.end_task_script_block();
      }
      // 0005: task before printing
      if (hasattr(macros, MacroFunc::remove_printer_lid)) {
        proc.start_task_script_block("xMIN", "0005");
        macros->remove_printer_lid();
        proc.end_task_script_block();
      }
      // 0006: task after printing
      if (hasattr(macros, MacroFunc::put_back_printer_lid)) {
        proc.start_task_script_block("xMIN", "0006");
        macros->put_back_printer_lid();
        proc.end_task_script_block();
      }
      // 0007: pure extend table
      if (hasattr(macros, MacroFunc::go_to_standby_pos)) {
        proc.start_task_script_block("xMIN", "0007");
        macros->go_to_standby_pos();
        if (hasattr(macros, MacroFunc::extend_table)) {
          macros->extend_table();
        }
        proc.end_task_script_block();
      }
      // 0008: pure reset table
      if (hasattr(macros, MacroFunc::reset_table)) {
        proc.start_task_script_block("xMIN", "0008");
        macros->reset_table();
        macros->post_table_motion();
        proc.end_task_script_block();
      }
    }
  } else {
    // printing test, prespray task
    if (is_v2_ && prespray_module_ != LayerModule::NONE && !config_.prespray.isEmpty()) {
      QPointF offset = config_.module_offsets[prespray_module_];
      proc.start_task_script_block("xMIN", "0001");
      if (!has_job_origin_) {
        proc.grbl_system_cmd(0);
      }
      InwardRect clip_rect = getClipRect(InwardRect(), offset, prespray_module_);
      PresprayParams prespray_params_test;
      prespray_params_test.work_area_mm = work_area_mm_;
      prespray_params_test.module = prespray_module_;
      prespray_params_test.prespray = config_.prespray;
      prespray_params_test.clip_rect_mm = clip_rect;
      prespray_params_test.module_offsets = config_.module_offsets;
      prespray_params_test.travel_speed = config_.travel_speed;
      prespray_params_test.do_test = true;
      prespray_params_test.has_job_origin = has_job_origin_;
      prespray_params_test.job_origin = config_.job_origin;
      prespray_params_test.is_rotary_task = is_rotary_task_;
      prespray_params_test.rotary_z_motion = config_.enable_rotary_z_move;
      prespray_params_test.reverse_4c = hw_profile.reverse_4c;
      generate_prespray_code(proc, prespray_params_test);
      proc.end_task_script_block();
      // 0002 pure prespray task
      proc.start_task_script_block("xMIN", "0002");
      PresprayParams prespray_params_pure;
      prespray_params_pure.work_area_mm = work_area_mm_;
      prespray_params_pure.module = prespray_module_;
      prespray_params_pure.prespray = config_.prespray;
      prespray_params_pure.clip_rect_mm = clip_rect;
      prespray_params_pure.module_offsets = config_.module_offsets;
      prespray_params_pure.travel_speed = config_.travel_speed;
      prespray_params_pure.do_test = false;
      prespray_params_pure.has_job_origin = has_job_origin_;
      prespray_params_pure.job_origin = config_.job_origin;
      prespray_params_pure.is_rotary_task = is_rotary_task_;
      prespray_params_pure.rotary_z_motion = config_.enable_rotary_z_move;
      prespray_params_pure.reverse_4c = hw_profile.reverse_4c;
      generate_prespray_code(proc, prespray_params_pure);
      proc.end_task_script_block();
    }
  }
}

void ToolpathExporterFcode::writePreviewImage() {
  // Note: preview image is not handled right now
  QImage dummy_preview_bitmap = QImage(1, 1, QImage::Format_ARGB32);
  dummy_preview_bitmap.fill(Qt::white);
  QByteArray byteArray;
  QBuffer buffer(&byteArray);
  dummy_preview_bitmap.save(&buffer, "PNG");
  proc.write_string("PREV", 4);
  proc.write_string(byteArray.data(), byteArray.size(), true);
}

bool ToolpathExporterFcode::convertShape(const ShapePtr& shape,
                                         bool from_group) {
  const PathShape* path;
  // Add bitmap or group with bitmap to laser_bitmaps_
  bool has_bitmap = false;
  switch (shape->type()) {
    case Shape::Type::Group:
      has_bitmap = convertGroup(dynamic_cast<GroupShape*>(shape.get()));
      if (has_bitmap && !from_group && convert_target_ == ConvertTarget::NON_BITMAP) {
        laser_bitmaps_.prepend(shape);
      }
      break;
    case Shape::Type::Bitmap:
      has_bitmap = true;
      if (convert_target_ == ConvertTarget::NON_BITMAP) {
        element_cnt_[1]++;
        if (!from_group) {
          laser_bitmaps_.prepend(shape);
        }
      } else {
        convertBitmap(dynamic_cast<BitmapShape*>(shape.get()));
      }
      break;
    case Shape::Type::Path:
    case Shape::Type::Text:
      if (convert_target_ != ConvertTarget::BITMAP_ONLY) {
        convertPath(dynamic_cast<PathShape*>(shape.get()));
      }
      break;
    default:
      break;
  }
  return has_bitmap;
}

bool ToolpathExporterFcode::convertGroup(const GroupShape* group) {
  bool has_filled = false;
  setTransform(group->globalTransform());
  if (convert_target_ == ConvertTarget::BITMAP_ONLY) {
    for (auto shape_rit = group->children().crbegin(); shape_rit != group->children().crend(); shape_rit++) {
      convertShape(*shape_rit, true);
    }
  } else {
    for (auto& shape : group->children()) {
      has_filled |= convertShape(shape, true);
    }
  }
  setTransform();
  return has_filled;
}

void ToolpathExporterFcode::convertBitmap(const BitmapShape* bmp) {
  if (layer_is_galvo_ && convert_target_ == ConvertTarget::BITMAP_ONLY) {
    // A galvo expands its own raster (§19.5), so the image is prepared here and
    // walked later, once per block -- never painted into a workspace.
    if (bmp->depthPass() > 0) {
      // The layer owns these for the whole export, as the gcode path assumes too.
      galvo_depth_bitmaps_.append(bmp);
      return;
    }
    QTransform transform = global_transform_ * laser_raster_factory_->get_transform();
    QRectF bbox_px = transform.mapRect(bmp->boundingRect());
    transform = bmp->transform() * transform;
    QImage image = bmp->sourceImage()
                       .transformed(transform, bmp->gradient()
                                                   ? Qt::SmoothTransformation
                                                   : Qt::FastTransformation)
                       .convertToFormat(QImage::Format_ARGB32);
    bbox_px.setWidth(image.width());
    bbox_px.setHeight(image.height());
    clearTransparent(&image);
    ++galvo_debug_bitmap_;
    writeGalvoDebugBitmap(image, "1-source");
    if (bmp->gradient()) {
      // Tone becomes dot density, the way the gcode path does it: dither to one
      // bit, then one dot per surviving pixel. Three steps, in this order:
      // the threshold clears near-white speckle while it is still near white,
      // the tone curve and the remap then move what is left, and the dither
      // spreads the result.
      applyThreshold(&image, config_.galvo_threshold);
      writeGalvoDebugBitmap(image, "2-threshold");
      // What is blank in the picture, kept for the seams and for the wait
      // before a jump across a blank. The curve and the remap leave white
      // white, so this is taken before them only to be the picture rather
      // than what they make of it.
      const QImage source = image.convertToFormat(QImage::Format_Grayscale8);
      // A Mopa layer keeps the linear tone, as it keeps out of the handling
      // of dot runs (applyGalvoLayerParams): the table was measured on the
      // CO2 tube.
      applyToneCurve(&image,
                     layer_module_ == LayerModule::GALVO_MOPA
                         ? GalvoToneCurve::linear()
                         : config_.galvo_tone_curve,
                     config_.galvo_tone_min, config_.galvo_tone_max);
      writeGalvoDebugBitmap(image, "3-remapped");
      texturizeLaserImage(&image, false);
      if (config_.galvo_dither_blue_noise) {
        // On the pixel grid the raster factory will put it on (add_bitmap
        // rounds the corner the same way), so neighbouring images and
        // neighbouring tiles share one mask.
        image = ditherBlueNoise(image, int(std::round(bbox_px.left())),
                                int(std::round(bbox_px.top())));
      } else {
        image = image.convertToFormat(QImage::Format_Mono,
                                      Qt::MonoOnly | Qt::DiffuseAlphaDither)
                    .convertToFormat(QImage::Format_Grayscale8);
      }
      writeGalvoDebugBitmap(image, "4-dithered");
      laser_raster_factory_->add_bitmap(image, bbox_px, true, source);
      return;
    } else {
      image = imageBinarize(&image, bmp->thrsh_brightness());
      dilateBinaryBitmap(&image);
      texturizeLaserImage(&image, true);
    }
    laser_raster_factory_->add_bitmap(image, bbox_px, bmp->gradient());
    return;
  }
  QTransform transform = global_transform_ * factory_->get_transform();
  QRectF new_dirty_area = transform.mapRect(bmp->boundingRect());
  transform = bmp->transform() * transform;
  QImage transformed_image =
      bmp->sourceImage()
          .transformed(transform, bmp->gradient() ? Qt::SmoothTransformation
                                                  : Qt::FastTransformation)
          .convertToFormat(QImage::Format_ARGB32);
  // Note: width and height of new_dirty_area could be floating point, use transformed_image's width and height instead to prevent rounding issue
  new_dirty_area.setWidth(transformed_image.width());
  new_dirty_area.setHeight(transformed_image.height());
  if (bmp->gradient()) {
    if (!is_laser_layer_) {
      if (layer_module_ == LayerModule::PRINTER_4C) {
        factory_->add_image_by_color(transformed_image, new_dirty_area, bmp->color());
      } else {
        factory_->add_image(transformed_image, new_dirty_area);
      }
    } else if (bmp->pwm()) {
      texturizeLaserImage(&transformed_image, false);
      if (!config_.enable_fast_gradient) {
        clearTransparent(&transformed_image);
        transformed_image = transformed_image.convertToFormat(QImage::Format_Mono)
                .convertToFormat(QImage::Format_Grayscale8);
      }
      factory_->add_image(transformed_image, new_dirty_area);
    } else {
      clearTransparent(&transformed_image);
      texturizeLaserImage(&transformed_image, false);
      ImageSharpenDialog sharpener = ImageSharpenDialog();
      sharpener.loadImage(transformed_image);
      sharpener.onSharpnessChanged(1);
      sharpener.onRadiusChanged(2);
      transformed_image = sharpener.getSharpenedImage()
                                   .convertToFormat(QImage::Format_Mono,
                                                    Qt::MonoOnly | Qt::DiffuseAlphaDither)
                                   .convertToFormat(QImage::Format_Grayscale8);
      factory_->add_image(transformed_image, new_dirty_area);
    }
  } else if (is_laser_layer_) {
    transformed_image = imageBinarize(&transformed_image, bmp->thrsh_brightness());
    dilateBinaryBitmap(&transformed_image);
    texturizeLaserImage(&transformed_image, true);
    factory_->add_image(transformed_image, new_dirty_area);
  } else {
    // Note: use ARGB version to prevent transparent converted to white and
    // clear previous data
    imageBinarizeARGB32(&transformed_image, bmp->thrsh_brightness());
    factory_->add_image(transformed_image, new_dirty_area);
  }
  if (convert_target_ == ConvertTarget::BITMAP_ONLY) {
    factory_->set_pwm_engraving(config_.enable_pwm && bmp->pwm());
    outputBitmapFcode();
    factory_->get_workspace()->invalidate();
  }
}

void ToolpathExporterFcode::convertPath(const PathShape* path) {
  bool has_filled =
      ((path->isFilled() && current_layer_->type() == Layer::Type::Mixed) ||
       current_layer_->type() == Layer::Type::Fill ||
       current_layer_->type() == Layer::Type::FillLine);
  if (has_filled) {
    if (layer_is_galvo_) {
      // A galvo cannot engrave the bitmap the other machines fill into, so the
      // outline is kept and cut as hatch lines instead (§19.5).
      laser_hatch_factory_->add_filled_path(
          (path->transform() * global_transform_).map(path->path()),
          path->path().fillRule() == Qt::OddEvenFill);
      return;
    }
    QPainterPath transformed_path = (path->transform() * global_transform_ *
                                     laser_filled_factory_->get_transform())
                                        .map(path->path());
    QRectF path_bounding_rect = transformed_path.boundingRect();

    laser_filled_factory_->add_filled_path(transformed_path, path_bounding_rect);
  } else {
    QPainterPath transformed_path = (path->transform() * global_transform_ *
                                     laser_path_factory_->get_transform())
                                        .map(path->path());
    laser_path_factory_->add_path(transformed_path);
  }
}

void ToolpathExporterFcode::clearWhite(QImage* src, QRect dirty_area) {
  Q_ASSERT_X(src->allGray(), "ToolpathExporterFcode",
             "Input image for clearWhite() must be grayscaled");
  Q_ASSERT_X(src->format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for clearWhite() must be Format_ARGB32");
  const RectBorders borders = getRectBorders(dirty_area.intersected(src->rect()));
  for (int y = borders.top; y < borders.bottom_exclusive; ++y) {
    QRgb* ptr = (QRgb*)src->scanLine(y);
    for (int x = borders.left; x < borders.right_exclusive; ++x) {
      int gray = qGray(ptr[x]);
      if (gray == WHITE_PIXEL) {
        // Set alpha to 0
        ptr[x] = 0;
      }
    }
  }
}

void ToolpathExporterFcode::clearTransparent(QImage* src) {
  Q_ASSERT_X(src->allGray(), "ToolpathExporterFcode",
             "Input image for clearTransparent() must be grayscaled");
  Q_ASSERT_X(src->format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for clearTransparent() must be Format_ARGB32");

  for (int y = 0; y < src->height(); ++y) {
    QRgb* ptr = (QRgb*)src->scanLine(y);
    for (int x = 0; x < src->width(); ++x) {
      int alpha = qAlpha(ptr[x]);
      if (alpha == 255) continue;
      // composite with white background
      int gray = qGray(ptr[x]);
      int blended = (gray * alpha + 255 * (255 - alpha)) / 255;
      ptr[x] = qRgba(blended, blended, blended, 255);
    }
  }
}

/**
 * Map every pixel's darkness t = 1 - gray / 255 to lo + (hi - lo) * t, in
 * place. White (t = 0) stays white, so a blank area never grows dots; the
 * floor only lifts tones that are already there. A no-op at 0 / 1.
 */
void ToolpathExporterFcode::remapTone(QImage* src, double lo, double hi) {
  Q_ASSERT_X(src->format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for remapTone() must be Format_ARGB32");
  if (lo <= 0 && hi >= 1) return;
  for (int y = 0; y < src->height(); ++y) {
    QRgb* ptr = (QRgb*)src->scanLine(y);
    for (int x = 0; x < src->width(); ++x) {
      const int gray = qGray(ptr[x]);
      if (gray >= WHITE_PIXEL) continue;
      const double t = lo + (hi - lo) * (1.0 - gray / 255.0);
      const int out = qBound(0, int(std::lround(255.0 * (1.0 - t))), 255);
      ptr[x] = qRgba(out, out, out, 255);
    }
  }
}

/**
 * Where each grey lands as dot density, in place: a pixel's darkness becomes
 * curve.density(grey), and that is then remapped to lo + (hi - lo) * t as
 * remapTone() does -- in one step, so the result is rounded onto the image's
 * 256 levels once. White stays white whatever the table says of grey 255. A
 * linear curve is remapTone() and nothing else.
 */
void ToolpathExporterFcode::applyToneCurve(QImage* src,
                                           const GalvoToneCurve& curve,
                                           double lo, double hi) {
  Q_ASSERT_X(src->format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for applyToneCurve() must be Format_ARGB32");
  if (curve.isLinear()) {
    remapTone(src, lo, hi);
    return;
  }
  const bool remap = !(lo <= 0 && hi >= 1);
  int table[256];
  for (int gray = 0; gray < 256; gray++) {
    double t = curve.density(gray);
    if (remap) {
      t = lo + (hi - lo) * t;
    }
    table[gray] = qBound(0, int(std::lround(255.0 * (1.0 - t))), 255);
  }
  for (int y = 0; y < src->height(); ++y) {
    QRgb* ptr = (QRgb*)src->scanLine(y);
    for (int x = 0; x < src->width(); ++x) {
      const int gray = qGray(ptr[x]);
      if (gray >= WHITE_PIXEL) continue;
      const int out = table[gray];
      ptr[x] = qRgba(out, out, out, 255);
    }
  }
}

/**
 * Apply the layer's engraving texture in-place. redither converts the textured
 * grays back to a binary image (for images that must stay binarized, e.g.
 * threshold bitmaps and filled paths).
 */
void ToolpathExporterFcode::applyThreshold(QImage* src, int threshold) {
  Q_ASSERT_X(src->format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for applyThreshold() must be Format_ARGB32");
  if (threshold >= 255) return;  // only pure white would go, and it is white
  for (int y = 0; y < src->height(); ++y) {
    QRgb* ptr = (QRgb*)src->scanLine(y);
    for (int x = 0; x < src->width(); ++x) {
      if (qGray(ptr[x]) >= threshold) {
        ptr[x] = qRgba(255, 255, 255, 255);
      }
    }
  }
}

QImage ToolpathExporterFcode::ditherBlueNoise(const QImage& src, int origin_x,
                                              int origin_y) {
  Q_ASSERT_X(src.format() == QImage::Format_ARGB32, "ToolpathExporterFcode",
             "Input image for ditherBlueNoise() must be Format_ARGB32");
  constexpr int n = kGalvoBlueNoiseSize;
  QImage out(src.size(), QImage::Format_Grayscale8);
  for (int y = 0; y < src.height(); ++y) {
    const QRgb* in = (const QRgb*)src.constScanLine(y);
    uchar* dst = out.scanLine(y);
    const uint16_t* mask =
        kGalvoBlueNoise + ((((origin_y + y) % n) + n) % n) * n;
    const int mx = ((origin_x % n) + n) % n;
    for (int x = 0; x < src.width(); ++x) {
      // A dot where the darkness beats the mask's threshold for this site:
      // (rank + 0.5) / n^2, so white never dots and black always does. In
      // integers: (255 - gray) / 255 > (rank + 0.5) / n^2.
      const int rank = mask[(mx + x) % n];
      const long long dark = 255 - qGray(in[x]);
      dst[x] = dark * 2 * n * n > (2LL * rank + 1) * 255 ? 0 : 255;
    }
  }
  return out;
}

void ToolpathExporterFcode::writeGalvoSeamsImage(
    const QVector<GalvoBlock>& blocks) {
  if (config_.galvo_debug_image.isEmpty() || !config_.galvo_kpass ||
      blocks.size() < 2 || !laser_raster_factory_) {
    return;
  }
  const std::shared_ptr<const GalvoKpassSeams> seams =
      laser_raster_factory_->kpassSeams();
  if (!seams || seams->verticalSeams() + seams->horizontalSeams() == 0) {
    return;
  }
  const QRect range = seams->pixelRange();
  const double ppx = seams->lattice().px_per_mm_x;
  const double ppy = seams->lattice().px_per_mm_y;
  const QPointF grid_offset = seams->lattice().offset;
  // The whole picture on the left, a few pixels to one; a 24 mm close-up of
  // the middle crossing on the right, every pixel twice its size.
  const int shrink = qMax(1, (range.width() + 1599) / 1600);
  const QImage overview = laser_raster_factory_->renderDots(range, shrink);
  const double zoom_mm = 24;
  const int zoom_px = qRound(zoom_mm * ppx);
  const int zoom_scale = 2;
  const int title_height = 64;
  const int gap = 24;
  QImage image(overview.width() + gap + zoom_px * zoom_scale,
               title_height + qMax(overview.height(), zoom_px * zoom_scale),
               QImage::Format_ARGB32);
  image.fill(Qt::white);
  QPainter painter(&image);
  const QColor pass_colour[4] = {QColor(214, 39, 40), QColor(31, 119, 180),
                                 QColor(44, 160, 44), QColor(255, 127, 14)};
  const int passes = seams->passes();
  // mm (the frame dots are emitted in) -> pixel grid
  auto grid_x = [&](double mm) { return (mm + grid_offset.x()) * ppx; };
  auto grid_y = [&](double mm) { return (mm + grid_offset.y()) * ppy; };

  // --- overview
  painter.drawImage(0, title_height, overview);
  painter.save();
  painter.translate(0, title_height);
  painter.setClipRect(0, 0, overview.width(), overview.height());
  auto ox = [&](double mm) { return (grid_x(mm) - range.left()) / shrink; };
  auto oy = [&](double mm) { return (grid_y(mm) - range.top()) / shrink; };
  painter.setPen(QPen(QColor(90, 90, 90), 1, Qt::DotLine));
  for (const GalvoBlock& block : blocks) {
    painter.drawRect(QRectF(QPointF(ox(block.region.left()), oy(block.region.top())),
                            QPointF(ox(block.region.right()), oy(block.region.bottom()))));
  }
  for (int p = 0; p < passes; p++) {
    painter.setPen(QPen(pass_colour[p % 4], 1));
    const int stride = passes * qMax(1, shrink * 2 / passes);
    for (int s = 0; s < seams->verticalSeams(); s++) {
      QPolygonF line;
      for (int row = range.top(); row <= range.bottom(); row++) {
        if (seams->passOf(row) != p || ((row - range.top()) / passes) % qMax(1, stride / passes) != 0) {
          continue;
        }
        line << QPointF(ox(seams->verticalCut(s, row, p)),
                        (row + 0.5 - range.top()) / shrink);
      }
      painter.drawPolyline(line);
    }
    for (int s = 0; s < seams->horizontalSeams(); s++) {
      QPolygonF line;
      for (int col = range.left(); col <= range.right(); col += qMax(1, shrink * 2)) {
        line << QPointF((col + 0.5 - range.left()) / shrink,
                        oy(seams->horizontalCut(s, col, p)));
      }
      painter.drawPolyline(line);
    }
  }
  painter.restore();

  // --- close-up, centred on the middle vertical seam and the middle
  // horizontal one (or the middle of the picture along an axis with none)
  const int vs = seams->verticalSeams() / 2;
  const int hs = seams->horizontalSeams() / 2;
  const int mid_row = range.top() + range.height() / 2;
  const int mid_col = range.left() + range.width() / 2;
  double cy_px = mid_row;
  if (seams->horizontalSeams() > 0) {
    cy_px = grid_y(seams->horizontalCut(hs, mid_col, 0));
  }
  double cx_px = mid_col;
  if (seams->verticalSeams() > 0) {
    cx_px = grid_x(seams->verticalCut(vs, int(cy_px), 0));
  }
  if (seams->horizontalSeams() > 0) {
    cy_px = grid_y(seams->horizontalCut(hs, int(cx_px), 0));
  }
  const QRect zoom(int(cx_px) - zoom_px / 2, int(cy_px) - zoom_px / 2, zoom_px,
                   zoom_px);
  const QImage close = laser_raster_factory_->renderDots(zoom, 1);
  const QPoint zoom_at(overview.width() + gap, title_height);
  painter.drawImage(QRect(zoom_at, close.size() * zoom_scale), close);
  painter.save();
  painter.translate(zoom_at);
  painter.setClipRect(0, 0, zoom_px * zoom_scale, zoom_px * zoom_scale);
  painter.setPen(Qt::NoPen);
  for (int row = zoom.top(); row <= zoom.bottom(); row++) {
    const int p = seams->passOf(row);
    painter.setBrush(pass_colour[p % 4]);
    for (int s = 0; s < seams->verticalSeams(); s++) {
      // each row is cut once, by its own pass
      const double x = (grid_x(seams->verticalCut(s, row, p)) - zoom.left()) * zoom_scale;
      painter.drawRect(QRectF(x - 1.5, (row - zoom.top()) * zoom_scale, 3, zoom_scale));
    }
  }
  painter.setBrush(Qt::NoBrush);
  for (int p = 0; p < passes; p++) {
    painter.setPen(QPen(pass_colour[p % 4], 1.5));
    for (int s = 0; s < seams->horizontalSeams(); s++) {
      QPolygonF line;
      for (int col = zoom.left(); col <= zoom.right(); col++) {
        line << QPointF((col + 0.5 - zoom.left()) * zoom_scale,
                        (grid_y(seams->horizontalCut(s, col, p)) - zoom.top()) * zoom_scale);
      }
      painter.drawPolyline(line);
    }
  }
  painter.restore();
  painter.setPen(QColor(120, 120, 120));
  painter.drawRect(QRect(zoom_at, QSize(zoom_px * zoom_scale, zoom_px * zoom_scale)));

  // --- title
  painter.setFont(QFont(painter.font().family(), 11));
  painter.setPen(QColor(40, 40, 40));
  const GalvoKpassSeams::Params& asked = config_.galvo_kpass_params;
  auto used = [](double value, double wanted) {
    return value == wanted ? QString::number(value)
                           : QString("%1 (asked %2: no room in the field)")
                                 .arg(value)
                                 .arg(wanted);
  };
  const QStringList title = {  // NOLINT
      QString("K-pass walk: %1 block(s), tile %2 x %3 mm, K = %4 (%5); "
              "rows cut beside a dot: %6; columns x passes cut beside a dot: "
              "%7; tiles handed to a neighbour: %8")
          .arg(blocks.size())
          .arg(config_.galvo_block_size.width())
          .arg(config_.galvo_block_size.height())
          .arg(passes)
          .arg(asked.directions)
          .arg(seams->inkedCutRows())
          .arg(seams->inkedCutColumns())
          .arg(seams->handovers().size()),
      QString("vertical seams: %1 +/- %2 mm, spread %3 mm;  horizontal "
              "seams: %4, spread %5 mm;  one colour per pass")
          .arg(seams->minCost() ? "cheapest path" : "walk")
          .arg(used(seams->usedVWalk(), asked.vseam_walk))
          .arg(used(seams->usedVSpread(), asked.vseam_spread))
          .arg(seams->horizontalMinCost()
                   ? QString("cheapest path +/- %1 mm, pulled to a walk +/- "
                             "%2 mm")
                         .arg(used(seams->usedHRange(),
                                   asked.hseam_min_cost_range))
                         .arg(used(seams->usedHWalk(), asked.hseam_walk))
                   : QString("walk +/- %1 mm")
                         .arg(used(seams->usedHWalk(), asked.hseam_walk)))
          .arg(used(seams->usedHSpread(), asked.hseam_spread)) +
          (seams->verticalBlend() > 0 || seams->horizontalBlend() > 0
               ? QString(";  dots mixed at random across %1 / %2 mm around "
                         "each vertical / horizontal cut")
                     .arg(seams->verticalBlend())
                     .arg(seams->horizontalBlend())
               : QString()),
      QString("right: %1 mm around the middle crossing, one mark per row "
              "where its pass cuts the vertical seam, one line per pass "
              "along the horizontal one")
          .arg(zoom_mm),
  };
  for (int i = 0; i < title.size(); i++) {
    painter.drawText(8, 18 + i * 19, title[i]);
  }
  painter.end();
  const QString path =
      galvoDebugPath(QString("-layer%1-seams").arg(current_layer_id_));
  if (image.save(path)) {
    qInfo() << "[Export] galvo seams ->" << path;
  } else {
    qWarning() << "[Export] could not write the galvo seams image to" << path;
  }
}

void ToolpathExporterFcode::texturizeLaserImage(QImage* image, bool redither) {
  if (!layer_texture_enabled_ || !image || image->isNull()) {
    return;
  }
  applyLaserTexture(image, layer_texture_params_);
  if (redither) {
    *image = image
                 ->convertToFormat(QImage::Format_Mono,
                                   Qt::MonoOnly | Qt::DiffuseDither)
                 .convertToFormat(QImage::Format_Grayscale8);
  }
}

void ToolpathExporterFcode::dilateBinaryBitmap(QImage* image) {
  if (!is_laser_layer_ || kernel_.empty() || !image || image->isNull()) {
    return;
  }
  cv::Mat cv_image = QImageToMat(*image);
  cv::dilate(cv_image, cv_image, kernel_);
  *image = MatToQImage(cv_image);
}

void ToolpathExporterFcode::homeZAxis() {
  proc.moveto(NamedArgs().rz(-1));
}

void ToolpathExporterFcode::backToHome() {
  NamedArgs args = NamedArgs()
                       .rx(config_.home_pos.x())
                       .ry(config_.home_pos.y())
                       .set_is_travel();
  if (is_galvo_machine_) {
    // The gantry of a galvo machine positions rather than traverses, and this
    // run home is no different -- the ordinary travel speed is too quick for it.
    args.rf(config_.galvo_travel_speed);
  }
  proc.moveto(args);
}

void ToolpathExporterFcode::handleCancel() {
  this->cancelled_ = true;
  if (factory_)
    factory_->handleCancel();
  if (laser_filled_factory_)
    laser_filled_factory_->handleCancel();
  if (laser_path_factory_)
    laser_path_factory_->handleCancel();
  if (laser_hatch_factory_)
    laser_hatch_factory_->handleCancel();
  if (laser_raster_factory_)
    laser_raster_factory_->handleCancel();
  if (laser_depth_factory_)
    laser_depth_factory_->handleCancel();
}

/**
 * Update progress and emit signal if necessary
 * Also check if the process is cancelled
 */
void ToolpathExporterFcode::onProgressChanged(double value, bool absolute) {
  // TODO: rewrite progress calculation
  current_progress_ = absolute ? value : current_progress_ + value;
  // 5% for pre-task, 5% for printing test and post-task
  int new_progress = 5 + 90 * (processed_layer_cnt_ + (processed_repeat_times_ + current_progress_) / total_repeat_times_) / total_layer_cnt_;
  if (new_progress > progress_) {
    progress_ = new_progress;
    if (dialog_ != nullptr) {
      dialog_->setValue(progress_);
    } else {
      Q_EMIT progressChanged(progress_);
    }
  }
  // Always call processEvents to receive the cancellation signal quickly
  QCoreApplication::processEvents();
}
