#pragma once

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QSizeF>
#include <QString>
#include <QVector>
#include <memory>

/**
 * The seams of the K-pass walk strategy ("dot-kpass-walk") for one dithered
 * raster: which lattice cell lays each dot.
 *
 * A dithered image is laid in K passes per stop, pass p taking the rows whose
 * index on the machine's pixel grid is p modulo K. A seam is not a straight
 * line and not a band: each vertical seam is a path wandering either side of
 * the lattice edge, and every pass cuts at that path plus an offset of its own,
 * so the K cuts of one seam lie spread across a few millimetres and no two
 * neighbouring rows change hands at the same place. Horizontal seams work the
 * same way along x. A dot belongs to the cell its position falls in once every
 * seam has been cut for its row's pass -- exactly one cell, so nothing is laid
 * twice and nothing is left out.
 *
 * The path of a vertical seam is either a slow random walk, or (min_cost) the
 * cheapest path within the walk's range through the image's own tone: it
 * drifts into blank areas and around small features that poke across the
 * lattice edge, and is the walk wherever the image gives it no reason to
 * leave. Where such a path runs in a blank strip the per-pass offsets close
 * up, so all K cuts fall inside the blank. A horizontal seam can be given the
 * same (hseam_min_cost), the picture transposed, within a range of its own.
 *
 * Everything is worked out once for the whole lattice and then only read, so
 * every block asks the same object and gets answers that agree.
 * Measured on HEXA G: playground test61 (f, g, i), see
 * beam-studio docs/prd/hexa-ii-galvo/galvo-seam-kpass-walk.md section 7.4.
 */
class GalvoKpassSeams {
 public:
  struct Params {
    int passes = 4;
    /** One letter per pass, cycled: U = bottom to top, D = top to bottom. */
    QString directions = "UDUD";
    /** mm either side of the lattice edge the path may wander. */
    double vseam_walk = 6;
    /** mm from the first pass's cut to the last one's. */
    double vseam_spread = 7.5;
    double hseam_walk = 1;
    double hseam_spread = 2;
    /** mm of seam over which the walk turns once. */
    double walk_length = 10;
    /** Vertical seams follow the cheapest path through the tone. */
    bool min_cost = true;
    /**
     * Horizontal seams do too. Their walk is small, so the path gets a range
     * of its own: mm either side of the lattice edge, the walk being only what
     * it is pulled to. On by default since test131 / 132 (2026-11-26) ran it
     * on the machine.
     */
    bool hseam_min_cost = true;
    double hseam_min_cost_range = 6;
    /**
     * mm. Total width of a band around each cut of a vertical (horizontal)
     * seam in which a dot is handed to the tile on either side at random
     * instead of by the side of the cut it falls on. Zero is a plain cut. The
     * cut itself -- walk, cheapest path, per-pass offset -- is worked out
     * exactly as without it, in a field narrowed along that axis by half the
     * band, so that cut and band stay inside it together.
     *
     * A cut hides a seam the gantry did not land squarely only as well as the
     * spot can: a fine Mopa spot on black paper (HEXA G, 2026-12-01) shows a
     * 0.1 mm misalignment as a line. Mixed across a band the two lattices
     * interleave instead, and the misalignment spreads into a texture. The two
     * axes get widths of their own: mixing thins each tile's rows, and the
     * Mopa still has a little of the density threshold, which the horizontal
     * seams showed more of (user, 2026-12-01).
     */
    double vseam_blend = 0;
    double hseam_blend = 0;
    /** How the far tile's share rises across the band: the dot band's profiles, normalised as it does. */
    enum class BlendCurve { Linear, Simple, Granular, SuperGranular };
    BlendCurve blend_curve = BlendCurve::Granular;
  };

  /** The lattice of stops, and the pixel grid the dots sit on. */
  struct Lattice {
    /** mm between stops; a cell is centred on (col * width, row * height). */
    QSizeF step;
    int min_col = 0;
    int max_col = 0;
    int min_row = 0;
    int max_row = 0;
    /** mm from a stop to the edge of what its beam reaches. */
    double half_field = 55;
    double px_per_mm_x = 20;
    double px_per_mm_y = 20;
    /** mm: a pixel centre is at (px + 0.5) / px_per_mm - offset. */
    QPointF offset;
  };

  /**
   * One dithered image. `rect` places it on the pixel grid; `dots` is
   * Grayscale8 with a dot wherever a pixel is not 255; `source` is the tone it
   * was dithered from, Grayscale8, 255 being blank. `source` may be null, and
   * the image is then taken to be blank for the purposes of the path.
   */
  struct Image {
    QRect rect;
    const QImage* dots = nullptr;
    const QImage* source = nullptr;
  };

  static std::shared_ptr<const GalvoKpassSeams> build(
      const Params& params, const Lattice& lattice,
      const QVector<Image>& images);

  int passes() const { return passes_; }
  /** Which pass lays the row with this index on the pixel grid. */
  int passOf(int row_px) const {
    return ((row_px % passes_) + passes_) % passes_;
  }
  /** Whether a pass runs its rows bottom to top. */
  bool passUp(int pass) const { return up_[pass]; }

  /** The lattice cell that lays the dot at this pixel. */
  void owner(int px, int py, int* col, int* row) const;
  /** mm, the blend bands in use (Params::vseam_blend / hseam_blend, or 0). */
  double verticalBlend() const { return vblend_; }
  double horizontalBlend() const { return hblend_; }
  /**
   * The far tile's share at `progress` (0 at the band's near edge, 1 at its
   * far edge) for `curve`; public for the tests.
   */
  static double farShare(Params::BlendCurve curve, double progress);

  /**
   * How far past its own edges a cell may be handed dots, mm. Zero along an
   * axis the lattice does not split.
   */
  double reachX() const { return reach_x_; }
  double reachY() const { return reach_y_; }

  // --- for the debug image and the tests ----------------------------------
  int verticalSeams() const { return vseams_.size(); }
  int horizontalSeams() const { return hseams_.size(); }
  /** mm, in the frame dots are emitted in. */
  double verticalCut(int seam, int row_px, int pass) const;
  double horizontalCut(int seam, int col_px, int pass) const;
  /** The walk range and spread after the field's margin has had its say. */
  double usedVWalk() const { return vwalk_; }
  double usedVSpread() const { return vspread_; }
  double usedHWalk() const { return hwalk_; }
  double usedHSpread() const { return hspread_; }
  bool minCost() const { return min_cost_; }
  /** Whether the horizontal seams are on the cheapest path, and its range. */
  bool horizontalMinCost() const { return hmin_cost_; }
  double usedHRange() const { return hrange_; }
  /**
   * How far a seam on the cheapest path may stray where it runs in a blank
   * strip: there the K cuts close up, so the spread need not fit beside the
   * path and it has the whole of what the field reaches past a tile, up to
   * what was asked. Never less than the range it has over ink. (Past that,
   * out to the field's edge, only where nothing at all lies beyond the
   * path on that side.)
   */
  double usedVBlankRange() const { return vwide_; }
  double usedHBlankRange() const { return hwide_; }
  /** Rows of all vertical seams whose cut for their pass has a dot beside it. */
  int inkedCutRows() const { return inked_cut_rows_; }
  /** The same for the horizontal seams, a column counting once per pass. */
  int inkedCutColumns() const { return inked_cut_columns_; }
  /** Cells whose few dots were handed to a neighbour: (col, row) -> col. */
  struct Handover {
    int col;
    int row;
    int to_col;
    int dots;
  };
  const QVector<Handover>& handovers() const { return handovers_; }
  QRect pixelRange() const { return QRect(col0_, row0_, cols_, rows_); }
  const Lattice& lattice() const { return lattice_; }

 private:
  struct Seam {
    double nominal = 0;      // mm
    QVector<float> path;     // mm off the nominal line, per row / column
    QVector<float> spread;   // 0..1 of the pass offset, per row / column
  };
  void minCostPath(Seam* seam, bool horizontal, const QVector<Image>& images);
  int countInked(const QVector<Image>& images, bool horizontal, int along_px,
                 int from_px, int to_px) const;
  int outermostInk(const QVector<Image>& images, bool horizontal,
                   int along_px, int line_px, int side, int reach_px) const;
  void ownerUnmapped(int px, int py, int* col, int* row) const;

  Lattice lattice_;
  int passes_ = 1;
  QVector<bool> up_;
  double vwalk_ = 0, vspread_ = 0, hwalk_ = 0, hspread_ = 0;
  double hrange_ = 0;  // mm; 0 unless the horizontal seams seek a path
  double vwide_ = 0;   // mm; the path's range inside a blank strip
  double hwide_ = 0;
  double walk_length_ = 10;
  double vblend_ = 0, hblend_ = 0;  // mm
  // mm: the field past a stop the cuts may use, once half the band is set
  // aside, across the vertical and across the horizontal seams
  double vhalf_ = 0, hhalf_ = 0;
  Params::BlendCurve blend_curve_ = Params::BlendCurve::Granular;
  bool min_cost_ = false;
  bool hmin_cost_ = false;
  double reach_x_ = 0, reach_y_ = 0;
  QVector<double> voff_;  // mm per pass
  QVector<double> hoff_;
  int col0_ = 0, row0_ = 0, cols_ = 0, rows_ = 0;
  QVector<Seam> vseams_;  // indexed by row - row0_
  QVector<Seam> hseams_;  // indexed by col - col0_
  QVector<Handover> handovers_;
  int inked_cut_rows_ = 0;
  int inked_cut_columns_ = 0;
};
