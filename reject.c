//------------------------------------------------------------------------
// REJECT : Generate the reject table (exact line-of-sight, multi-threaded)
//------------------------------------------------------------------------
//
//  GL-Friendly Node Builder (C) 2000-2007 Andrew Apted
//
//  Based on 'BSP 2.3' by Colin Reed, Lee Killough and others.
//
//  The line-of-sight algorithm is adapted from ZenNode / ZokumBSP:
//    ZenNode (C) 1995-2004 Marc Rousseau
//    ZokumBSP (C) 2016-2024 Kim Roar Foldoy Hauge
//  Both are GPL v2 or later, as is this file.
//
//  This program is free software; you can redistribute it and/or
//  modify it under the terms of the GNU General Public License
//  as published by the Free Software Foundation; either version 2
//  of the License, or (at your option) any later version.
//
//  This program is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//  GNU General Public License for more details.
//
//------------------------------------------------------------------------
//
//  How it works
//  ------------
//  A sector pair is hidden (bit set in REJECT) only when no straight line
//  can run between them without crossing a one-sided line.  Every
//  two-sided line between different sectors is treated as see-through no
//  matter what its floor/ceiling heights are, because sectors can move in
//  Doom 64 (tagged sectors, macros, manual doors).  A moving sector can
//  therefore only make sight easier than the table assumes, never harder,
//  so the table is always safe.
//
//  The work is split by source line over pthreads (the result does not
//  depend on the thread count).  All CPU cores are used by default; set
//  the environment variable BSP64_THREADS to use a different number.
//
//  Geometry is done with long double: Doom 64 coordinates are 16.16 fixed
//  point, so a cross product needs up to 64 significant bits to be exact.
//  Original vertices on a proven coarser lattice use exact double-precision
//  blocker projections; fractional intersections retain long double.
//
//  Special 999 sectors ("Blind To Monsters"): they are treated like any
//  other sector while sight is traced, then every pair involving a 999
//  sector (other than the sector with itself) is hidden afterwards.  They
//  no longer cut line of sight between the sectors on either side.
//
//------------------------------------------------------------------------

#include "system.h"
#include "false_surface.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <float.h>
#include <limits.h>
#include <assert.h>

#include "reject.h"
#include "level.h"
#include "node.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"


#ifndef REJECT_NUM
#define REJECT_NUM long double
#endif

typedef REJECT_NUM num_t;

#define VIS_UNKNOWN  0
#define VIS_VISIBLE  1
#define VIS_HIDDEN   2

#define BLOCK_SIZE   128


// Atomic helpers for the sector visibility table shared between threads.

#if !defined(__GNUC__)
#error "reject.c needs GCC style atomic builtins"
#endif

#define LOAD8(p)        __atomic_load_n((p), __ATOMIC_RELAXED)
#define STORE8(p,v)     __atomic_store_n((p), (v), __ATOMIC_RELAXED)


// ----- structures ------------------------------------------------------

#define BLK_RING  16

typedef struct
{
  num_t x, y;
  double cached_x, cached_y;  // cached coordinates for original lattice points
  int exact;                  // cleared when a sight endpoint is interpolated
}
pt_t;
typedef struct { double lx, ly, hx, hy; int valid; } shadow_box_t;

typedef struct
{
  int id;                 // index into solids[]
  const pt_t *start, *end;
  double loX, hiX, loY, hiY;   // exact bounds of the original endpoints
  double x1, y1, x2, y2;      // original endpoints for exact projection
}
solid_t;

typedef struct
{
  const pt_t *start, *end;
  int left_sec, right_sec;
  num_t DX, DY;
  num_t lo, hi;
  pt_t *loPoint, *hiPoint;
}
trans_t;

static inline int OtherPortalSector(const trans_t *portal, int sector)
{
  return portal->left_sec == sector ? portal->right_sec : portal->left_sec;
}

typedef struct { solid_t **lines; int loIndex, hiIndex; } lineset_t;
typedef struct { int noPoints, lastPoint; const pt_t **point; } poly_t;

typedef struct
{
  trans_t *src, *tgt;
  lineset_t solidSet;
  poly_t upperPoly, lowerPoly;
}
world_t;

// everything that is written to while testing one line pair.  Each
// thread owns one of these.
typedef struct
{
  int loRow, hiRow;
  int *bound_lo, *bound_hi;
  unsigned int *checkLine;      // stamp of the last call that added the line
  unsigned int stamp;
  int blk_ring[BLK_RING];       // solids that blocked recent line pairs
  int blk_count;
  int *shadow_cache;           // -1 proven, 0 untested, otherwise last wall + 1
  int shadow_source, shadow_blocker;
  unsigned char *ignore;
  solid_t **testLines;
  const pt_t **polyPoints;
  num_t X, Y, DX, DY;
  pt_t p[4];
}
ctx_t;


// ----- shared, read-only while the line pairs are tested ---------------

// The projection uses only differences, products and sums. On a 1/128
// lattice within the signed 16-bit map range, scaled differences are at
// most 2^23 and sums of two products at most 2^47. Double therefore performs
// those operations exactly, just as long double does. Fractional split
// points still require the original arithmetic.
static int exact_projection;
static int num_solid;
static solid_t *solids;

static int num_trans;
static trans_t *transes;
static shadow_box_t *shadow_boxes;    // bounds of each sector's see-through lines

static int rej_sectors;

static unsigned char *rej_table;       // rej_sectors * rej_sectors bytes

// block grid holding the solid lines
static num_t grid_x0, grid_y0;
static int grid_cols, grid_rows;
static int *cell_start;                // grid_cols*grid_rows + 1
static int *cell_items;                // solid ids


#define TABLE(a,b)  (rej_table[(size_t)(a) * (size_t)rej_sectors + (size_t)(b)])


static void MarkVisibility(int s1, int s2, unsigned char vis)
{
  if (LOAD8(&TABLE(s1, s2)) == VIS_UNKNOWN)
    STORE8(&TABLE(s1, s2), vis);

  if (LOAD8(&TABLE(s2, s1)) == VIS_UNKNOWN)
    STORE8(&TABLE(s2, s1), vis);
}


// ----- block grid -------------------------------------------------------

static int CellOf(num_t v)
{
  return (int) floorl((long double) (v / BLOCK_SIZE));
}

static int ClampInt(int v, int lo, int hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

// call 'visit' for every grid cell touched by the segment (conservative)
// mode 0: count, mode 1: store
static void RasterSolid(const solid_t *s, int mode, int *fill)
{
  num_t x0 = s->start->x - grid_x0, y0 = s->start->y - grid_y0;
  num_t x1 = s->end->x   - grid_x0, y1 = s->end->y   - grid_y0;

  num_t dx = x1 - x0, dy = y1 - y0;

  num_t ymin = (y0 < y1) ? y0 : y1;
  num_t ymax = (y0 < y1) ? y1 : y0;

  int ry0 = ClampInt(CellOf(ymin), 0, grid_rows - 1);
  int ry1 = ClampInt(CellOf(ymax), 0, grid_rows - 1);
  int ry;

  for (ry = ry0; ry <= ry1; ry++)
  {
    num_t ylo = ymin > ry * (num_t) BLOCK_SIZE ? ymin : ry * (num_t) BLOCK_SIZE;
    num_t yhi = ymax < (ry + 1) * (num_t) BLOCK_SIZE ? ymax : (ry + 1) * (num_t) BLOCK_SIZE;
    num_t xa, xb, xmin, xmax;
    int cx0, cx1, cx;

    if (dy == 0)
    {
      xa = x0; xb = x1;
    }
    else
    {
      xa = x0 + (ylo - y0) * dx / dy;
      xb = x0 + (yhi - y0) * dx / dy;
    }

    xmin = (xa < xb) ? xa : xb;
    xmax = (xa < xb) ? xb : xa;

    cx0 = ClampInt(CellOf(xmin), 0, grid_cols - 1);
    cx1 = ClampInt(CellOf(xmax), 0, grid_cols - 1);

    for (cx = cx0; cx <= cx1; cx++)
    {
      int cell = ry * grid_cols + cx;

      if (mode == 0)
        cell_start[cell + 1]++;
      else
        cell_items[fill[cell]++] = s->id;
    }
  }
}

static void BuildGrid(const pt_t *pts, int num_pts)
{
  int i, total;
  int *fill;
  num_t minx = 0, miny = 0, maxx = 0, maxy = 0;

  for (i = 0; i < num_pts; i++)
  {
    if (i == 0 || pts[i].x < minx) minx = pts[i].x;
    if (i == 0 || pts[i].x > maxx) maxx = pts[i].x;
    if (i == 0 || pts[i].y < miny) miny = pts[i].y;
    if (i == 0 || pts[i].y > maxy) maxy = pts[i].y;
  }

  grid_x0 = minx - 8;
  grid_y0 = miny - 8;
  grid_cols = CellOf(maxx - grid_x0) + 1;
  grid_rows = CellOf(maxy - grid_y0) + 1;

  cell_start = calloc((size_t) grid_cols * grid_rows + 1, sizeof(int));
  if (! cell_start) FatalError("Out of memory (reject grid)");

  for (i = 0; i < num_solid; i++)
    RasterSolid(&solids[i], 0, NULL);

  for (i = 0; i < grid_cols * grid_rows; i++)
    cell_start[i + 1] += cell_start[i];

  total = cell_start[grid_cols * grid_rows];

  cell_items = calloc(total > 0 ? total : 1, sizeof(int));
  fill = calloc((size_t) grid_cols * grid_rows + 1, sizeof(int));
  if (! cell_items || ! fill) FatalError("Out of memory (reject grid)");

  memcpy(fill, cell_start, ((size_t) grid_cols * grid_rows) * sizeof(int));

  for (i = 0; i < num_solid; i++)
    RasterSolid(&solids[i], 1, fill);

  free(fill);
}


// ----- region marking (per thread) --------------------------------------

// Marks the grid cells that the segment p1-p2 touches (one column range per
// row).  This runs four times for every line pair that is tested, so it uses
// plain doubles: the coordinates are exact in a double, and the column range
// is widened a little (MARK_PAD) so rounding can only add cells, never lose
// one.  Extra cells only mean a few more lines to look at.
#define MARK_PAD  1e-3

static void MarkEdge(ctx_t *c, double x0, double y0, double x1, double y1)
{
  const double inv = 1.0 / BLOCK_SIZE;

  double ymin = (y0 < y1) ? y0 : y1;
  double ymax = (y0 < y1) ? y1 : y0;
  double slope;

  // After clamping to zero, floor and truncation give the same cell
  // for every representable index, including negative coordinates.
  // Skip the repeated floor() operations without changing the grid.
  int ry0 = ClampInt((int) (ymin * inv), 0, grid_rows - 1);
  int ry1 = ClampInt((int) (ymax * inv), 0, grid_rows - 1);
  int ry;

  if (ry0 < c->loRow) c->loRow = ry0;
  if (ry1 > c->hiRow) c->hiRow = ry1;

  // An axis-aligned edge has the same padded column span in every
  // touched row. Compute it once instead of projecting the endpoints
  // and clamping the result again in each row.
  if (x0 == x1 || y0 == y1)
  {
    int cx0 = ClampInt((int) ((MIN(x0, x1) - MARK_PAD) * inv), 0, grid_cols - 1);
    int cx1 = ClampInt((int) ((MAX(x0, x1) + MARK_PAD) * inv), 0, grid_cols - 1);

    for (ry = ry0; ry <= ry1; ry++)
    {
      if (cx0 < c->bound_lo[ry]) c->bound_lo[ry] = cx0;
      if (cx1 > c->bound_hi[ry]) c->bound_hi[ry] = cx1;
    }
    return;
  }

  slope = (x1 - x0) / (y1 - y0);
  for (ry = ry0; ry <= ry1; ry++)
  {
    double ylo = ymin > ry * (double) BLOCK_SIZE ? ymin : ry * (double) BLOCK_SIZE;
    double yhi = ymax < (ry + 1) * (double) BLOCK_SIZE ? ymax : (ry + 1) * (double) BLOCK_SIZE;
    double xa, xb, xmin, xmax;
    int cx0, cx1;

    xa = x0 + (ylo - y0) * slope;
    xb = x0 + (yhi - y0) * slope;

    xmin = ((xa < xb) ? xa : xb) - MARK_PAD;
    xmax = ((xa < xb) ? xb : xa) + MARK_PAD;

    cx0 = ClampInt((int) (xmin * inv), 0, grid_cols - 1);
    cx1 = ClampInt((int) (xmax * inv), 0, grid_cols - 1);

    if (cx0 < c->bound_lo[ry]) c->bound_lo[ry] = cx0;
    if (cx1 > c->bound_hi[ry]) c->bound_hi[ry] = cx1;
  }
}

static void MarkBlockMap(ctx_t *c, world_t *w)
{
  // Every endpoint belongs to two of the four sight-region edges.
  // Convert each to grid-relative coordinates just once, retaining the
  // same subtraction and rounding as the original per-edge conversion.
  double sx = (double) (w->src->start->x - grid_x0);
  double sy = (double) (w->src->start->y - grid_y0);
  double ex = (double) (w->src->end->x - grid_x0);
  double ey = (double) (w->src->end->y - grid_y0);
  double tx = (double) (w->tgt->start->x - grid_x0);
  double ty = (double) (w->tgt->start->y - grid_y0);
  double ux = (double) (w->tgt->end->x - grid_x0);
  double uy = (double) (w->tgt->end->y - grid_y0);

  c->loRow = grid_rows;
  c->hiRow = -1;

  MarkEdge(c, sx, sy, ex, ey);
  MarkEdge(c, tx, ty, ux, uy);
  MarkEdge(c, sx, sy, ux, uy);
  MarkEdge(c, tx, ty, ex, ey);
}

static int FindInterveningLines(ctx_t *c, lineset_t *set)
{
  int row, lineCount = 0;

  // a line is "new" when its stamp is not the current one (no clearing)
  if (++c->stamp == 0)
  {
    memset(c->checkLine, 0, (num_solid + 1) * sizeof(unsigned int));
    c->stamp = 1;
  }

  for (row = c->loRow; row <= c->hiRow; row++)
  {
    int lo = c->bound_lo[row], hi = c->bound_hi[row];

    // The cells of a row span are adjacent in the packed grid.
    // Walk their combined list in exactly the same order, without
    // visiting every empty cell or reloading its end offset.
    if (lo <= hi)
    {
      int base = row * grid_cols;
      int k = cell_start[base + lo];
      int end = cell_start[base + hi + 1];

      for (; k < end; k++)
      {
        int id = cell_items[k];

        set->lines[lineCount] = &solids[id];
        lineCount += (c->checkLine[id] != c->stamp) ? 1 : 0;
        c->checkLine[id] = c->stamp;
      }
    }

    c->bound_lo[row] = grid_cols;
    c->bound_hi[row] = -1;
  }

  set->loIndex = 0;
  set->hiIndex = lineCount - 1;
  set->lines[lineCount] = NULL;

  return (lineCount > 0);
}


// ----- line pair geometry -----------------------------------------------

// Orient a local portal for projection without changing sector ownership.
static inline void ReversePortalGeometry(trans_t *t)
{
  const pt_t *start = t->start;
  t->start = t->end;
  t->end = start;
  t->DX = -t->DX;
  t->DY = -t->DY;
}

// returns 0: lines can't be compared (collinear), -1: lines cross each
// other (so they can obviously see each other), 1: ok
static int AdjustLinePair(trans_t *src, trans_t *tgt, int *bisects)
{
  num_t y1 = src->DX * (tgt->start->y - src->start->y) - src->DY * (tgt->start->x - src->start->x);
  num_t y2 = src->DX * (tgt->end->y   - src->start->y) - src->DY * (tgt->end->x   - src->start->x);
  num_t x1, x2;

  // collinear: ignore
  if (y1 == 0 && y2 == 0) return 0;

  // make sure src doesn't bisect tgt
  if ((y1 > 0 && y2 < 0) || (y1 < 0 && y2 > 0))
  {
    trans_t tmp = *src; *src = *tgt; *tgt = tmp;

    y1 = src->DX * (tgt->start->y - src->start->y) - src->DY * (tgt->start->x - src->start->x);
    y2 = src->DX * (tgt->end->y   - src->start->y) - src->DY * (tgt->end->x   - src->start->x);

    // the two lines actually intersect
    if ((y1 > 0 && y2 < 0) || (y1 < 0 && y2 > 0))
      return -1;
  }

  // make sure tgt ends up on the left of src
  if (y1 <= 0 && y2 <= 0)
  {
    ReversePortalGeometry(src);
    y1 = -y1;
    y2 = -y2;
  }

  // parallel lines
  if (y2 == y1)
  {
    x1 = src->DX * (tgt->start->x - src->start->x) + src->DY * (tgt->start->y - src->start->y);
    x2 = src->DX * (tgt->end->x   - src->start->x) + src->DY * (tgt->end->y   - src->start->y);

    if (x1 < x2)
    {
      ReversePortalGeometry(tgt);
    }
    return 1;
  }

  // look at src from tgt's point of view
  x1 = tgt->DX * (src->start->y - tgt->start->y) - tgt->DY * (src->start->x - tgt->start->x);
  x2 = tgt->DX * (src->end->y   - tgt->start->y) - tgt->DY * (src->end->x   - tgt->start->x);

  if ((x1 < 0 && x2 > 0) || (x1 > 0 && x2 < 0))
  {
    *bisects = 1;

    if (y1 > y2)
    {
      ReversePortalGeometry(tgt);
    }
  }
  else if (x1 <= 0 && x2 <= 0)
  {
    ReversePortalGeometry(tgt);
  }

  return 1;
}

static inline void RangeOfFour(num_t a, num_t b, num_t c, num_t d,
    num_t *lo, num_t *hi)
{
  num_t alo = a < b ? a : b, ahi = a < b ? b : a;
  num_t clo = c < d ? c : d, chi = c < d ? d : c;
  *lo = MIN(alo, clo);
  *hi = MAX(ahi, chi);
}

static void GetBounds(const pt_t *ss, const pt_t *se, const pt_t *ts, const pt_t *te,
    num_t *loY, num_t *hiY, num_t *loX, num_t *hiX)
{
  RangeOfFour(ss->y, se->y, ts->y, te->y, loY, hiY);
  RangeOfFour(ss->x, se->x, ts->x, te->x, loX, hiX);
}

#define IGN(c,l)  ((c)->ignore[(l)->id])

static int TrimSetBounds(ctx_t *c, lineset_t *set)
{
  if (set->loIndex >= set->hiIndex) return 0;

  while (IGN(c, set->lines[set->loIndex]))
  {
    set->loIndex++;
    if (set->loIndex >= set->hiIndex) return 0;
  }

  while (IGN(c, set->lines[set->hiIndex]))
    set->hiIndex--;

  return 1;
}

static void RotatePoint(ctx_t *c, pt_t *p, num_t x, num_t y)
{
  p->x = c->DX * (x - c->X) + c->DY * (y - c->Y);
  p->y = c->DX * (y - c->Y) - c->DY * (x - c->X);
}

// ----- blocker cache ------------------------------------------------------
//
// Most line pairs are hidden because one single solid line is in the way
// (TrimLines returns -1 for it).  Neighbouring line pairs tend to be blocked
// by the same few lines, so the lines that blocked the last pairs are tried
// first, before the cells between the two lines are even collected.  It is
// the very same test TrimLines makes, so the answer is the same, only
// quicker.

static void RememberBlocker(ctx_t *c, int id)
{
  int i;

  for (i = 0; i < c->blk_count; i++)
    if (c->blk_ring[i] == id)
      break;

  if (i == c->blk_count)
  {
    if (c->blk_count < BLK_RING) c->blk_count++;
    i = c->blk_count - 1;
  }

  // move to the front
  for (; i > 0; i--)
    c->blk_ring[i] = c->blk_ring[i-1];

  c->blk_ring[0] = id;
}

// Both the cache and the full line scan use the same projection.
typedef struct
{
  num_t loY, hiY, loX, hiX;
  num_t minX, maxX, minY;
  double dloY, dhiY, dloX, dhiX;
  double x, y, dx, dy, min_x, max_x, min_y;
  int checkBlock, exactBox, exactProjection;
}
sight_bounds_t;

static inline GCCATTR((always_inline)) int OutsideSight(const solid_t *line, const sight_bounds_t *b)
{
  // Original solid endpoints came from doubles. Use their precomputed
  // extents only when the query bounds are exactly representable too.
  // Divided sight lines can have non-representable fractional endpoints;
  // in that case (or for a degenerate box) retain the original comparisons.
  if (b->exactBox)
    return line->hiY <= b->dloY || line->loY >= b->dhiY ||
           line->loX >= b->dhiX || line->hiX <= b->dloX;

  if (line->start->y <= b->loY)
  {
    if (line->end->y <= b->loY) return 1;
  }
  else if (line->start->y >= b->hiY)
  {
    if (line->end->y >= b->hiY) return 1;
  }

  if (line->start->x >= b->hiX)
  {
    if (line->end->x >= b->hiX) return 1;
  }
  else if (line->start->x <= b->loX)
  {
    if (line->end->x <= b->loX) return 1;
  }

  return 0;
}

// Return 1 for a complete blocker, -1 when both projected endpoints
// lie entirely outside the opening, or 0 to retain the line. Only
// called for original endpoints on the proven lattice.
static inline GCCATTR((always_inline)) int ExactBlock(const solid_t *line, const sight_bounds_t *b)
{
  double sy = b->dx * (line->y1 - b->y) - b->dy * (line->x1 - b->x);
  if (sy >= 0 || sy <= b->min_y)
  {
    double ey = b->dx * (line->y2 - b->y) - b->dy * (line->x2 - b->x);
    if ((ey <= b->min_y && sy >= 0) || (ey >= 0 && sy <= b->min_y))
    {
      double sx = b->dx * (line->x1 - b->x) + b->dy * (line->y1 - b->y);
      if (sx >= b->min_x && sx <= b->max_x)
      {
        double ex = b->dx * (line->x2 - b->x) + b->dy * (line->y2 - b->y);
        if (ex >= b->min_x && ex <= b->max_x) return 1;
      }
    }
    else if ((ey >= 0 && sy >= 0) || (ey <= b->min_y && sy <= b->min_y))
      return -1;
  }
  return 0;
}

// does 'line' block the view between src and tgt completely?  (same
// conditions as in TrimLines)
static int BlocksCompletely(const ctx_t *c, const solid_t *line,
    const sight_bounds_t *b)
{
  num_t minX = b->minX, maxX = b->maxX, minY = b->minY;
  pt_t start, end;

  if (OutsideSight(line, b)) return 0;
  if (b->exactProjection) return ExactBlock(line, b) == 1;

  start.y = c->DX * (line->start->y - c->Y) - c->DY * (line->start->x - c->X);

  if (start.y >= 0 || start.y <= minY)
  {
    end.y = c->DX * (line->end->y - c->Y) - c->DY * (line->end->x - c->X);

    if ((end.y <= minY && start.y >= 0) || (end.y >= 0 && start.y <= minY))
    {
      start.x = c->DX * (line->start->x - c->X) + c->DY * (line->start->y - c->Y);

      if (start.x >= minX && start.x <= maxX)
      {
        end.x = c->DX * (line->end->x - c->X) + c->DY * (line->end->y - c->Y);

        if (end.x >= minX && end.x <= maxX)
          return 1;
      }
    }
  }

  return 0;
}

static void PrepareSight(ctx_t *c, const trans_t *src, const trans_t *tgt,
    sight_bounds_t *b, int exact)
{
  pt_t p1, p2, p3;

  b->exactProjection = exact;
  if (exact)
  {
    double sx = src->start->cached_x, sy = src->start->cached_y;
    double ex = src->end->cached_x, ey = src->end->cached_y;
    double tx = tgt->start->cached_x, ty = tgt->start->cached_y;
    double ux = tgt->end->cached_x, uy = tgt->end->cached_y;
    double dx = ux - sx, dy = uy - sy;
    double p1x = dx*(ex-sx) + dy*(ey-sy);
    double p1y = dx*(ey-sy) - dy*(ex-sx);
    double p2x = dx*(tx-sx) + dy*(ty-sy);
    double p2y = dx*(ty-sy) - dy*(tx-sx);
    double p3x = dx*(ux-sx) + dy*(uy-sy);

    b->x = sx; b->y = sy; b->dx = dx; b->dy = dy;
    b->min_x = MAX(p1x, 0);
    b->max_x = MIN(p2x, p3x); b->min_y = MIN(p1y, p2y);
    b->minX = b->min_x; b->maxX = b->max_x; b->minY = b->min_y;
    b->dloX = MIN(MIN(sx, ex), MIN(tx, ux));
    b->dhiX = MAX(MAX(sx, ex), MAX(tx, ux));
    b->dloY = MIN(MIN(sy, ey), MIN(ty, uy));
    b->dhiY = MAX(MAX(sy, ey), MAX(ty, uy));
    b->loX = b->dloX; b->hiX = b->dhiX;
    b->loY = b->dloY; b->hiY = b->dhiY;
    b->exactBox = b->dloX < b->dhiX && b->dloY < b->dhiY;
    b->checkBlock = b->min_x <= b->max_x && (dx != 0 || dy != 0);
    return;
  }
  c->X  = src->start->x;
  c->Y  = src->start->y;
  c->DX = tgt->end->x - src->start->x;
  c->DY = tgt->end->y - src->start->y;

  GetBounds(src->start, src->end, tgt->start, tgt->end,
      &b->loY, &b->hiY, &b->loX, &b->hiX);

  b->dloY = (double)b->loY; b->dhiY = (double)b->hiY;
  b->dloX = (double)b->loX; b->dhiX = (double)b->hiX;
  b->exactBox = b->loY < b->hiY && b->loX < b->hiX &&
      (num_t)b->dloY == b->loY && (num_t)b->dhiY == b->hiY &&
      (num_t)b->dloX == b->loX && (num_t)b->dhiX == b->hiX;

  RotatePoint(c, &p1, src->end->x, src->end->y);
  RotatePoint(c, &p2, tgt->start->x, tgt->start->y);
  RotatePoint(c, &p3, tgt->end->x, tgt->end->y);

  b->minX = (p1.x < 0) ? 0 : p1.x;
  b->maxX = (p2.x < p3.x) ? p2.x : p3.x;
  b->minY = (p1.y < p2.y) ? p1.y : p2.y;
  b->checkBlock = (b->minX <= b->maxX) && (c->DX != 0 || c->DY != 0);
}

// true if one of the remembered lines blocks the view between src and tgt
static int CachedBlocker(ctx_t *c, const sight_bounds_t *b)
{
  int i;

  if (! b->checkBlock)
    return 0;

  for (i = 0; i < c->blk_count; i++)
  {
    if (BlocksCompletely(c, &solids[c->blk_ring[i]], b))
    {
      if (i > 0)
      {
        int id = c->blk_ring[i];
        for (; i > 0; i--) c->blk_ring[i] = c->blk_ring[i-1];
        c->blk_ring[0] = id;
      }
      return 1;
    }
  }

  return 0;
}

// returns -1 when a single line blocks the view completely
static int TrimLines(ctx_t *c, const trans_t *src, const trans_t *tgt, const sight_bounds_t *b, lineset_t *set)
{
  num_t minX = b->minX, maxX = b->maxX, minY = b->minY;
  int linesLeft = 0;
  int checkBlock = b->checkBlock;
  int i;

  for (i = set->loIndex; i <= set->hiIndex; i++)
  {
    solid_t *line = set->lines[i];

    IGN(c, line) = 1;

    // eliminate lines completely outside the axis aligned bounding box
    if (OutsideSight(line, b)) continue;

    // stop if a single line obstructs the view completely
    if (checkBlock && b->exactProjection)
    {
      int blocked = ExactBlock(line, b);
      if (blocked > 0)
      {
        RememberBlocker(c, line->id);
        return -1;
      }
      if (blocked < 0) continue;
    }
    else if (checkBlock)
    {
      pt_t start, end;

      start.y = c->DX * (line->start->y - c->Y) - c->DY * (line->start->x - c->X);

      if (start.y >= 0 || start.y <= minY)
      {
        end.y = c->DX * (line->end->y - c->Y) - c->DY * (line->end->x - c->X);

        if ((end.y <= minY && start.y >= 0) || (end.y >= 0 && start.y <= minY))
        {
          start.x = c->DX * (line->start->x - c->X) + c->DY * (line->start->y - c->Y);

          if (start.x >= minX && start.x <= maxX)
          {
            end.x = c->DX * (line->end->x - c->X) + c->DY * (line->end->y - c->Y);

            if (end.x >= minX && end.x <= maxX)
            {
              RememberBlocker(c, line->id);
              return -1;
            }
          }
        }
        else if ((end.y >= 0 && start.y >= 0) || (end.y <= minY && start.y <= minY))
        {
          continue;
        }
      }
    }

    IGN(c, line) = 0;
    linesLeft++;
  }

  if (linesLeft == 0) return 0;

  if ((src->DX != 0 && src->DY != 0) || (tgt->DX != 0 && tgt->DY != 0))
  {
    // eliminate lines that touch the src/tgt lines but are not in view
    for (i = set->loIndex; i <= set->hiIndex; i++)
    {
      solid_t *line = set->lines[i];
      num_t y = 1;

      if (IGN(c, line)) continue;

      if (line->start == src->start || line->start == src->end)
        y = src->DX * (line->end->y - src->start->y) - src->DY * (line->end->x - src->start->x);
      else if (line->end == src->start || line->end == src->end)
        y = src->DX * (line->start->y - src->start->y) - src->DY * (line->start->x - src->start->x);
      else if (line->start == tgt->start || line->start == tgt->end)
        y = tgt->DX * (line->end->y - tgt->start->y) - tgt->DY * (line->end->x - tgt->start->x);
      else if (line->end == tgt->start || line->end == tgt->end)
        y = tgt->DX * (line->start->y - tgt->start->y) - tgt->DY * (line->start->x - tgt->start->x);

      if (y <= 0)
      {
        IGN(c, line) = 1;
        linesLeft--;
      }
    }
  }

  TrimSetBounds(c, set);

  return linesLeft;
}

// which side of the poly-line is the line on?
//    1 above (not completely below), 0 intersects, -1 below, -2 can't tell
// Original vertices and unchanged copies lie on the same proven lattice
// as the blocker projection. Every difference and cross product is exact
// in double on that lattice. Interpolated polyline endpoints may not be;
// preserve the long-double solver for every test that touches one.
static inline int IntersectsExact(const pt_t *p1, const pt_t *p2,
    const pt_t *t1, const pt_t *t2)
{
  double dx = p2->cached_x - p1->cached_x, dy = p2->cached_y - p1->cached_y;
  double y1 = dx * (t1->cached_y - p1->cached_y) - dy * (t1->cached_x - p1->cached_x);
  double y2 = dx * (t2->cached_y - p1->cached_y) - dy * (t2->cached_x - p1->cached_x);

  if (y1 > 0 && y2 > 0) return 1;
  if (y1 <= 0 && y2 <= 0) return -1;

  dx = t2->cached_x - t1->cached_x;
  dy = t2->cached_y - t1->cached_y;
  y1 = dx * (p1->cached_y - t1->cached_y) - dy * (p1->cached_x - t1->cached_x);
  y2 = dx * (p2->cached_y - t1->cached_y) - dy * (p2->cached_x - t1->cached_x);

  if (y1 > 0 && y2 > 0) return -2;
  if (y1 < 0 && y2 < 0) return -2;

  return 0;
}

static int Intersects(const pt_t *p1, const pt_t *p2, const pt_t *t1, const pt_t *t2)
{
  num_t DX, DY, y1, y2;

  if (exact_projection && p1->exact && p2->exact && t1->exact && t2->exact)
    return IntersectsExact(p1, p2, t1, t2);

  DX = p2->x - p1->x;
  DY = p2->y - p1->y;

  y1 = DX * (t1->y - p1->y) - DY * (t1->x - p1->x);
  y2 = DX * (t2->y - p1->y) - DY * (t2->x - p1->x);

  if (y1 > 0 && y2 > 0) return 1;
  if (y1 <= 0 && y2 <= 0) return -1;

  DX = t2->x - t1->x;
  DY = t2->y - t1->y;

  y1 = DX * (p1->y - t1->y) - DY * (p1->x - t1->x);
  y2 = DX * (p2->y - t1->y) - DY * (p2->x - t1->x);

  if (y1 > 0 && y2 > 0) return -2;
  if (y1 < 0 && y2 < 0) return -2;

  return 0;
}

static int FindSide(const solid_t *line, const poly_t *poly)
{
  int i, completelyBelow = 1;

  for (i = 0; i < poly->noPoints - 1; i++)
  {
    const pt_t *p1 = poly->point[i];
    const pt_t *p2 = poly->point[i + 1];

    switch (Intersects(p1, p2, line->start, line->end))
    {
      case -1: break;
      case  0: return 0;
      case -2:
      case  1: completelyBelow = 0;
    }
  }

  return completelyBelow ? -1 : 1;
}

static void AddToPolyLine(poly_t *poly, const solid_t *line)
{
  num_t DX, DY, y1 = 0, y2;
  int i, j, ptsRemoved, toCopy;

  // find new index start from the 'left'
  for (i = 0; i < poly->noPoints - 1; i++)
  {
    const pt_t *p1 = poly->point[i];
    const pt_t *p2 = poly->point[i + 1];

    DX = p2->x - p1->x;
    DY = p2->y - p1->y;

    y1 = DX * (line->start->y - p1->y) - DY * (line->start->x - p1->x);
    y2 = DX * (line->end->y   - p1->y) - DY * (line->end->x   - p1->x);

    if ((y1 > 0) != (y2 > 0)) break;
  }
  i += 1;

  // find new index start from the 'right'
  for (j = poly->noPoints - 1; j > i; j--)
  {
    const pt_t *p1 = poly->point[j - 1];
    const pt_t *p2 = poly->point[j];
    num_t ya, yb;

    DX = p2->x - p1->x;
    DY = p2->y - p1->y;

    ya = DX * (line->start->y - p1->y) - DY * (line->start->x - p1->x);
    yb = DX * (line->end->y   - p1->y) - DY * (line->end->x   - p1->x);

    if ((ya > 0) != (yb > 0)) break;
  }

  ptsRemoved = j - i;
  toCopy = poly->noPoints - j;

  if (toCopy > 0)
    memmove(&poly->point[i + 1], &poly->point[j], sizeof(pt_t *) * toCopy);

  poly->noPoints += 1 - ptsRemoved;

  poly->point[i] = (y1 > 0) ? line->start : line->end;
  poly->lastPoint = i;
}

static int PolyLinesCross(const poly_t *upper, const poly_t *lower)
{
  int foundAbove = 0, ambiguous = 0;
  int last = 0, max = upper->noPoints - 1;
  int i, j;

  if (upper->lastPoint != -1)
  {
    max  = 2;
    last = upper->lastPoint - 1;
  }

  for (i = 0; i < max; i++)
  {
    const pt_t *p1 = upper->point[last + i];
    const pt_t *p2 = upper->point[last + i + 1];

    for (j = 0; j < lower->noPoints - 1; j++)
    {
      const pt_t *p3 = lower->point[j];
      const pt_t *p4 = lower->point[j + 1];

      switch (Intersects(p1, p2, p3, p4))
      {
        case  1: foundAbove = 1; break;
        case  0: return 1;
        case -2: ambiguous = 1; break;
      }
    }
  }

  if (foundAbove) return 0;

  if (ambiguous)
  {
    const pt_t *p1 = upper->point[0];
    const pt_t *p2 = upper->point[upper->noPoints - 1];
    num_t DX = p2->x - p1->x;
    num_t DY = p2->y - p1->y;

    for (i = 1; i < lower->noPoints - 1; i++)
    {
      const pt_t *tp = lower->point[i];

      if (DX * (tp->y - p1->y) - DY * (tp->x - p1->x) < 0)
        return 1;
    }
  }

  return 0;
}

static int CorrectForNewStart(poly_t *poly)
{
  const pt_t *p0 = poly->point[0];
  int i;

  for (i = poly->noPoints - 1; i > 1; i--)
  {
    const pt_t *p1 = poly->point[i];
    const pt_t *p2 = poly->point[i - 1];
    num_t dx = p1->x - p0->x;
    num_t dy = p1->y - p0->y;
    num_t y  = dx * (p2->y - p0->y) - dy * (p2->x - p0->x);

    if (y < 0)
    {
      poly->point[i - 1] = p0;
      poly->point     += i - 1;
      poly->noPoints  -= i - 1;
      poly->lastPoint -= i - 1;
      return 1;
    }
  }

  return 0;
}

static int CorrectForNewEnd(poly_t *poly)
{
  const pt_t *p0 = poly->point[poly->noPoints - 1];
  int i;

  for (i = 0; i < poly->noPoints - 2; i++)
  {
    const pt_t *p1 = poly->point[i];
    const pt_t *p2 = poly->point[i + 1];
    num_t dx = p0->x - p1->x;
    num_t dy = p0->y - p1->y;
    num_t y  = dx * (p2->y - p1->y) - dy * (p2->x - p1->x);

    if (y < 0)
    {
      poly->point[i + 1] = p0;
      poly->noPoints    -= poly->noPoints - i - 2;
      return 1;
    }
  }

  return 0;
}

static int AdjustEndPoints(trans_t *left, trans_t *right, poly_t *upper, poly_t *lower)
{
  const pt_t *test;
  num_t dx, dy, y;
  int changed = 0;

  if (upper->lastPoint == -1) return 1;

  test = upper->point[upper->lastPoint];

  dx = test->x - left->hiPoint->x;
  dy = test->y - left->hiPoint->y;
  y  = dx * (right->hiPoint->y - left->hiPoint->y) -
       dy * (right->hiPoint->x - left->hiPoint->x);

  if (y > 0)
  {
    num_t num = (right->start->y - left->hiPoint->y) * dx -
                (right->start->x - left->hiPoint->x) * dy;
    num_t det = right->DX * dy - right->DY * dx;
    num_t t = num / det;

    if (t <= right->lo) return 0;

    if (t < right->hi)
    {
      right->hi = t;
      right->hiPoint->exact = 0;
      right->hiPoint->x = right->start->x + t * right->DX;
      right->hiPoint->y = right->start->y + t * right->DY;
      changed |= CorrectForNewStart(upper);
    }
  }

  dx = test->x - right->loPoint->x;
  dy = test->y - right->loPoint->y;
  y  = dx * (left->loPoint->y - right->loPoint->y) -
       dy * (left->loPoint->x - right->loPoint->x);

  if (y < 0)
  {
    num_t num = (left->start->y - right->loPoint->y) * dx -
                (left->start->x - right->loPoint->x) * dy;
    num_t det = left->DX * dy - left->DY * dx;
    num_t t = num / det;

    if (t >= left->hi) return 0;

    if (t > left->lo)
    {
      left->lo = t;
      left->loPoint->exact = 0;
      left->loPoint->x = left->start->x + t * left->DX;
      left->loPoint->y = left->start->y + t * left->DY;
      changed |= CorrectForNewEnd(upper);
    }
  }

  return (changed && PolyLinesCross(upper, lower)) ? 0 : 1;
}

static int FindPolyLines(ctx_t *c, world_t *w)
{
  poly_t *upperPoly = &w->upperPoly;
  poly_t *lowerPoly = &w->lowerPoly;
  lineset_t *set = &w->solidSet;

  for (;;)
  {
    int done = 1;
    int stray = 0;
    int i;

    for (i = set->loIndex; i <= set->hiIndex; i++)
    {
      solid_t *line = set->lines[i];

      if (IGN(c, line)) continue;

      switch (FindSide(line, lowerPoly))
      {
        case 1:  // completely above the lower/right poly-line
          switch (FindSide(line, upperPoly))
          {
            case 1:  // between the two poly-lines
              stray = 1;
              break;

            case 0:  // intersects the upper/left poly-line
              if (stray) done = 0;

              AddToPolyLine(upperPoly, line);

              if (lowerPoly->noPoints > 2 && PolyLinesCross(upperPoly, lowerPoly))
                return 0;

              if (! AdjustEndPoints(w->src, w->tgt, upperPoly, lowerPoly))
                return 0;

              /* FALLTHROUGH */
            case -1:  // completely above the upper/left poly-line
              IGN(c, line) = 1;
              break;
          }
          break;

        case 0:  // intersects the lower/right poly-line
          if (stray) done = 0;

          AddToPolyLine(lowerPoly, line);

          if (PolyLinesCross(lowerPoly, upperPoly))
            return 0;

          if (! AdjustEndPoints(w->tgt, w->src, lowerPoly, upperPoly))
            return 0;

          /* FALLTHROUGH */
        case -1:  // completely below the lower/right poly-line
          IGN(c, line) = 1;
          break;
      }
    }

    if (done) break;

    TrimSetBounds(c, set);
  }

  return 1;
}

static void InitializeWorld(ctx_t *c, world_t *w, trans_t *src, trans_t *tgt)
{
  poly_t *lowerPoly, *upperPoly;

  w->src = src;
  w->tgt = tgt;

  w->solidSet.lines   = c->testLines;
  w->solidSet.loIndex = 0;
  w->solidSet.hiIndex = -1;

  c->p[0] = *src->start;
  c->p[1] = *src->end;
  c->p[2] = *tgt->start;
  c->p[3] = *tgt->end;

  src->loPoint = &c->p[0];  src->lo = 0;
  src->hiPoint = &c->p[1];  src->hi = 1;
  tgt->loPoint = &c->p[2];  tgt->lo = 0;
  tgt->hiPoint = &c->p[3];  tgt->hi = 1;

  lowerPoly = &w->lowerPoly;
  lowerPoly->point     = c->polyPoints;
  lowerPoly->noPoints  = 2;
  lowerPoly->lastPoint = -1;
  lowerPoly->point[0]  = src->hiPoint;
  lowerPoly->point[1]  = tgt->loPoint;

  upperPoly = &w->upperPoly;
  upperPoly->point     = &c->polyPoints[num_solid + 2];
  upperPoly->noPoints  = 2;
  upperPoly->lastPoint = -1;
  upperPoly->point[0]  = tgt->hiPoint;
  upperPoly->point[1]  = src->loPoint;
}

// true if there is an unobstructed line between src and tgt
static int CheckLOS(ctx_t *c, trans_t *src, trans_t *tgt, int exact)
{
  world_t w;
  sight_bounds_t bounds;
  int prepared = 0;

  // A cached blocker needs only the projection, not the polygon state.
  if (c->blk_count && src->end != tgt->start && src->start != tgt->end)
  {
    PrepareSight(c, src, tgt, &bounds, exact);
    prepared = 1;
    if (CachedBlocker(c, &bounds))
    {
      c->shadow_blocker = c->blk_ring[0];
      return 0;
    }
  }

  InitializeWorld(c, &w, src, tgt);
  MarkBlockMap(c, &w);

  if (FindInterveningLines(c, &w.solidSet))
  {
    const pt_t *common = NULL;
    int i;

    // if src & tgt touch, look for a quick way out: no lines through
    // the common point
    if (((common = src->end) == tgt->start) || ((common = src->start) == tgt->end))
    {
      int blocked = 0;

      for (i = w.solidSet.loIndex; i <= w.solidSet.hiIndex; i++)
      {
        solid_t *line = w.solidSet.lines[i];

        if (line->start == common || line->end == common)
        {
          blocked = 1;
          break;
        }
      }

      if (! blocked) return 1;
    }

    if (! prepared)
      PrepareSight(c, src, tgt, &bounds, exact);

    switch (TrimLines(c, src, tgt, &bounds, &w.solidSet))
    {
      case -1:  // a single line completely blocks the view
        c->shadow_blocker = c->blk_ring[0];
        return 0;

      case 0:   // no intervening lines left
        break;

      default:
        if (! FindPolyLines(c, &w)) return 0;
        break;
    }
  }

  return 1;
}

static int DivideRegion(ctx_t *c, trans_t *src, trans_t *tgt)
{
  num_t num = tgt->DX * (src->start->y - tgt->start->y) - tgt->DY * (src->start->x - tgt->start->x);
  num_t det = src->DX * tgt->DY - src->DY * tgt->DX;
  num_t t;
  pt_t cross = {0};
  trans_t newSrc;
  int vis;

  if (det == 0)
    return CheckLOS(c, src, tgt, exact_projection);

  t = num / det;

  if (t <= 0 || t >= 1)
    return CheckLOS(c, src, tgt, exact_projection);

  cross.x = src->start->x + t * src->DX;
  cross.y = src->start->y + t * src->DY;

  // too close to an end point to split
  if ((cross.x == src->start->x && cross.y == src->start->y) ||
      (cross.x == src->end->x   && cross.y == src->end->y))
    return CheckLOS(c, src, tgt, exact_projection);

  newSrc = *src;
  newSrc.end = &cross;

  vis = CheckLOS(c, &newSrc, tgt, 0);

  if (! vis)
  {
    newSrc.start = &cross;
    newSrc.end   = src->end;

    ReversePortalGeometry(tgt);

    vis = CheckLOS(c, &newSrc, tgt, 0);
  }

  return vis;
}


// ----- wall shadow cache --------------------------------------------------
//
// If a single solid line separates a source portal from the entire box
// of another sector's portals, every pair involving those portals must
// be blocked. Reuse the blockers already found by the ordinary solver;
// do not search for additional blockers or mark any sector pair hidden.
//
// The cache is private to a worker and lasts only for one source portal.
// This also works for nonconvex sectors and disconnected pieces: the box
// encloses ALL of their portals, making the proof more conservative.
static void ShadowExtend(shadow_box_t *b, const pt_t *p)
{
  double x = (double) p->x, y = (double) p->y;
  if (!b->valid)
  {
    b->lx = b->hx = x;
    b->ly = b->hy = y;
    b->valid = 1;
  }
  else
  {
    b->lx = MIN(b->lx, x); b->hx = MAX(b->hx, x);
    b->ly = MIN(b->ly, y); b->hy = MAX(b->hy, y);
  }
}

// The lower bound of dx*(y-oy)-dy*(x-ox) over the entire box.
static INLINE_G double ShadowMinCross(double dx, double dy, double ox, double oy,
                                      const shadow_box_t *b)
{
  return dx*((dx >= 0 ? b->ly : b->hy)-oy) -
         dy*((dy >= 0 ? b->hx : b->lx)-ox);
}

// Prove proper intersection with the finite wall, not its infinite line.
// First, all source and target points must be on opposite sides of it.
// Next, the two wall endpoints must be on opposite sides of ALL sight
// segments. Cross products are affine in each endpoint separately, so
// checking both source endpoints and the extremal box corners suffices.
// Strict inequalities deliberately leave endpoint touches to normal LOS.
// Use only the exact double lattice checked when classifying the lines.
static INLINE_G int WallShadowsPortalBox(const solid_t *w, const trans_t *t,
                                       const shadow_box_t *b)
{
  double ax = t->start->cached_x, ay = t->start->cached_y;
  double bx = t->end->cached_x,   by = t->end->cached_y;
  double dx = w->x2 - w->x1, dy = w->y2 - w->y1;
  double side = dx*(ay-w->y1) - dy*(ax-w->x1);
  double sign = side > 0 ? 1.0 : -1.0;

  if (!side || sign*(dx*(by-w->y1)-dy*(bx-w->x1)) <= 0 ||
      ShadowMinCross(-sign*dx, -sign*dy, w->x1, w->y1, b) <= 0)
    return 0;

  if (ShadowMinCross(-sign*(ax-w->x1), -sign*(ay-w->y1), w->x1, w->y1, b) <= 0 ||
      ShadowMinCross(-sign*(bx-w->x1), -sign*(by-w->y1), w->x1, w->y1, b) <= 0)
    return 0;

  return ShadowMinCross(sign*(ax-w->x2), sign*(ay-w->y2), w->x2, w->y2, b) > 0 &&
         ShadowMinCross(sign*(bx-w->x2), sign*(by-w->y2), w->x2, w->y2, b) > 0;
}

static void BuildShadowBoxes(void)
{
  int i;

  // Small maps rarely repay the cost. Leave unusual overlapping and
  // finer-coordinate geometry to the original solver. ENHANCED maps
  // use the same classified lines, including the existing No BSP filter.
  if (!exact_projection || num_trans < 128 || num_solid < 1) return;
  for (i = 0; i < num_linedefs; i++)
    if (LookupLinedef(i)->overlap) return;

  shadow_boxes = calloc((size_t) rej_sectors + 1, sizeof(shadow_box_t));
  if (!shadow_boxes) FatalError("Out of memory (reject shadow)");

  for (i = 0; i < num_trans; i++)
  {
    const trans_t *t = &transes[i];
    ShadowExtend(&shadow_boxes[t->left_sec], t->start);
    ShadowExtend(&shadow_boxes[t->left_sec], t->end);
    ShadowExtend(&shadow_boxes[t->right_sec], t->start);
    ShadowExtend(&shadow_boxes[t->right_sec], t->end);
  }

  for (i = 0; i < rej_sectors; i++)
    if (LookupSector(i)->warned_unclosed) shadow_boxes[i].valid = 0;
}

static INLINE_G void ShadowSource(ctx_t *c, int source)
{
  c->shadow_source = source;
  if (c->shadow_cache)
    memset(c->shadow_cache, 0, (size_t) rej_sectors * sizeof(int));
}

static INLINE_G void ShadowTry(ctx_t *c, int sec)
{
  int *entry = &c->shadow_cache[sec];
  int id = c->shadow_blocker;

  if (*entry == -1 || *entry == id+1 || !shadow_boxes[sec].valid)
    return;

  *entry = id+1;
  if (WallShadowsPortalBox(&solids[id], &transes[c->shadow_source], &shadow_boxes[sec]))
    *entry = -1;
}


// ----- line pair tests ----------------------------------------------------
//
// work_lines is a deduplicated permutation of the see-through lines.
// Worker reserves each source position once and only tests later positions.
// No unordered pair is revisited, so the former quadratic per-pair cache
// only consumed memory and atomic operations. Keep the sector cache, which
// does avoid repeated LOS tests.
static int DontBother(const trans_t *s, const trans_t *t)
{
  return (LOAD8(&TABLE(s->left_sec,  t->left_sec))  != VIS_UNKNOWN) &&
         (LOAD8(&TABLE(s->left_sec,  t->right_sec)) != VIS_UNKNOWN) &&
         (LOAD8(&TABLE(s->right_sec, t->left_sec))  != VIS_UNKNOWN) &&
         (LOAD8(&TABLE(s->right_sec, t->right_sec)) != VIS_UNKNOWN);
}

static int TestLinePair(ctx_t *c, int ia, int ib)
{
  const trans_t *srcLine = &transes[ia];
  const trans_t *tgtLine = &transes[ib];
  trans_t src, tgt;
  int vis, bisect = 0, adj;
  const trans_t *other;

  if (DontBother(srcLine, tgtLine))
    return 0;

  // Graph workers can pass the source portal in either argument.
  other = ia == c->shadow_source ? tgtLine : srcLine;
  if (c->shadow_cache && (c->shadow_cache[other->left_sec] == -1 ||
                          c->shadow_cache[other->right_sec] == -1))
    return 0;

  c->shadow_blocker = -1;
  src = *srcLine;
  tgt = *tgtLine;

  adj = AdjustLinePair(&src, &tgt, &bisect);

  if (adj < 0)
    vis = 1;        // the lines cross: they can see each other
  else if (adj == 0)
    vis = 0;
  else
    vis = bisect ? DivideRegion(c, &src, &tgt) : CheckLOS(c, &src, &tgt, exact_projection);

  if (!vis && c->shadow_cache && c->shadow_blocker >= 0)
  {
    ShadowTry(c, other->left_sec);
    ShadowTry(c, other->right_sec);
  }
  return vis;
}

static void MarkPairVisible(const trans_t *s, const trans_t *t)
{
  MarkVisibility(s->left_sec,  t->left_sec,  VIS_VISIBLE);
  MarkVisibility(s->left_sec,  t->right_sec, VIS_VISIBLE);
  MarkVisibility(s->right_sec, t->left_sec,  VIS_VISIBLE);
  MarkVisibility(s->right_sec, t->right_sec, VIS_VISIBLE);
}


// ----- per thread scratch -----------------------------------------------

static void ThreadInit(ctx_t *c)
{
  int i;

  memset(c, 0, sizeof(*c));

  if (shadow_boxes)
  {
    c->shadow_cache = calloc((size_t) rej_sectors + 1, sizeof(int));
    if (!c->shadow_cache) FatalError("Out of memory (reject shadow cache)");
  }
  c->bound_lo   = calloc(grid_rows, sizeof(int));
  c->bound_hi   = calloc(grid_rows, sizeof(int));
  c->checkLine  = calloc(num_solid + 1, sizeof(unsigned int));
  c->ignore     = calloc(num_solid + 1, 1);
  c->testLines  = calloc(num_solid + 2, sizeof(solid_t *));
  c->polyPoints = calloc(2 * (num_solid + 2), sizeof(pt_t *));

  if (! c->bound_lo || ! c->bound_hi || ! c->checkLine || ! c->ignore ||
      ! c->testLines || ! c->polyPoints)
    FatalError("Out of memory (reject)");

  for (i = 0; i < grid_rows; i++)
  {
    c->bound_lo[i] = grid_cols;
    c->bound_hi[i] = -1;
  }
}

static void ThreadFree(ctx_t *c)
{
  free(c->shadow_cache);
  free(c->bound_lo);
  free(c->bound_hi);
  free(c->checkLine);
  free(c->ignore);
  free(c->testLines);
  free(c->polyPoints);
}


// ----- worker threads -----------------------------------------------------

typedef struct { int first, end; } work_range_t;

static int *work_lines;           // source order
static int *work_targets;         // stable, component-grouped target order
static work_range_t *work_ranges; // NULL when all lines are in one component
static int work_count;
static int work_next;             // next index to hand out (atomic)

// Each worker takes the next source line and tests later lines from its
// connected component, in descending target order.
static void *Worker(void *arg)
{
  (void)arg;
  ctx_t ctx;

  ThreadInit(&ctx);

  for (;;)
  {
    int ii = __atomic_fetch_add(&work_next, 1, __ATOMIC_RELAXED);
    int a, jj, first, end;

    if (ii >= work_count) break;

    a = work_lines[ii];
    ShadowSource(&ctx, a);
    first = work_ranges ? work_ranges[ii].first : ii;
    end = work_ranges ? work_ranges[ii].end : work_count;

    for (jj = end - 1; jj > first; jj--)
    {
      int b = work_targets[jj];

      if (TestLinePair(&ctx, a, b))
        MarkPairVisible(&transes[a], &transes[b]);
    }


  }

  ThreadFree(&ctx);

  return NULL;
}


// ----- building the input lists -------------------------------------------

typedef struct { double x, y; int slot; } pt_sort_t;

static int ComparePts(const void *a, const void *b)
{
  const pt_sort_t *A = a, *B = b;

  if (A->x < B->x) return -1;
  if (A->x > B->x) return +1;
  if (A->y < B->y) return -1;
  if (A->y > B->y) return +1;
  return A->slot - B->slot;
}

typedef struct { int sec; int count; unsigned long long metric; } sec_info_t;

static void InitSectorOrder(sec_info_t *order, const int *counts)
{
  int i;
  for (i = 0; i < rej_sectors; i++)
  {
    order[i].sec = i;
    order[i].count = counts[i];
  }
}

static int CompareSectors(const void *a, const void *b)
{
  const sec_info_t *A = a, *B = b;

  if (A->count != B->count) return B->count - A->count;
  return A->sec - B->sec;
}

// Count the pairs of sectors that would be separated if a particular
// sector were removed from the graph (articulation metric).  This only
// changes the order of tests: it never declares any sector pair hidden.
// Use the same see-through lines as the existing algorithm, regardless of
// heights, tags or actions.  Iterative DFS also handles very deep maps.
typedef struct
{
  int index, low, size, edge, next;
  unsigned long long separated, pairs;
}
graph_node_t;

static void GraphMetrics(sec_info_t *order, int **sec_lines,
    const int *sec_lines_count, const int *comp)
{
  graph_node_t *g = calloc(rej_sectors + 1, sizeof(graph_node_t));
  int *stack = calloc(rej_sectors + 1, sizeof(int));
  int *sizes = calloc(rej_sectors + 1, sizeof(int));
  int i, tick = 0;
  if (! g || ! stack || ! sizes) FatalError("Out of memory (reject graph)");

  for (i = 0; i < rej_sectors; i++) sizes[comp[i]]++;

  for (i = 0; i < rej_sectors; i++)
  {
    int depth;
    if (g[i].index) continue;
    g[i].index = g[i].low = ++tick;
    g[i].size = 1;
    g[i].edge = -1;
    stack[0] = i;
    depth = 1;

    while (depth)
    {
      int v = stack[depth-1];
      graph_node_t *node = &g[v];

      if (node->next < sec_lines_count[v])
      {
        int edge = sec_lines[v][node->next++];
        int w = OtherPortalSector(&transes[edge], v);
        if (edge == node->edge) continue;

        if (! g[w].index)
        {
          g[w].index = g[w].low = ++tick;
          g[w].size = 1;
          g[w].edge = edge;
          stack[depth++] = w;
        }
        else if (g[w].index < node->low)
          node->low = g[w].index;
      }
      else
      {
        depth--;
        if (depth)
        {
          graph_node_t *parent = &g[stack[depth-1]];
          parent->size += node->size;
          if (node->low < parent->low) parent->low = node->low;
          if (node->low >= parent->index)
          {
            parent->pairs += parent->separated * node->size;
            parent->separated += node->size;
          }
        }
      }
    }
  }

  for (i = 0; i < rej_sectors; i++)
  {
    unsigned long long rest = sizes[comp[i]] - 1 - g[i].separated;
    order[i].metric = g[i].pairs + g[i].separated * rest;
  }

  free(sizes);
  free(stack);
  free(g);
}

static int CompareGraphSectors(const void *a, const void *b)
{
  const sec_info_t *A = a, *B = b;
  if (A->metric != B->metric) return A->metric > B->metric ? -1 : 1;
  return CompareSectors(a, b);
}

//
// Union-find over sectors joined by see-through lines.  Sectors in
// different components can never see each other.
//

// Group targets by the existing visibility components. Both endpoints of
// each see-through line belong to the same component. All four sector
// pairs across different components are already VIS_HIDDEN, so
// DontBother would always skip those line pairs anyway.
//
// Keep the source order and the relative target order unchanged. A
// contiguous target array also keeps the inner loop free of component
// tests or linked-list lookups. Do not restrict the solid-line grid:
// walls from any component can still obstruct a geometric sight test.
static void PrepareWorkTargets(const int *comp, int *line_map, int count)
{
  int i, c, first_comp;
  int *ends, *next, *targets;

  work_targets = line_map;
  work_ranges = NULL;

  if (count < 2) return;

  first_comp = comp[transes[line_map[0]].left_sec];
  for (i = 1; i < count; i++)
    if (comp[transes[line_map[i]].left_sec] != first_comp)
      break;

  if (i == count) return;  // single component: use the original scan

  ends = calloc(rej_sectors + 1, sizeof(int));
  next = calloc(rej_sectors + 1, sizeof(int));
  targets = calloc(count, sizeof(int));
  work_ranges = calloc(count, sizeof(work_range_t));
  if (! ends || ! next || ! targets || ! work_ranges)
    FatalError("Out of memory (reject components)");

  for (i = 0; i < count; i++)
    ends[comp[transes[line_map[i]].left_sec]]++;

  // Convert counts into contiguous ranges.
  for (c = 0; c < rej_sectors; c++)
  {
    next[c] = c ? ends[c-1] : 0;
    ends[c] += next[c];
  }

  // Stable scatter: each source's grouped position excludes all earlier
  // targets from the same component, just as the original loop did.
  for (i = 0; i < count; i++)
  {
    int line = line_map[i];
    c = comp[transes[line].left_sec];
    work_ranges[i].first = next[c];
    work_ranges[i].end = ends[c];
    targets[next[c]++] = line;
  }

  work_targets = targets;
  free(next);
  free(ends);
}

static int MakeLineOrder(const sec_info_t *order, int **sec_lines,
    const int *sec_lines_count, unsigned char *in_map, int *line_map)
{
  int i, j, count = 0;
  memset(in_map, 0, num_trans + 1);
  for (i = 0; i < rej_sectors; i++)
  {
    int sec = order[i].sec;
    for (j = 0; j < sec_lines_count[sec]; j++)
    {
      int ln = sec_lines[sec][j];
      if (! in_map[ln])
      {
        in_map[ln] = 1;
        line_map[count++] = ln;
      }
    }
  }
  return count;
}

// Experimental articulation pass. All portal pairs involving each chosen
// chokepoint are tested in the original orientation before any graph
// inference. Completed portal lines can be removed from the main work
// list; their pairs have already been tested or proven by the cache.
//
// Only native maps are eligible for the inference experiment. Tagged
// sectors, explicit blind sectors and known unclosed sectors are not
// inferred hidden by graph topology. The geometric tests still treat
// every two-sided opening as potentially open.
#define MAX_GRAPH_KEYS 32

static int AllowGraphInference(int sec)
{
  sector_t *s = LookupSector(sec);
  return s->tag == 0 && s->special != SECTORSPECIAL_BLIND &&
      !s->warned_unclosed && !EnhancedBlind(sec);
}

// Graph-wide pretest: each selected portal is a separate work item.
// If both portals belong to the prepass, test their pair only once.
// The old source/target orientation is retained exactly.
typedef struct
{
  const int *line_map, *rank, *comp, *sources;
  const unsigned char *done;
  int count, source_count, next;
}
graph_work_t;

static void *GraphWorker(void *arg)
{
  graph_work_t *w = arg;
  ctx_t ctx;
  ThreadInit(&ctx);

  for (;;)
  {
    int i = __atomic_fetch_add(&w->next, 1, __ATOMIC_RELAXED);
    int a, j;
    if (i >= w->source_count) break;
    a = w->sources[i];
    ShadowSource(&ctx, a);
    for (j = w->count - 1; j >= 0; j--)
    {
      int b = w->line_map[j];
      if (a == b || (w->done[b] && w->rank[b] < w->rank[a]) ||
          w->comp[transes[b].left_sec] != w->comp[transes[a].left_sec])
        continue;
      if (w->rank[a] < w->rank[b] ? TestLinePair(&ctx, a, b) :
                                     TestLinePair(&ctx, b, a))
        MarkPairVisible(&transes[a], &transes[b]);
    }
  }
  ThreadFree(&ctx);
  return NULL;
}

// Only use inferred occlusion for native maps without detected overlaps.
// Also avoid a prepass when most portal pairs cannot benefit because of
// tagged sectors. These are cost/safety checks, not gameplay changes.
static int GraphPrepassAllowed(void)
{
  int i, eligible = 0;
  if (num_trans < 1024 || FindLevelLump("ENHANCED")) return 0;
  for (i = 0; i < num_linedefs; i++)
    if (LookupLinedef(i)->overlap) return 0;
  for (i = 0; i < num_trans; i++)
    if (AllowGraphInference(transes[i].left_sec) &&
        AllowGraphInference(transes[i].right_sec)) eligible++;
  return eligible >= num_trans / 2;
}

static void PreTestChokepoints(const sec_info_t *order, int *line_map,
    int *count, int **sec_lines, const int *sec_lines_count, const int *comp)
{
  int selected[MAX_GRAPH_KEYS], selected_count = 0;
  int i, j, k, n, sec, source_count = 0;
  unsigned char *done, *eligible;
  int *branch, *queue, *rank, *sources;
  graph_work_t work;

  // Never infer graph occlusion on Enhanced maps with custom topology.
  for (i = 0; i < rej_sectors && selected_count < MAX_GRAPH_KEYS; i++)
  {
    if (order[i].metric < 256) break;
    if (! AllowGraphInference(order[i].sec)) continue;
    selected[selected_count++] = order[i].sec;
  }
  if (! selected_count) return;

  done = calloc(num_trans + 1, 1);
  eligible = calloc(rej_sectors + 1, 1);
  rank = calloc(num_trans + 1, sizeof(int));
  sources = calloc(num_trans + 1, sizeof(int));
  branch = calloc(rej_sectors + 1, sizeof(int));
  queue = calloc(rej_sectors + 1, sizeof(int));
  if (! done || ! eligible || ! rank || ! sources || ! branch || ! queue)
    FatalError("Out of memory (reject graph)");
  for (i = 0; i < rej_sectors; i++) eligible[i] = AllowGraphInference(i);
  for (i = 0; i < *count; i++) rank[line_map[i]] = i;
  // Deduplicate all selected portal lines before distributing them.
  // Resolve all key rows before inferring any hidden sector pairs;
  // this avoids basing a new inference on another inferred hidden bit.
  for (i = 0; i < selected_count; i++)
  {
    sec = selected[i];
    for (j = 0; j < sec_lines_count[sec]; j++)
      done[sec_lines[sec][j]] = 1;
  }
  for (i = 0; i < *count; i++)
    if (done[line_map[i]]) sources[source_count++] = line_map[i];

  work.line_map = line_map;
  work.rank = rank;
  work.comp = comp;
  work.sources = sources;
  work.done = done;
  work.count = *count;
  work.source_count = source_count;
  work.next = 0;
  RunWorkers(GraphWorker, &work, work.source_count);

  for (i = 0; i < selected_count; i++)
    for (j = 0; j < rej_sectors; j++)
      MarkVisibility(selected[i], j, VIS_HIDDEN);

  // Identify branches after removing each articulation sector.
  // This is an experimental graph inference: only consider tagged-free
  // endpoints and a tagged-free key, and never overwrite known visible.
  for (i = 0; i < selected_count; i++)
  {
    int groups = 0;
    sec = selected[i];
    memset(branch, 0, (size_t) rej_sectors * sizeof(int));
    branch[sec] = -1;
    for (j = 0; j < sec_lines_count[sec]; j++)
    {
      const trans_t *t = &transes[sec_lines[sec][j]];
      int v = OtherPortalSector(t, sec);
      int head = 0, tail = 0;
      if (branch[v]) continue;
      branch[v] = ++groups;
      queue[tail++] = v;
      while (head < tail)
      {
        int x = queue[head++];
        for (k = 0; k < sec_lines_count[x]; k++)
        {
          const trans_t *edge = &transes[sec_lines[x][k]];
          int y = OtherPortalSector(edge, x);
          if (branch[y]) continue;
          branch[y] = groups;
          queue[tail++] = y;
        }
      }
    }
    if (groups < 2) continue;
    for (j = 0; j < rej_sectors; j++)
    {
      if (branch[j] <= 0 || TABLE(sec,j) != VIS_HIDDEN || ! eligible[j])
        continue;
      for (k = 0; k < rej_sectors; k++)
        if (branch[k] > 0 && branch[k] != branch[j] &&
            eligible[k] && TABLE(j,k) == VIS_UNKNOWN)
          TABLE(j,k) = VIS_HIDDEN;
    }
  }

  // All key rows were completed before inferring any hidden bits. During
  // inference only write the contiguous row, then restore symmetry once.
  // No worker can be reading the table at this point.
  for (j = 0; j < rej_sectors; j++)
    for (k = 0; k < j; k++)
    {
      if (TABLE(j,k) == VIS_HIDDEN && TABLE(k,j) == VIS_UNKNOWN)
        TABLE(k,j) = VIS_HIDDEN;
      else if (TABLE(k,j) == VIS_HIDDEN && TABLE(j,k) == VIS_UNKNOWN)
        TABLE(j,k) = VIS_HIDDEN;
    }

  PrintVerbose("Reject: graph pretested %d chokepoints (%d portal lines)\n",
      selected_count, source_count);

  // The remaining work is a subset of the original schedule.
  n = 0;
  for (i = 0; i < *count; i++)
    if (! done[line_map[i]]) line_map[n++] = line_map[i];
  *count = n;

  free(queue);
  free(branch);
  free(sources);
  free(rank);
  free(eligible);
  free(done);
}

// the work: fills 'rej_table' (rej_sectors x rej_sectors)
static void BuildTable(void)
{
  int i, j;
  int nlines = num_linedefs;

  pt_t *pts = NULL;
  int num_pts = 0;
  const pt_t **end_pt;          // two per linedef
  pt_sort_t *sorted;

  int *parent, *comp;
  sec_info_t *order;
  int *sec_lines_count;
  int *line_map = NULL;
  int line_map_size = 0;
  unsigned char *in_map;
  int **sec_lines;
  int *sec_fill;

  // ---- unique end points (shared vertices must compare by pointer)

  end_pt = calloc(2 * (size_t) nlines + 2, sizeof(pt_t *));
  sorted = calloc(2 * (size_t) nlines + 2, sizeof(pt_sort_t));
  pts    = calloc(2 * (size_t) nlines + 2, sizeof(pt_t));

  if (! end_pt || ! sorted || ! pts) FatalError("Out of memory (reject)");

  for (i = 0; i < nlines; i++)
  {
    linedef_t *L = LookupLinedef(i);

    sorted[2*i  ].x = L->start->x; sorted[2*i  ].y = L->start->y; sorted[2*i  ].slot = 2*i;
    sorted[2*i+1].x = L->end->x;   sorted[2*i+1].y = L->end->y;   sorted[2*i+1].slot = 2*i+1;
  }

  qsort(sorted, 2 * (size_t) nlines, sizeof(pt_sort_t), ComparePts);

  exact_projection = FLT_RADIX == 2 && DBL_MANT_DIG >= 48 &&
      sizeof(num_t) >= sizeof(double);
  for (i = 0; i < 2 * nlines; i++)
  {
    if (i == 0 || sorted[i].x != sorted[i-1].x || sorted[i].y != sorted[i-1].y)
    {
      // Only accept bounded, exactly representable lattice coordinates.
      // Checking before the integer conversion avoids overflow on malformed input.
      double x = sorted[i].x, y = sorted[i].y;
      if (exact_projection &&
          (!(x >= -32768 && x <= 32768 && y >= -32768 && y <= 32768) ||
           x * 128 != (int)(x * 128) || y * 128 != (int)(y * 128)))
        exact_projection = 0;
      pts[num_pts].x = (num_t) sorted[i].x;
      pts[num_pts].y = (num_t) sorted[i].y;
      pts[num_pts].cached_x = x;
      pts[num_pts].cached_y = y;
      pts[num_pts].exact = exact_projection;
      num_pts++;
    }
    end_pt[sorted[i].slot] = &pts[num_pts - 1];
  }

  free(sorted);

  // ---- classify lines

  solids = calloc(nlines + 1, sizeof(solid_t));
  transes = calloc(nlines + 1, sizeof(trans_t));
  if (! solids || ! transes) FatalError("Out of memory (reject)");

  num_solid = 0;
  num_trans = 0;

  for (i = 0; i < nlines; i++)
  {
    linedef_t *L = LookupLinedef(i);
    const pt_t *s = end_pt[2*i];
    const pt_t *e = end_pt[2*i+1];

    if (EnhancedNoBsp(L->source_index)) continue; // not a BSP sight boundary
    if (s == e) continue;         // zero length

    // like the engine, a line lets sight through when it has a back
    // sidedef, whatever its flags say.
    if (L->right && L->left && L->right->sector && L->left->sector)
    {
      trans_t *T;

      if (L->right->sector == L->left->sector) continue;   // same sector

      T = &transes[num_trans++];
      T->start = s;
      T->end   = e;
      T->right_sec = L->right->sector->index;
      T->left_sec  = L->left->sector->index;
      T->DX = e->x - s->x;
      T->DY = e->y - s->y;
    }
    else if (L->right || L->left)
    {
      solid_t *S = &solids[num_solid];

      S->id = num_solid++;
      S->start = s;
      S->end   = e;
      S->x1 = (double)s->x; S->y1 = (double)s->y;
      S->x2 = (double)e->x; S->y2 = (double)e->y;
      S->loX = (double)((s->x < e->x) ? s->x : e->x);
      S->hiX = (double)((s->x > e->x) ? s->x : e->x);
      S->loY = (double)((s->y < e->y) ? s->y : e->y);
      S->hiY = (double)((s->y > e->y) ? s->y : e->y);
    }
  }

  // ---- table with the easy cases

  rej_table = calloc((size_t) rej_sectors * rej_sectors + 8, 1);
  if (! rej_table) FatalError("Out of memory (reject table)");

  for (i = 0; i < rej_sectors; i++)
    TABLE(i, i) = VIS_VISIBLE;

  parent = calloc(rej_sectors + 1, sizeof(int));

  sec_lines_count = calloc(rej_sectors + 1, sizeof(int));
  sec_fill        = calloc(rej_sectors + 1, sizeof(int));
  sec_lines       = calloc(rej_sectors + 1, sizeof(int *));
  if (! parent || ! sec_lines_count || ! sec_fill || ! sec_lines)
    FatalError("Out of memory (reject)");

  for (i = 0; i < rej_sectors; i++) parent[i] = i;

  for (i = 0; i < num_trans; i++)
  {
    UtilConnectComponentsToSecond(parent, transes[i].left_sec, transes[i].right_sec);

    sec_lines_count[transes[i].left_sec]++;
    sec_lines_count[transes[i].right_sec]++;
  }

  // different components can never see each other
  comp = calloc(rej_sectors + 1, sizeof(int));
  if (! comp) FatalError("Out of memory (reject)");

  for (i = 0; i < rej_sectors; i++) comp[i] = UtilComponentRoot(parent, i);

  for (i = 0; i < rej_sectors; i++)
    for (j = 0; j < i; j++)
      if (comp[i] != comp[j])
      {
        TABLE(i, j) = VIS_HIDDEN;
        TABLE(j, i) = VIS_HIDDEN;
      }

  // sectors without see-through lines are hidden from everything else
  for (i = 0; i < rej_sectors; i++)
    if (sec_lines_count[i] == 0)
      for (j = 0; j < rej_sectors; j++)
        MarkVisibility(i, j, VIS_HIDDEN);

  // each sector can see its immediate neighbours
  for (i = 0; i < num_trans; i++)
    MarkVisibility(transes[i].left_sec, transes[i].right_sec, VIS_VISIBLE);

  PrintVerbose("Reject: %d see-through lines, %d solid lines, %d sectors\n",
      num_trans, num_solid, rej_sectors);

  if (num_trans > 1 && num_solid >= 0)
  {
    // ---- lines per sector, then order the lines
    //      (sectors with most lines first; only a speed hint)

    for (i = 0; i < rej_sectors; i++)
    {
      sec_lines[i] = calloc(sec_lines_count[i] + 1, sizeof(int));
      if (! sec_lines[i]) FatalError("Out of memory (reject)");
    }

    for (i = 0; i < num_trans; i++)
    {
      sec_lines[transes[i].left_sec ][sec_fill[transes[i].left_sec ]++] = i;
      sec_lines[transes[i].right_sec][sec_fill[transes[i].right_sec]++] = i;
    }

    order = calloc(rej_sectors + 1, sizeof(sec_info_t));
    in_map = calloc(num_trans + 1, 1);
    line_map = calloc(num_trans + 1, sizeof(int));
    if (! order || ! in_map || ! line_map) FatalError("Out of memory (reject)");

    InitSectorOrder(order, sec_lines_count);

    qsort(order, rej_sectors, sizeof(sec_info_t), CompareSectors);
    line_map_size = MakeLineOrder(order, sec_lines, sec_lines_count, in_map, line_map);

    if (GraphPrepassAllowed())
    {
      // GraphMetrics indexes by original sector ID.
      InitSectorOrder(order, sec_lines_count);
      GraphMetrics(order, sec_lines, sec_lines_count, comp);
      qsort(order, rej_sectors, sizeof(sec_info_t), CompareGraphSectors);
    }
    free(in_map);

    // ---- solid line grid

    BuildGrid(pts, num_pts);
    BuildShadowBoxes();
    PreTestChokepoints(order, line_map, &line_map_size, sec_lines, sec_lines_count, comp);
    free(order);

    // ---- the hard part: test only pairs within the same component
    PrepareWorkTargets(comp, line_map, line_map_size);

    {
      work_next = 0;
      work_count = line_map_size;
      work_lines = line_map;
      RunWorkers(Worker, NULL, line_map_size);
    }

    if (work_targets != line_map) free(work_targets);
    free(work_ranges);
    work_targets = NULL;
    work_ranges = NULL;
    work_lines = NULL;
    free(line_map);

    free(shadow_boxes);
    shadow_boxes = NULL;
    free(cell_start);
    free(cell_items);
    cell_start = cell_items = NULL;
  }

  for (i = 0; i < rej_sectors; i++) free(sec_lines[i]);

  free(comp);
  free(parent);
  free(sec_lines_count);
  free(sec_fill);
  free(sec_lines);
  free(end_pt);
  free(pts);
  free(solids);
  free(transes);
  solids = NULL;
  transes = NULL;
}


//
// RebuildReject
//
// Builds a reject table from real line of sight between sectors, see
// the notes at the top of this file.
//
static void RebuildReject(size_t reject_size)
{
  unsigned char *matrix;
  int view, target;


  rej_sectors = num_sectors;

  matrix = calloc(reject_size + 1, 1);
  if (! matrix) FatalError("Out of memory (reject lump)");

  BuildTable();

  // special 999 sectors are hidden from everything, and see nothing
  for (view = 0; view < rej_sectors; view++)
  {
    sector_t *vs = LookupSector(view);

    if (vs->special != SECTORSPECIAL_BLIND && !EnhancedBlind(view)) continue;

    for (target = 0; target < rej_sectors; target++)
    {
      if (target == view) continue;

      TABLE(view, target)  = VIS_HIDDEN;
      TABLE(target, view)  = VIS_HIDDEN;
    }
  }

  // pairs that are not known to be visible are hidden
  for (view = 0; view < rej_sectors; view++)
  for (target = 0; target < rej_sectors; target++)
  {
    if (view == target) continue;
    if (TABLE(view, target) == VIS_VISIBLE) continue;

    D64SetRejectBit(matrix, D64RejectBitIndex(rej_sectors, view, target));
  }

  AdoptLevelLump("REJECT", matrix, reject_size);

  PrintVerbose("Added line-of-sight reject lump\n");

  free(rej_table);
  rej_table = NULL;
}


// Preserve a correctly sized source matrix when requested, except for
// explicit ENHANCED blind-sector exclusions. Do not keep a missing or
// wrong-sized table: its bit indices would not match the current sectors.
void PutReject(void)
{
  size_t reject_size = D64RejectBytes(num_sectors);

  if (cur_info->no_reject)
  {
    lump_t *lump = FindLevelLump("REJECT");

    if (!lump)
      PrintMsg("REJECT: -noreject requested, but the lump is missing; rebuilding.\n");
    else if ((size_t)lump->length != reject_size)
      PrintMsg("REJECT: -noreject requested, but the lump is %d bytes "
               "(expected %lu for %d sectors); rebuilding.\n",
               lump->length, (unsigned long)reject_size, num_sectors);
    else if (reject_size && !lump->data)
      PrintMsg("REJECT: -noreject requested, but the lump has no data; rebuilding.\n");
    else
    {
      unsigned char *matrix = lump->data;
      int a, b;

      // As before, ENHANCED blind sectors take precedence over preservation.
      // Leave all other bits (including unused padding bits) untouched.
      for (a = 0; a < num_sectors; a++) if (EnhancedBlind(a))
        for (b = 0; b < num_sectors; b++) if (a != b)
          D64SetRejectPair(matrix, num_sectors, a, b);

      return;
    }
  }

  RebuildReject(reject_size);
}
