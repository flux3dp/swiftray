#pragma once

#include <QList>
#include <QString>
#include <QTransform>
#include <QColor>
#include <QPainterPath>
#include <QImage>
#include <QFont>
#include "shape/stl-placement.h"

namespace MySVG {
    struct Node {
        QList<QString> node_names;
        QString layer_name;
        int type;
        QTransform trans;
        QColor color;
        bool visible;
        QPainterPath qpath;
        QImage image;
        QFont font;
        QString text;
        bool fill;
        bool is_symbol;
        bool gradient;
        int threshold;
        bool pwm;
        int depthPass;
        double depthZStep;
        /** Set only for a 3D mesh/point-cloud placeholder or photo projection. */
        StlPlacement stl_placement;

        // The layer's first-level element this node belongs to, as the address
        // of that element's QSvgNode: unique within one parse and meaningless
        // after it. Empty outside a BVG read and for nodes that live in <defs>
        // until a <use> copies them.
        QString item_key;
    };

    struct BeamLayerConfig {
        int order_index;
        bool visible;
        float speed;
        float power;
        QColor color;
        QString title;
        int repeat;
        float height;
        float z_step;
        int diode;
        float backlash;

        double min_power;
        bool is_one_way_engraving;
        bool is_one_way_engraving_reversed;
        int module;
        int ink;
        double printing_speed;
        int multipass;
        int halftone;
        double am_density;
        float printing_strength;
        double c_ratio;
        double m_ratio;
        double y_ratio;
        double k_ratio;
        float smooth;
        QString raw_am_angle_map;
        QString raw_color_curves_map;
        int refresh_interval;
        int nozzle_mode;
        double nozzle_offset_x;
        double nozzle_offset_y;
        float focus;
        bool focus_rev;
        float focus_step;
        bool focus_step_rev;
        double ce_z_limit;
        int interpolation;
        double right_padding;
        // px, -1 for unset, overrides the global printing paddings when >= 0
        int printing_top_padding;
        int printing_bot_padding;
        int uv_printing_repeat;
        int uv_curing_after;
        int uv_curing_repeat;
        int uv_strength;
        int uv_x_step;
        int frequency;
        int pulse_width;
        double q_pulse_width;
        double fill_interval;
        double fill_angle;
        bool fill_bidirectional;
        // data-biDirectional present and 0: the layer asked for one direction.
        // A galvo raster, which alternates by default, goes by this and not by
        // fill_bidirectional, whose own default (absent = false) is a fill's.
        bool raster_unidirectional = false;
        bool fill_hatch;
        // UV heat mitigation, see ToolpathExporter::outputLayerFillGcode()
        bool fill_interleave;   // engrave the scan lines in an interleaved order
        int fill_dwell_time;    // us, pause after each scan line; <= 0 = off (the frontend stores a disabled value as its negative)
        bool fill_dwell_adaptive; // subtract the line's own marking time from the pause
        int dotting_time;
        // Inner engraving (3D objects), see ToolpathExporter::stlEngraveKind()
        bool stl_dot_mode;            // data-stl-mode != "line": dot unless explicitly line
        double stl_point_spacing;     // mm, <= 0 uses the exporter default
        double stl_layer_spacing;     // mm, line Z step and dot-fill inset step; <= 0 uses the default
        double stl_min_layer_spacing; // mm, > 0 opts line slicing into adaptive planes
        bool stl_solid;               // dot mode only: also sample inward shells
        bool stl_fill_caps;           // line mode only: also fill the top and bottom faces
        double stl_cap_interval;      // mm, face fill scan-line interval; <= 0 uses the default
        double wobble_step;
        double wobble_diameter;
        int air_assist;
        QString raw_bbox;
        int laser_delay;
        double laser_frequency;  // kHz, 0 for machine default
        int dpmm;
        bool is_high_quality;
        // Laser engraving texture
        bool texture;
        int texture_mode;  // 1 = random noise, 2 = angled stripes
        double texture_random_intensity;
        double texture_stripe_angle;
        double texture_stripe_interval;
        double texture_stripe_intensity;
        bool s_curve_enable;
        float s_curve_a0;
        float s_curve_a_max;
        float s_curve_jerk;
        // data-galvoTiling, kept as the raw string so a value this build does
        // not know falls back to the grid in Layer::setParameters.
        QString galvo_tiling;
        // data-galvoOverrides: the layer's own galvo settings as a JSON object,
        // raw; read in Layer::setParameters.
        QString galvo_overrides;
    };

    enum ReadType {
        InSingleLayer,
        ByLayers,
        ByColors,
        BVG
    };
}
