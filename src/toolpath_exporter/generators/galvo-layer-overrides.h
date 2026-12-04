#pragma once

#include <QJsonObject>
#include <QStringList>

#include "galvo-list.h"

/**
 * A layer's own values for some of the galvo settings a job carries
 * (`data-galvoOverrides` on the layer, a JSON object keyed like the job's
 * params). Written by the HEXA G parameter test, whose coupons vary one of
 * these settings from cell to cell, each cell being a layer.
 *
 * Only settings that live in GalvoParams and take effect per list can be
 * given this way: the laser on / off delays, and how the runs of a dithered
 * image's dots are started and ended. Anything else a job carries -- the jump
 * delay (applied once at job start), the seam strategy, tiling, tone -- is
 * not a layer's to change, and its key comes back as unknown.
 *
 * Keys that are absent leave `g` alone, so an empty object changes nothing.
 * Values are clamped the way the job's own are. Returns the keys it did not
 * apply.
 */
QStringList applyGalvoLayerOverrides(GalvoParams& g, const QJsonObject& overrides);
