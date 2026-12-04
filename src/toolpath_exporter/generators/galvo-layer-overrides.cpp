#include "galvo-layer-overrides.h"

#include <QDebug>
#include <QSet>

QStringList applyGalvoLayerOverrides(GalvoParams& g, const QJsonObject& o) {
  static const QSet<QString> known = {
      "galvo_laser_on_delay",     "galvo_laser_off_delay",
      "galvo_start_comp",         "galvo_start_comp_idle",
      "galvo_start_comp_gain",    "galvo_start_comp_max",
      "galvo_end_skip_dots",      "galvo_end_skip_min_run",
      "galvo_end_skip_visit",     "galvo_short_run_off_factor",
      "galvo_list_end_wait",      "galvo_start_comp_gain_scale",
      "galvo_block_start_delay",
  };
  QStringList unknown;
  for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
    if (!known.contains(it.key())) {
      unknown << it.key();
    }
  }

  // The same reads and clamps as the job's (ToolpathExporterFcode::parseParam),
  // each behind its own key so that a missing one keeps what the job set.
  if (o.contains("galvo_laser_on_delay")) {
    g.laser_on_delay_us = o["galvo_laser_on_delay"].toDouble(g.laser_on_delay_us);
  }
  if (o.contains("galvo_laser_off_delay")) {
    g.laser_off_delay_us = o["galvo_laser_off_delay"].toDouble(g.laser_off_delay_us);
  }
  GalvoDotRuns::Settings& runs = g.dot_runs;
  if (o.contains("galvo_start_comp")) {
    runs.start_comp = o["galvo_start_comp"].toBool(runs.start_comp);
  }
  if (o.contains("galvo_start_comp_idle") || o.contains("galvo_start_comp_gain")) {
    // One table in two lists: read together, refused together.
    bool idle_ok = true;
    bool gain_ok = true;
    const std::vector<double> idle =
        o.contains("galvo_start_comp_idle")
            ? GalvoDotRuns::parseList(o["galvo_start_comp_idle"].toString(), &idle_ok)
            : runs.idle_ms;
    const std::vector<double> gain =
        o.contains("galvo_start_comp_gain")
            ? GalvoDotRuns::parseList(o["galvo_start_comp_gain"].toString(), &gain_ok)
            : runs.gain_us;
    if (!idle_ok || !gain_ok || !runs.setTable(idle, gain)) {
      qWarning() << "[Export] a layer's galvo_start_comp_idle / _gain are not "
                    "two lists of one length with ascending idle times; the "
                    "job's table is kept";
      if (o.contains("galvo_start_comp_idle")) unknown << "galvo_start_comp_idle";
      if (o.contains("galvo_start_comp_gain")) unknown << "galvo_start_comp_gain";
    }
  }
  if (o.contains("galvo_start_comp_gain_scale")) {
    // A layer-only key: the table in force (the job's, or the one this layer
    // just gave) with every debt multiplied. A grid of test cells can then
    // vary how much is made up with one number, where a table cannot be an
    // axis. 0 owes nothing after a gap; the first run of a list still owes
    // max_us.
    const double scale = qMax(0.0, o["galvo_start_comp_gain_scale"].toDouble(1.0));
    for (double& gain : runs.gain_us) {
      gain *= scale;
    }
  }
  if (o.contains("galvo_start_comp_max")) {
    runs.max_us = qMax(0.0, o["galvo_start_comp_max"].toDouble(runs.max_us));
  }
  if (o.contains("galvo_end_skip_dots")) {
    runs.end_skip_dots = qMax(0, o["galvo_end_skip_dots"].toInt(runs.end_skip_dots));
  }
  if (o.contains("galvo_end_skip_min_run")) {
    runs.end_skip_min_run = qMax(1, o["galvo_end_skip_min_run"].toInt(runs.end_skip_min_run));
  }
  if (o.contains("galvo_end_skip_visit")) {
    runs.end_skip_visit_us = qMax(0.0, o["galvo_end_skip_visit"].toDouble(runs.end_skip_visit_us));
  }
  if (o.contains("galvo_short_run_off_factor")) {
    runs.short_run_off_factor =
        qMax(0.0, o["galvo_short_run_off_factor"].toDouble(runs.short_run_off_factor));
  }
  if (o.contains("galvo_list_end_wait")) {
    g.list_end_wait_us = qMax(0.0, o["galvo_list_end_wait"].toDouble(g.list_end_wait_us));
  }
  // ms here and us in the params, as in the job's. The wait is a block's, and
  // a layer's blocks are written with the layer's params.
  if (o.contains("galvo_block_start_delay")) {
    g.block_start_delay_us =
        qMax(0.0, o["galvo_block_start_delay"].toDouble(g.block_start_delay_us / 1000)) * 1000;
  }
  return unknown;
}
