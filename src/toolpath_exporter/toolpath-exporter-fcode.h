// Updated to
// Ghost: b10a72e5e59c5f03b7e214953557903af141d611
// Client: 1a1e65fd01c55e2a2c1b124bc04543082d7c552c

#pragma once

#include <optional>

#include "toolpath-utils.h"
#include "toolpath-exporter-constants.h"
#include "toolpath_exporter/factories/base-factory.h"
#include "toolpath_exporter/factories/galvo-tone-curve.h"
#include "toolpath_exporter/factories/laser-path-filled.h"
#include "toolpath_exporter/factories/laser-raster-galvo.h"
#include "toolpath_exporter/factories/laser-path.h"
#include "toolpath_exporter/generators/fcode-generator.h"
#include "toolpath_exporter/generators/galvo-approach.h"
#include "toolpath_exporter/macros/base-macros.h"
#include "layer.h"
#include "shape/bitmap-shape.h"
#include "shape/group-shape.h"
#include "shape/path-shape.h"
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QProgressDialog>
#include <QVector>
#include <functional>
#include <vector>

enum class ConvertTarget {
  ALL,         // printer and uv
  NON_BITMAP,  // laser first pass
  BITMAP_ONLY  // laser second pass
};

enum class ProgressType {
  PRE_TASK,
  LAYERS,
  PRE_LAYER,
  LAYER_PATH,
  LAYER_BITMAP,
  POST_LAYER,
  POST_TASK
};

struct Config {
  // mm/min
  float min_speed = 3;
  float travel_speed = 7500;  // default val = 7500 in ghost, 12000 in client
  float a_travel_speed = 2000;
  float path_travel_speed =
      7500;  // default val = 3600 for ador, 7500 for others
  float vector_speed_limit = 0;
  float curve_speed_limit = 0;
  // mm^2/s
  float padding_acc = 4000;
  float z_acc = NAN;
  AccelerationData fill_acc = {};
  AccelerationData path_acc = {};
  // mm
  float min_engraving_padding = NAN;
  float min_printing_padding = NAN;
  float spinning_axis_coord_mm = -1;
  float z_offset = 0;
  float loop_compensation = 0;
  float engraving_erode = 0;
  InwardRect workarea_clip = {};
  QPointF diode_offset;
  QPointF job_origin;
  QPointF home_pos;
  QMap<LayerModule, QPointF> module_offsets;
  QRectF prespray;
  // px
  int printing_top_padding = -1;  // use -1 (invalid value) to indicate not set
  int printing_bot_padding = -1;
  int printing_slice_width = -1;
  int printing_slice_height = -1;
  // fountion on/off
  bool enable_pwm = true;
  bool enable_diode = false;
  bool enable_autofocus = false;
  bool enable_custom_backlash = false;
  bool enable_fast_gradient = false;
  bool enable_mock_fast_gradient = false;
  bool enable_multipass_compensation = false;
  bool enable_rotary_z_move = false;
  bool enable_segmentation = false;
  bool enable_s_curve = false;
  bool is_one_way_printing = false;
  bool is_diode_one_way_engraving = false;
  bool is_reverse_engraving = false;
  bool skip_prespray = false;
  bool burst_refresh = false;
  int prespray_times = 3;
  QString color_order;  // 4C ink order by cartridge slot, e.g. "cymk"
  bool use_ga_reorder = true;
  // other
  MachineModules expected_module = MachineModules::NONE;
  float rotary_y_ratio = 1;
  float nozzle_voltage = NAN;
  float nozzle_pulse_width = NAN;
  int watt = 0;
  // --- galvo (HEXA II), see HX2_GALVO_PROTOCOL.md -------------------------
  // Addressable field of the galvo, mm across. 110 mm means +/- 55 mm about the
  // lens centre (§19.4).
  double galvo_field_mm = 110;
  /**
   * The travel a galvo module costs the gantry, when the caller would rather
   * say than let get_boundary's table decide. Already the union over the
   * modules, so it stands for every one of them and is not combined further.
   *
   * Temporary: the values belong to the machine (galvo_work_range) and will
   * come from there once Beam Studio can read them, at which point both ends
   * go back to a fixed number.
   */
  std::optional<InwardRect> galvo_boundary;
  // How far the gantry moves between galvo blocks, mm. Not a free number: it is
  // a whole count of X and Y full steps, so the head can only ever stand on
  // multiples of it and anything in between is unaddressable. Smaller than the
  // field, so neighbouring blocks can reach into each other.
  QSizeF galvo_block_size = QSizeF(100, 100);
  // mm. Total width of the band two neighbouring blocks share, over which a
  // dithered raster thins its dots out so the two add up to one covering.
  // Zero turns the blend off and the seam becomes a hard edge again.
  double galvo_dot_blend_overlap = 10;
  // mm. Square a dithered image's dots change owner in across that band; zero
  // changes owner site by site (LaserRasterGalvoFactory::Blend::dot_grain).
  double galvo_dot_blend_grain = 0;
  // mm. How far along a scan line a run holds its owner before it can change
  // hands; a dithered image changes site by site instead.
  double galvo_line_blend_segment = 2;
  // Where a dithered image's tone lands as dot density: a pixel's darkness t
  // (0 white .. 1 black) becomes galvo_tone_min + (max - min) * t before it is
  // dithered, white staying white. The CO2 tube marks a dot only while it has
  // been firing in the last few ms, so a floor keeps light tones dense enough
  // to stay lit; the ceiling stops the fully-dark tones burning deeper than
  // the darkest the material shows (test10, 2026-11-05). 0 / 1 leave the tone
  // alone.
  double galvo_tone_min = 0;
  double galvo_tone_max = 1;
  // What the darkness t above is, before that remap: a table from grey to dot
  // density (GalvoToneCurve), since density is not darkness on a CO2 tube --
  // or "linear", t = 1 - grey / 255, which is what it was before the table.
  // The default is the table the machine tests used. A Mopa layer is linear
  // whatever this says: the table was measured on the CO2 head.
  GalvoToneCurve galvo_tone_curve = GalvoToneCurve::measured();
  // A gradient image's pixel at or above this (0 black .. 255 white) is cleared
  // to white before the remap, so near-white speckle lays no dots -- the remap's
  // floor would otherwise lift it into view. 255 only touches pure white.
  int galvo_threshold = 255;
  // How a gradient image becomes dots: a blue-noise mask tiled over the pixel
  // grid (factories/galvo-blue-noise.h), or Qt's error diffusion.
  bool galvo_dither_blue_noise = true;
  // Before a jump across a blank of the picture at least _min mm long, the
  // beam waits _wait us on the dot it leaves (LaserRasterGalvoFactory::Blend).
  // 0 since the runs of dots are started and ended (GalvoParams::dot_runs): a
  // short run already holds five dwells on its last dot and a long one leaves
  // its afterglow to its last dots, so this wait only stacked on top. 300 was
  // the value before that, and is what to send with the run handling off.
  double galvo_blank_jump_wait = 0;
  double galvo_blank_jump_min = 0.5;
  // The K-pass walk seam strategy, "dot-kpass-walk" (GalvoKpassSeams).
  bool galvo_kpass = false;
  GalvoKpassSeams::Params galvo_kpass_params;
  // Seconds between two passes of a stop under that strategy.
  double galvo_pass_pause = 0;
  bool galvo_band_dots = false;
  /** The simulator's processDot block, for the hybrid's band dots. */
  LaserRasterGalvoFactory::Blend::DotProcess galvo_dot_process;
  double galvo_line_blend_overlap = 10;
  LaserRasterGalvoFactory::BlendProfile galvo_line_blend_profile =
      LaserRasterGalvoFactory::BlendProfile::SuperGranular;
  LaserRasterGalvoFactory::RunEmission galvo_line_blend_emission =
      LaserRasterGalvoFactory::RunEmission::Checkerboard;
  LaserRasterGalvoFactory::BlendProfile galvo_dot_blend_profile =
      LaserRasterGalvoFactory::BlendProfile::Granular;
  // mm/min. How fast the gantry moves between galvo blocks. Slower than the
  // ordinary travel speed: a galvo job parks, settles and waits for the sync
  // at every block, so the move is a positioning step rather than a traverse.
  // TODO: provisional, waiting on measurement.
  float galvo_travel_speed = 6000;
  // Where to drop a picture of the tiling, for looking at what the splitter
  // decided. Empty, and nothing is drawn.
  QString galvo_debug_image;
  // Baseline galvo parameters. Everything a list's prologue needs that the
  // layer itself does not carry; see §19.3 and §6.2.
  GalvoParams galvo_params;
  // Split a list once it reaches this many records; 0 leaves lists whole. The
  // protocol sets no upper bound (§19.7).
  int galvo_max_list_commands = 0;
  // galvo_jump_delay_* was sent: the window in galvo_params is not the card's
  // own and goes into the job's metadata for the player (GALVO_OPTICS).
  bool galvo_jump_delay_set = false;
  // Walk every row of blocks left to right, from a park a column left of the
  // batch, so each park is reached moving +X and the gantry's backlash lands the
  // same way every time. Off runs the rows as a serpentine, which saves the fly
  // back but reaches every other row's parks moving -X. Beam Studio sends its
  // galvo-fix-backlash flag here; kept switchable until the mechanics are
  // measured.
  bool galvo_fix_backlash = true;
  // mm. Before a park at (x, y) the gantry first goes to (x - bx, y - by), then
  // takes up Y, then X, so every park is reached moving +Y and then +X. Zero
  // leaves that axis out. Read from galvo_backlash_x / galvo_backlash_y; a
  // caller that still sends only galvo_fix_backlash gets (5, 0) for true.
  double galvo_backlash_x = 5;
  double galvo_backlash_y = 0;
  // Seconds. A sleep before every park of a layer that has work, but the
  // first; for the exhaust to clear the smoke of the tile before.
  double galvo_tile_pause = 0;
  // Developer aid: before its content, every block of a stitched raster marks
  // the seams it borders with short ticks outside the content -- on the
  // lattice line, and on the edges of the K-pass blend band when there is one
  // -- so a seam can be found on the work (emitGalvoSeamMarks()).
  bool galvo_mark_seams = false;
};

class ToolpathExporterFcode : public QObject {
  Q_OBJECT

 public:
  ToolpathExporterFcode(const QJsonObject* param,
                        const QString* thumbnail) noexcept;

  std::string toString();
  void save(QDataStream* out);
  float getTimeCost();
  QJsonObject getMetadata();
  bool convertStack(const QList<LayerPtr>& layers, QProgressDialog* dialog = nullptr);

 Q_SIGNALS:
  void progressChanged(int value);

 public Q_SLOTS:
  void handleCancel();

 private:
  ToolpathProcessor proc;
  std::unique_ptr<BaseBitmapFactory> factory_;
  std::unique_ptr<BaseBitmapFactory> laser_filled_factory_;  // Use another factory to keep filled path data
  std::unique_ptr<LaserPathFactory> laser_path_factory_;
  // Galvo only: filled paths become vector hatch instead of raster (§19.5).
  std::unique_ptr<LaserPathFilledFactory> laser_hatch_factory_;
  // Galvo only: bitmaps are expanded here into marks and dots, for the same
  // reason. Depth bitmaps are held apart because they run a pass per threshold.
  std::unique_ptr<LaserRasterGalvoFactory> laser_raster_factory_;
  // Depth bitmaps run a pass per threshold and are held apart for it.
  std::unique_ptr<LaserRasterGalvoFactory> laser_depth_factory_;
  QVector<const BitmapShape*> galvo_depth_bitmaps_;
  QVector<std::shared_ptr<Workspace>> workspaces_ = {};
  QVector<ShapePtr> laser_bitmaps_;

  // Basic config
  Config config_;
  HardwareType hardware_ = HardwareType::Beambox;
  HardwareProfile hw_profile;
  SupportInfo support_info;
  std::shared_ptr<BaseMacros> macros;
  int magic_number_ = 0;
  bool is_v2_ = false;
  // HEXA II routes laser layers through the galvo board instead of the gantry.
  bool is_galvo_machine_ = false;
  bool is_rotary_task_ = false;
  bool is_3d_task_ = false;
  bool has_job_origin_ = false;
  bool has_printing_task_ = false;
  QSizeF work_area_mm_;
  QTransform transform_base_ = QTransform::fromScale(1.0 / CANVAS_MM_RATIO, 1.0 / CANVAS_MM_RATIO);

  // Updated for each layer
  LayerPtr current_layer_;
  LayerPtr current_layer_2_;
  int layer_repeat_ = 1;
  float layer_speed_;       // mm/min
  float layer_path_speed_;  // mm/min
  float layer_backlash_ = 0;
  float layer_pwm_scale_ = 1;
  bool layer_is_high_quality_ = false;
  bool layer_texture_enabled_ = false;
  LaserTextureParams layer_texture_params_;
  LayerModule layer_module_;
  bool is_laser_layer_ = false;
  bool layer_is_galvo_ = false;
  bool is_printing_layer_ = false;
  bool is_uv_layer_ = false;
  QPointF layer_offset_;
  PrintingColor layer_color_;
  InwardRect layer_clip_;  // mm
  cv::Mat kernel_;

  QJsonArray post_config_;
  int current_layer_id_ = 0;
  LayerModule last_module_ = LayerModule::NONE;
  PrintingColor last_color_;
  QString last_sub_type_;

  // Updated during processing
  QSet<LayerModule> all_modules_;
  ConvertTarget convert_target_ = ConvertTarget::ALL;
  bool did_home_z_ = false;
  QTransform global_transform_;
  LayerModule prespray_module_ = LayerModule::NONE;
  // Task progress
  QProgressDialog* dialog_ = nullptr;
  bool cancelled_ = false;
  int total_layer_cnt_ = 1;
  int processed_layer_cnt_ = 0;
  int total_repeat_times_ = 1;
  int processed_repeat_times_ = 0;
  int element_cnt_[2] = {0, 0};  // 0 Path, 1 Filled Path + Bitmap
  int total_element_cnt_ = 0;
  double bitmap_progress_unit_ = 0;
  double current_progress_ = 0;  // progress within current repeat
  int progress_ = 0;

  void parseParam(const QJsonObject& paramPtr);
  void setTransform(QTransform transform = QTransform());
  /**
   * The travel a module costs the gantry: what the caller stated, or the
   * built-in table. Both the layer clip and the head's own range are cut from
   * this, and they have to be cut from the same thing -- a head allowed to
   * stand where the drawing is not allowed to reach, or the reverse, is a
   * lattice that does not line up with the work it is planning for.
   */
  /** Scoped acceleration override for a galvo layer; see the definition. */
  class GalvoPathAcc;

  InwardRect moduleBoundary(LayerModule module) const;
  InwardRect getClipRect(InwardRect current, QPointF offset, LayerModule module, bool rotary = false);
  void onProgressChanged(double value, bool absolute);
  // Layer task
  void convertLayer();
  void preprocessLaserLayer();
  void convertLaserLayer();
  // Galvo counterpart of convertLaserLayer(): parks the head once per tile and
  // writes the geometry as galvo lists (§19).
  void convertGalvoLaserLayer();
  // One head position in the tiling.
  struct GalvoBlock {
    // The tile itself, mm in the layer frame. Its centre is where the head parks.
    QRectF region;
    // `region` with seam ownership settled: a tile keeps its right and bottom
    // edges and, unless it starts a row or column, gives up its left and top
    // ones, so geometry lying along a seam belongs to the tile above or to the
    // left of it rather than being marked by both.
    QRectF clip;
    // Where the gantry stands: a lattice point of the block displacement, which
    // is not the centre of `region` once an edge cell has stretched.
    QPointF park;
    // Position in the lattice, and which sides have a neighbour to share a
    // seam with. Dithered raster needs both: the parity decides which half of
    // the screen this block keeps, and the flags which edges it blends across.
    int col = 0;
    int row = 0;
    bool has_left = false;
    bool has_right = false;
    bool has_top = false;
    bool has_bottom = false;
    // Whether the gantry backs off before this park and comes at it +Y then +X
    // (Config::galvo_backlash_x / _y), so the backlash is always taken up the
    // same way. Cleared once made, where a park is used more than once.
    // `approach` is unused since the approach became per park.
    QPointF approach;
    bool has_approach = false;
    // A lattice tile of an Auto layer's stitched batch; only the debug image
    // reads it, to tell these from the stops that engrave whole objects.
    bool stitched = false;
  };

  // Where the head itself can stand, mm in the layer frame: the work area less
  // the travel this module costs.
  /**
   * One gantry stop of a layer tiled by object: the objects it engraves whole,
   * and the factories holding exactly those, built once and kept for every
   * repeat. Its own factories are what keep two objects whose boxes overlap
   * from engraving each other's geometry.
   */
  struct GalvoObjectCluster {
    QRectF bounds;  // union of its objects, mm, in the frame the factories emit
    QPointF park;
    std::unique_ptr<LaserPathFactory> path;
    std::unique_ptr<LaserPathFilledFactory> hatch;
    std::unique_ptr<LaserRasterGalvoFactory> raster;
    std::unique_ptr<LaserRasterGalvoFactory> depth;
    QVector<const BitmapShape*> depth_bitmaps;
  };
  /** What the galvo factories are built from, kept so each cluster gets the same. */
  FactoryKwargs laser_kwargs_;
  /**
   * The layer is a galvo layer whose objects get stops of their own: tiled by
   * object, or Auto with at least one object that fits a field.
   */
  bool layer_galvo_by_object_ = false;
  /** Layer::GalvoTiling::Auto: an object that fits no field is tiled, not refused. */
  bool layer_galvo_auto_ = false;
  /** A park of this layer has already been made (see Config::galvo_tile_pause). */
  bool galvo_layer_parked_ = false;
  /**
   * Where the last galvo park left the gantry, across the layers of one module;
   * unknown at the start and after a layer of another module. The backlash
   * approach of the next park goes by it (generators/galvo-approach.h).
   */
  std::optional<QPointF> galvo_gantry_at_;
  int galvo_gantry_module_ = -1;
  std::vector<GalvoObjectCluster> galvo_clusters_;
  /**
   * Auto only: the objects that fit no single field, in factories of their
   * own, tiled on the lattice after the stops above. Its `park` is unused.
   */
  std::unique_ptr<GalvoObjectCluster> galvo_stitched_;
  QRectF galvoHeadTravel() const;
  void createGalvoFactories();
  /**
   * @return false when nothing was planned because no object of an Auto layer
   * fits a field: the layer is then the grid's, built the way the grid builds it.
   */
  bool planGalvoObjectClusters(const LayerPtr& line_layer,
                               const LayerPtr& fill_layer);
  void swapGalvoCluster(GalvoObjectCluster& cluster);
  void convertGalvoObjectLayer();
  // Tiles `content` (mm, layer frame) into galvo blocks, in the order to run.
  QVector<GalvoBlock> planGalvoBlocks(const QRectF& content) const;
  // Fill the writer's prologue state from the current layer.
  void applyGalvoLayerParams();
  // Turn the layer's bitmaps into greyscale images the raster factory can walk.
  void prepareGalvoBitmaps();
  // Park at each block in turn and let `emit_content` write into it.
  // `centre_when_done` brings the mirrors home at the end of the last block,
  // for when this is the end of the galvo's work.
  // `seam_marks_around`: the content the blocks cover, when the seams'
  // ticks (Config::galvo_mark_seams) are to be marked around it; empty, none.
  void emitGalvoBlocks(const QVector<GalvoBlock>& blocks,
                       const std::function<void()>& emit_content,
                       double progress_from,
                       double progress_to,
                       bool centre_when_done = false,
                       const QRectF& seam_marks_around = QRectF());
  // The ticks of Config::galvo_mark_seams that fall to `block`.
  void emitGalvoSeamMarks(const GalvoBlock& block,
                          const QVector<GalvoBlock>& blocks,
                          const QRectF& around);
  // Depth engraving: a pass per threshold, stepping Z between them.
  void convertGalvoDepthBitmaps(const GalvoBlock* fixed_block = nullptr,
                                bool centre_when_done = true,
                                double progress_from = 0.5,
                                double progress_to = 1.0);
  // Draw what the splitter decided: where the head stands and how far the beam
  // reaches from there. Opt-in via Config::galvo_debug_image.
  void writeGalvoDebugImage(const QVector<GalvoBlock>& blocks,
                            const QRectF& content) const;
  // Config::galvo_debug_image with `suffix` worked in before its extension
  // (or ".png" added when it has none).
  QString galvoDebugPath(const QString& suffix) const;
  // Every bitmap of a galvo layer, as it was drawn, after the tone remap and
  // after the dither, beside the tiling image. Opt-in the same way.
  void writeGalvoDebugBitmap(const QImage& image, const QString& stage);
  // Under the K-pass walk, where every pass cuts every seam, over the dithered
  // image, with a close-up of the middle crossing. Opt-in like the others.
  void writeGalvoSeamsImage(const QVector<GalvoBlock>& blocks);
  /** A gradient image's first step: pixels at or above `threshold` to white. */
  static void applyThreshold(QImage* src, int threshold);
  /**
   * Blue-noise dither of an ARGB32 grey image whose top-left pixel is
   * (origin_x, origin_y) on the pixel grid: Grayscale8, 0 where a dot goes.
   */
  static QImage ditherBlueNoise(const QImage& src, int origin_x, int origin_y);
  int galvo_debug_bitmap_ = 0;
  void outputLayerPathFcode();
  void outputBitmapFcode();
  void convertPrintingLayer();
  // Sub task / block
  void outputPrintingTestFcode();
  void writePreviewImage();
  // Shape conversion
  bool convertShape(const ShapePtr& shape, bool from_group = false);
  bool convertGroup(const GroupShape* group);
  void convertBitmap(const BitmapShape* bmp);
  void convertPath(const PathShape* path);
  // Image processing functions
  void clearWhite(QImage* src, QRect dirty_area);
  void clearTransparent(QImage* src);
  void remapTone(QImage* src, double lo, double hi);
  void applyToneCurve(QImage* src, const GalvoToneCurve& curve, double lo,
                      double hi);
  void dilateBinaryBitmap(QImage* src);
  void texturizeLaserImage(QImage* src, bool redither);
  // Move related functions
  void homeZAxis();
  void backToHome();
};
