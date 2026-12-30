//------------------------------------------------------------------------
// BLOCKMAP : Generate the blockmap
//------------------------------------------------------------------------
//
//  GL-Friendly Node Builder (C) 2000-2007 Andrew Apted
//
//  Based on 'BSP 2.3' by Colin Reed, Lee Killough and others.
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

#include "system.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <assert.h>

#include "blockmap.h"
#include "level.h"
#include "false_surface.h"
#include "node.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"


#define DEBUG_BLOCKMAP  0

#ifndef DIAGONAL_DIRECT_CELLS
#define DIAGONAL_DIRECT_CELLS 9
#endif


static int block_x, block_y;
static int block_w, block_h;
static int block_count;

static bbox_t block_map_bbox;
static int block_mid_x = 0;
static int block_mid_y = 0;

static uint16_g ** block_lines;

static uint16_g *block_ptrs;
static uint16_g *block_dups;

static int block_compression;
static int block_overflowed;

#define DUMMY_DUP  0xFFFF  // internal duplicate-list sentinel
#define BLOCK_CELL_LAST    (D64_BLOCK_SIZE - 1)
#define BLOCK_ORIGIN_MASK  (8 - 1)  // usual origin aligned to eight units
#ifndef BLOCK_SIGNED_MAX
#define BLOCK_SIGNED_MAX  32767
#endif
#define BLOCK_WORD_MAX    65535


//
// GetBlockmapBounds
//
void GetBlockmapBounds(int *x, int *y, int *w, int *h)
{
  *x = block_x; *y = block_y;
  *w = block_w; *h = block_h;
}

//
// CheckLinedefInsideBox
//
int CheckLinedefInsideBox(int xmin, int ymin, int xmax, int ymax,
    int x1, int y1, int x2, int y2)
{
  int count = 2;
  int tmp;

  for (;;)
  {
    if (y1 > ymax)
    {
      if (y2 > ymax)
        return FALSE;
        
      x1 = x1 + (int) ((x2-x1) * (double)(ymax-y1) / (double)(y2-y1));
      y1 = ymax;
      
      count = 2;
      continue;
    }

    if (y1 < ymin)
    {
      if (y2 < ymin)
        return FALSE;
      
      x1 = x1 + (int) ((x2-x1) * (double)(ymin-y1) / (double)(y2-y1));
      y1 = ymin;
      
      count = 2;
      continue;
    }

    if (x1 > xmax)
    {
      if (x2 > xmax)
        return FALSE;
        
      y1 = y1 + (int) ((y2-y1) * (double)(xmax-x1) / (double)(x2-x1));
      x1 = xmax;

      count = 2;
      continue;
    }

    if (x1 < xmin)
    {
      if (x2 < xmin)
        return FALSE;
        
      y1 = y1 + (int) ((y2-y1) * (double)(xmin-x1) / (double)(x2-x1));
      x1 = xmin;

      count = 2;
      continue;
    }

    count--;

    if (count == 0)
      break;

    /* swap end points */
    tmp=x1;  x1=x2;  x2=tmp;
    tmp=y1;  y1=y2;  y2=tmp;
  }

  /* linedef touches block */
  return TRUE;
}


/* ----- create blockmap ------------------------------------ */

#define BK_NUM    0
#define BK_MAX    1
#define BK_XOR    2
#define BK_FIRST  3

#define BK_QUANTUM  32

static void BlockAdd(int blk_num, int line_index)
{
  uint16_g *cur = block_lines[blk_num];

# if DEBUG_BLOCKMAP
  PrintDebug("Block %d has line %d\n", blk_num, line_index);
# endif

  if (blk_num < 0 || blk_num >= block_count)
    InternalError("BlockAdd: bad block number %d", blk_num);
    
  if (! cur)
  {
    // create empty block
    block_lines[blk_num] = cur = UtilCalloc(BK_QUANTUM * 
        sizeof(uint16_g));
    cur[BK_NUM] = 0;
    cur[BK_MAX] = BK_QUANTUM;
    cur[BK_XOR] = 0x1234;
  }

  if (BK_FIRST + cur[BK_NUM] == cur[BK_MAX])
  {
    // no more room, so allocate some more...
    cur[BK_MAX] += BK_QUANTUM;

    block_lines[blk_num] = cur = UtilRealloc(cur, cur[BK_MAX] * 
        sizeof(uint16_g));
  }

  // compute new checksum
  cur[BK_XOR] = ((cur[BK_XOR] << 4) | (cur[BK_XOR] >> 12)) ^ line_index;

  cur[BK_FIRST + cur[BK_NUM]] = UINT16(line_index);
  cur[BK_NUM]++;
}


/* ----- compress-edges step safety ------------------------------ */

// Doom 64 takes a mover's floor height from the sector holding its centre
// point, and only lines found through the blockmap can raise it earlier (when
// the 32 unit wide collision box touches them).  With compress edges, the lines
// between sectors with a small floor difference are dropped from the blockmap,
// so a small "step" sector sitting between two floors that differ by more than
// 24 units can only be climbed if the player's centre lands inside it.  If the
// step is too small the player jumps right over it and is stopped by the 32
// unit rise, or the box cannot fit between the neighbouring walls.  The lines
// of such sectors are kept in the blockmap, so they behave as normal.
//
// A region (a connected outline of one sector) is "too small" when:
//   - its longest dimension is below the player's diameter plus clearance, or
//   - its thinnest width is below one unit and a half (a hair thin sliver), or
//   - the thinness estimate 4*area/perimeter is below that same width
//
// These were calibrated with a set of test maps (stairs of 16 unit risers)
// which were verified in the game.
#define STEP_MIN_LENGTH     48.0   // player diameter (32) + clearance (16)
#define STEP_MIN_WIDTH      1.5
#define STEP_MAX_CLIMB      24     // largest rise the player climbs

static char *block_keep = NULL;   // per linedef: keep out of removal

typedef struct { double x, y; } step_pt_t;

static int StepPtCompare(const void *a, const void *b)
{
  const step_pt_t *p = (const step_pt_t *) a;
  const step_pt_t *q = (const step_pt_t *) b;

  if (p->x < q->x) return -1;
  if (p->x > q->x) return +1;
  if (p->y < q->y) return -1;
  if (p->y > q->y) return +1;
  return 0;
}

static double StepCross(const step_pt_t *o, const step_pt_t *a,
    const step_pt_t *b)
{
  return (a->x - o->x) * (b->y - o->y) - (a->y - o->y) * (b->x - o->x);
}

// Convex hull (monotone chain).  Returns number of hull points, stored in
// 'hull' (needs room for 2*n).  'pts' is sorted in place.
static int StepHull(step_pt_t *pts, int n, step_pt_t *hull)
{
  int i, k = 0, t;

  qsort(pts, n, sizeof(step_pt_t), StepPtCompare);

  for (i=0; i < n; i++)
  {
    while (k >= 2 && StepCross(&hull[k-2], &hull[k-1], &pts[i]) <= 0) k--;
    hull[k++] = pts[i];
  }

  for (i=n-2, t=k+1; i >= 0; i--)
  {
    while (k >= t && StepCross(&hull[k-2], &hull[k-1], &pts[i]) <= 0) k--;
    hull[k++] = pts[i];
  }

  return (k > 1) ? k-1 : k;
}

// Is the outline too small to be climbed reliably ?  (pts are the outline's
// vertices, area and perimeter come from its lines)
static int StepRegionTooSmall(step_pt_t *pts, int n, double area,
    double perim)
{
  step_pt_t *hull;
  int h, i, j;
  double length = 0, width = 1e30;

  if (n < 3)
    return TRUE;

  hull = UtilCalloc(2 * n * sizeof(step_pt_t));
  h = StepHull(pts, n, hull);

  if (h < 3)
  {
    UtilFree(hull);
    return TRUE;
  }

  // longest dimension: largest distance between two hull points
  for (i=0; i < h; i++)
  for (j=i+1; j < h; j++)
  {
    double d = UtilComputeDist(hull[j].x - hull[i].x, hull[j].y - hull[i].y);
    if (d > length) length = d;
  }

  // thinnest width: minimum over the hull edges of the farthest distance
  // of any hull point from that edge
  for (i=0; i < h; i++)
  {
    step_pt_t *a = &hull[i];
    step_pt_t *b = &hull[(i+1) % h];
    double elen = UtilComputeDist(b->x - a->x, b->y - a->y);
    double far_d = 0;

    if (elen <= 0) continue;

    for (j=0; j < h; j++)
    {
      double d = fabs(StepCross(a, b, &hull[j])) / elen;
      if (d > far_d) far_d = d;
    }

    if (far_d < width) width = far_d;
  }

  UtilFree(hull);

  if (length < STEP_MIN_LENGTH - 0.001) return TRUE;
  if (width  < STEP_MIN_WIDTH) return TRUE;

  // the outline may be far thinner than its hull (e.g. a bent strip)
  if (perim > 0 && 4.0 * area / perim < STEP_MIN_WIDTH) return TRUE;

  return FALSE;
}

// work out which linedefs must stay in the blockmap (block_keep)
static void PrepareStepSafety(void)
{
  int i, s;
  int *parent;       // union find over vertices
  int *line_count;   // lines per sector
  int **sec_lines;   // [sector] -> line indices (side entries, 2 per line)

  block_keep = UtilCalloc((num_linedefs + 1) * sizeof(char));

  if (num_linedefs == 0 || num_sectors == 0)
    return;

  parent     = UtilCalloc((num_vertices + 1) * sizeof(int));
  line_count = UtilCalloc((num_sectors + 1) * sizeof(int));
  sec_lines  = UtilCalloc((num_sectors + 1) * sizeof(int *));

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);

    if (L->zero_len) continue;
    if (L->right && L->right->sector) line_count[L->right->sector->index]++;
    if (L->left  && L->left->sector)  line_count[L->left->sector->index]++;
  }

  for (s=0; s < num_sectors; s++)
    if (line_count[s] > 0)
      sec_lines[s] = UtilCalloc(line_count[s] * sizeof(int));

  for (s=0; s < num_sectors; s++)
    line_count[s] = 0;

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);

    if (L->zero_len) continue;

    // encode as line*2 + side
    if (L->right && L->right->sector)
    {
      int sn = L->right->sector->index;
      sec_lines[sn][line_count[sn]++] = i*2;
    }
    if (L->left && L->left->sector)
    {
      int sn = L->left->sector->index;
      sec_lines[sn][line_count[sn]++] = i*2 + 1;
    }
  }

  for (s=0; s < num_sectors; s++)
  {
    int n = line_count[s];
    int j;
    int *comp;
    sector_t *sec = LookupSector(s);

    if (n == 0) continue;

    comp = UtilCalloc(n * sizeof(int));

    for (i=0; i < num_vertices; i++) parent[i] = i;

    // join the end points of this sector's lines
    for (j=0; j < n; j++)
    {
      linedef_t *L = LookupLinedef(sec_lines[s][j] >> 1);
      int a = L->start->index, b = L->end->index;

      if (a < 0 || a >= num_vertices || b < 0 || b >= num_vertices)
        continue;

      parent[UtilComponentRoot(parent, a)] = UtilComponentRoot(parent, b);
    }

    for (j=0; j < n; j++)
    {
      linedef_t *L = LookupLinedef(sec_lines[s][j] >> 1);
      int a = L->start->index;

      comp[j] = (a >= 0 && a < num_vertices) ? UtilComponentRoot(parent, a) : -1;
    }

    // evaluate each outline (connected group of lines)
    for (j=0; j < n; j++)
    {
      int root = comp[j];
      int k, m, np = 0;
      double area2 = 0, perim = 0;
      int fmin, fmax;
      step_pt_t *pts;

      if (root < 0) continue;

      // only handle each outline once (at its first line)
      for (k=0; k < j; k++)
        if (comp[k] == root) break;
      if (k < j) continue;

      for (k=0, m=0; k < n; k++)
        if (comp[k] == root) m++;

      pts = UtilCalloc(2 * m * sizeof(step_pt_t));

      fmin = fmax = sec->floor_h;

      for (k=j; k < n; k++)
      {
        int ent, side;
        linedef_t *L;
        double x1, y1, x2, y2;
        sector_t *other;

        if (comp[k] != root) continue;

        ent  = sec_lines[s][k];
        side = ent & 1;
        L    = LookupLinedef(ent >> 1);

        x1 = L->start->x;  y1 = L->start->y;
        x2 = L->end->x;    y2 = L->end->y;

        if (side) { double t; t=x1; x1=x2; x2=t; t=y1; y1=y2; y2=t; }

        // sector on the right of each edge: outer outlines run clockwise
        area2 += x1 * y2 - x2 * y1;
        perim += UtilComputeDist(x2 - x1, y2 - y1);

        pts[np].x = x1; pts[np].y = y1; np++;
        pts[np].x = x2; pts[np].y = y2; np++;

        other = side ? (L->right ? L->right->sector : NULL)
                     : (L->left  ? L->left->sector  : NULL);

        if (other && other != sec)
        {
          if (other->floor_h < fmin) fmin = other->floor_h;
          if (other->floor_h > fmax) fmax = other->floor_h;
        }
      }

      // holes run the other way round: they are no stepping surface
      if (area2 < 0 && (fmax - fmin) > STEP_MAX_CLIMB &&
          StepRegionTooSmall(pts, np, -area2 / 2.0, perim))
      {
        for (k=j; k < n; k++)
          if (comp[k] == root)
            block_keep[sec_lines[s][k] >> 1] = 1;
      }

      UtilFree(pts);
    }

    UtilFree(comp);
  }

  for (s=0; s < num_sectors; s++)
    if (sec_lines[s]) UtilFree(sec_lines[s]);

  UtilFree(sec_lines);
  UtilFree(line_count);
  UtilFree(parent);
}

// Decides whether a line is left out of the blockmap.
//   0 = keep it
//   1 = always omit it (explicit flags, or identical sectors)
//   2 = omit it only because of compress edges (a small floor difference)
static int BlockLineRemoval(linedef_t *L)
{
  sector_t *sec1, *sec2;

  // Keep collision-only lines, even when their two sides have equal heights.
  // Explicit No Blockmap takes precedence over No BSP and -nb.
  if (EnhancedNoBsp(L->source_index))
    return ((L->texture_flags & LINEFLAG_NO_BLOCKMAP) ||
            EnhancedNoBlockmap(L->source_index)) ? 1 : 0;

  if (cur_info->no_block_rem)
    return 0;

  if((L->flags & LINEFLAG_HIDE_AUTOMAP) && (L->flags & LINEFLAG_SHOW_AUTOMAP)) return 1; //dma: if both "show" and "hide" (on automap), then skip this line.

  if((L->texture_flags & LINEFLAG_NO_BLOCKMAP) || EnhancedNoBlockmap(L->source_index)) return 1; //immorpher: unused flag to hide line from blockmap

  if ((L->flags & LINEFLAG_TWO_SIDED) && (L->tag == 0) && (L->action_type == 0) && (L->use_type == 0) && !(L->flags & LINEFLAG_IMPASSABLE) && !(L->flags & LINEFLAG_BLOCK_MONSTERS) && !(L->flags & LINEFLAG_BLOCK_PROJ) && !(L->texture_flags & LINEFLAG_BLOCK_PLAYER)) //immorpher: does the line have the right properties to be considered to be automatically excluded?
  {
    sec1 = L->right->sector;
    sec2 = L->left->sector;

    if(sec1->tag == sec2->tag) { // immorpher: do not compress if sectors might move due to different tags
      if((sec1->floor_h == sec2->floor_h) && (sec1->ceil_h == sec2->ceil_h)) return 1; //immorpher: exclude sectors of same size and type from collisions
      if(cur_info->comp_edge && (abs(sec1->floor_h - sec2->floor_h) <= 16) && ((sec1->ceil_h - sec2->floor_h) >= 64) && ((sec2->ceil_h - sec1->floor_h) >= 64)) return 2; //immorpher: if compress edges enabled allow for more leeway in compressing edges
    }
  }

  return 0;
}

static int BlockLineIsOmitted(linedef_t *L)
{
  int r = BlockLineRemoval(L);

  if (r == 2 && block_keep && block_keep[L->index])
    return FALSE;

  return (r != 0);
}


/* ----- compress-edges hang down safety ------------------------- */

// A ceiling that hangs lower than the player fits under (64 units) blocks
// a player who is standing on a ledge, because the line in front of the hang
// down raises the ceiling check.  Players who fall off the ledge and are
// lower are not stopped by it.  When the lines of such a hang down are left out
// of the blockmap, a player can push their 19 unit radius box into it.  They
// normally fall off the ledge first, unless the ledge line is so close that
// the player's centre cannot get past it (no room to fall).  The lines of a
// hang down are kept when a ledge line lies this close to them and runs
// alongside them.
#define HANG_PLAYER_HEIGHT   64
#define HANG_PLAYER_RADIUS   19.0
#define HANG_MARGIN          0.5     // reach of the ledge contact test

static double HangPointSegDist(double px, double py, double ax, double ay,
    double bx, double by)
{
  double dx = bx - ax, dy = by - ay;
  double len2 = dx*dx + dy*dy;
  double t = (len2 > 0) ? ((px-ax)*dx + (py-ay)*dy) / len2 : 0;

  if (t < 0) t = 0;
  if (t > 1) t = 1;

  return UtilComputeDist(px - (ax + t*dx), py - (ay + t*dy));
}

static int HangSegCross(double ax, double ay, double bx, double by,
    double cx, double cy, double dx, double dy)
{
  double d1 = (bx-ax)*(cy-ay) - (by-ay)*(cx-ax);
  double d2 = (bx-ax)*(dy-ay) - (by-ay)*(dx-ax);
  double d3 = (dx-cx)*(ay-cy) - (dy-cy)*(ax-cx);
  double d4 = (dx-cx)*(by-cy) - (dy-cy)*(bx-cx);

  return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) &&
         ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
}

// distance between two segments
static double HangSegDist(const linedef_t *L, const linedef_t *E)
{
  double lx1 = L->start->x, ly1 = L->start->y, lx2 = L->end->x, ly2 = L->end->y;
  double ex1 = E->start->x, ey1 = E->start->y, ex2 = E->end->x, ey2 = E->end->y;
  double d, best;

  if (HangSegCross(lx1, ly1, lx2, ly2, ex1, ey1, ex2, ey2))
    return 0;

  best = HangPointSegDist(lx1, ly1, ex1, ey1, ex2, ey2);
  d = HangPointSegDist(lx2, ly2, ex1, ey1, ex2, ey2);  if (d < best) best = d;
  d = HangPointSegDist(ex1, ey1, lx1, ly1, lx2, ly2);  if (d < best) best = d;
  d = HangPointSegDist(ex2, ey2, lx1, ly1, lx2, ly2);  if (d < best) best = d;

  return best;
}

// does the ledge line E run alongside the hang down line L, close enough that
// the player standing at the ledge cannot clear the hang down ?
static int HangLedgeIsClose(const linedef_t *L, const linedef_t *E)
{
  double lx = L->end->x - L->start->x, ly = L->end->y - L->start->y;
  double ex = E->end->x - E->start->x, ey = E->end->y - E->start->y;
  double llen = UtilComputeDist(lx, ly);
  double elen = UtilComputeDist(ex, ey);
  double t1, t2, lo, hi;

  if (llen <= 0 || elen <= 0)
    return FALSE;

  // roughly parallel (within 45 degrees)
  if (fabs(lx*ey - ly*ex) / (llen * elen) > 0.7072)
    return FALSE;

  // must overlap along the hang down line, not merely touch at a corner
  t1 = ((E->start->x - L->start->x)*lx + (E->start->y - L->start->y)*ly) / llen;
  t2 = ((E->end->x   - L->start->x)*lx + (E->end->y   - L->start->y)*ly) / llen;

  lo = (t1 < t2) ? t1 : t2;
  hi = (t1 < t2) ? t2 : t1;

  if (lo < 0)    lo = 0;
  if (hi > llen) hi = llen;

  if (hi - lo <= 1.0)
    return FALSE;

  return HangSegDist(L, E) <= HANG_PLAYER_RADIUS + HANG_MARGIN;
}

static void PrepareHangSafety(void)
{
  int i, j;

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);
    int low_ceil;

    if (L->zero_len || block_keep[i])
      continue;

    if (BlockLineRemoval(L) != 2)
      continue;

    // only a ceiling step can hang down over a player
    if (L->right->sector->ceil_h == L->left->sector->ceil_h)
      continue;

    low_ceil = (L->right->sector->ceil_h < L->left->sector->ceil_h) ?
        L->right->sector->ceil_h : L->left->sector->ceil_h;

    for (j=0; j < num_linedefs; j++)
    {
      linedef_t *E = LookupLinedef(j);
      int ledge;

      if (j == i || E->zero_len || ! E->right || ! E->left)
        continue;

      if (BlockLineIsOmitted(E))
        continue;

      // height the player stands at when touching this line
      ledge = (E->right->sector->floor_h > E->left->sector->floor_h) ?
          E->right->sector->floor_h : E->left->sector->floor_h;

      if (low_ceil - ledge >= HANG_PLAYER_HEIGHT)
        continue;

      if (HangLedgeIsClose(L, E))
      {
        block_keep[i] = 1;
        break;
      }
    }
  }
}

//dma: 2-11-25: allow for ignoring certain lines from blockmap addition
// Inspired by ZDBSP's grid traversal. Conservative row span for diagonal
// lines: the old integer clipper remains
// the final authority. Each successful half-plane clip interpolates between
// its endpoints and rounds one coordinate towards zero; there are at most
// four clips (once both endpoints satisfy a bound it cannot be violated).
// Expand by five units on both axes, covering accumulated rounding error
// and floating-point roundoff, including near-horizontal lines. Intersect
// with the original bounding block range, so neither order nor membership
// of any accepted block changes.
static INLINE_G void DiagonalRowSpan(int ox, int miny, int x1, int y1,
    double slope, int bx1, int bx2, int *first, int *last)
{
  double a = x1 + (miny - 5.0 - y1) * slope;
  double b = x1 + (miny + (double) BLOCK_CELL_LAST + 5.0 - y1) * slope;
  int lo = (int)floor((MIN(a, b) - 5.0 - ox) / (double) D64_BLOCK_SIZE);
  int hi = (int)floor((MAX(a, b) + 5.0 - ox) / (double) D64_BLOCK_SIZE);

  *first = MAX(bx1, lo);
  *last = MIN(bx2, hi);
}

static void BlockAddLine(linedef_t *L)
{
  if (BlockLineIsOmitted(L))
    return;

  int x1 = (int) L->start->x;
  int y1 = (int) L->start->y;
  int x2 = (int) L->end->x;
  int y2 = (int) L->end->y;

  int bx1 = (MIN(x1,x2) - block_x) / D64_BLOCK_SIZE;
  int by1 = (MIN(y1,y2) - block_y) / D64_BLOCK_SIZE;
  int bx2 = (MAX(x1,x2) - block_x) / D64_BLOCK_SIZE;
  int by2 = (MAX(y1,y2) - block_y) / D64_BLOCK_SIZE;

  int bx, by;
  int line_index = L->index;

# if DEBUG_BLOCKMAP
  PrintDebug("BlockAddLine: %d (%d,%d) -> (%d,%d)\n", line_index, 
      x1, y1, x2, y2);
# endif

  // handle truncated blockmaps
  if (bx1 < 0) bx1 = 0;
  if (by1 < 0) by1 = 0;
  if (bx2 >= block_w) bx2 = block_w - 1;
  if (by2 >= block_h) by2 = block_h - 1;

  if (bx2 < bx1 || by2 < by1)
    return;

  // handle simple case #1: completely horizontal
  if (by1 == by2)
  {
    for (bx=bx1; bx <= bx2; bx++)
    {
      int blk_num = by1 * block_w + bx;
      BlockAdd(blk_num, line_index);
    }
    return;
  }

  // handle simple case #2: completely vertical
  if (bx1 == bx2)
  {
    for (by=by1; by <= by2; by++)
    {
      int blk_num = by * block_w + bx1;
      BlockAdd(blk_num, line_index);
    }
    return;
  }

  // For small rectangles, the direct clip is cheaper than finding row spans.
  if ((bx2 - bx1 + 1) * (by2 - by1 + 1) <= DIAGONAL_DIRECT_CELLS)
  {
    for (by=by1; by <= by2; by++)
    {
      int miny = block_y + by * D64_BLOCK_SIZE;
      for (bx=bx1; bx <= bx2; bx++)
      {
        int minx = block_x + bx * D64_BLOCK_SIZE;
        if (CheckLinedefInsideBox(minx, miny, minx + BLOCK_CELL_LAST, miny + BLOCK_CELL_LAST,
              x1, y1, x2, y2))
          BlockAdd(by * block_w + bx, line_index);
      }
    }
    return;
  }

  // Handle diagonals by walking narrow row spans, not the full rectangle.
  {
    double slope = (double)(x2 - x1) / (y2 - y1);
    for (by=by1; by <= by2; by++)
    {
      int first, last;
      int miny = block_y + by * D64_BLOCK_SIZE;
      DiagonalRowSpan(block_x, miny, x1, y1, slope, bx1, bx2, &first, &last);
      for (bx=first; bx <= last; bx++)
      {
        int minx = block_x + bx * D64_BLOCK_SIZE;
        if (CheckLinedefInsideBox(minx, miny, minx + BLOCK_CELL_LAST, miny + BLOCK_CELL_LAST,
              x1, y1, x2, y2))
          BlockAdd(by * block_w + bx, line_index);
      }
    }
  }
}

static void CreateBlockmap(void)
{
  int i;

  block_lines = UtilCalloc(block_count * sizeof(uint16_g *));

  DisplayTicker();

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);

    // ignore zero-length lines
    if (L->zero_len)
      continue;

    BlockAddLine(L);
  }
}


static int BlockCompare(const void *p1, const void *p2)
{
  int blk_num1 = ((const uint16_g *) p1)[0];
  int blk_num2 = ((const uint16_g *) p2)[0];

  const uint16_g *A = block_lines[blk_num1];
  const uint16_g *B = block_lines[blk_num2];

  if (A == B)
    return 0;

  if (A == NULL) return -1;
  if (B == NULL) return +1;

  if (A[BK_NUM] != B[BK_NUM])
  {
    return A[BK_NUM] - B[BK_NUM];
  }
 
  if (A[BK_XOR] != B[BK_XOR])
  {
    return A[BK_XOR] - B[BK_XOR];
  }
 
  return memcmp(A+BK_FIRST, B+BK_FIRST, A[BK_NUM] * sizeof(uint16_g));
}

// Reverse lexicographic order, longest first within a suffix family.
static int BlockReverseCompare(const void *p1, const void *p2)
{
  int ai = *(const uint16_g *)p1, bi = *(const uint16_g *)p2;
  const uint16_g *a = block_lines[ai], *b = block_lines[bi];
  int i, an = a ? a[BK_NUM] : 0, bn = b ? b[BK_NUM] : 0;

  for (i=1; i<=an && i<=bn; i++)
  {
    int av = a[BK_FIRST + an - i], bv = b[BK_FIRST + bn - i];
    if (av != bv)
      return bv - av;
  }
  if (an != bn)
    return bn - an;
  return ai - bi;
}

// How many ordered linedefs are shared at the ends of two maximal lists?
static int CommonSuffix(int a, int b)
{
  const uint16_g *A = block_lines[a], *B = block_lines[b];
  int an = A[BK_NUM], bn = B[BK_NUM], n = 0;
  while (n < an && n < bn &&
         A[BK_FIRST+an-1-n] == B[BK_FIRST+bn-1-n])
    n++;
  return n;
}

// For a candidate last root, every earlier list starts before that root.
// Move suffixes which can use another root there instead. The shortest
// remaining suffix determines the last offset. If necessary, split off a
// chain of short exclusive suffixes into one additional list, still sharing
// their common tail. Select the least extra storage that fits the limit.
static int RescueSuffixOrder(int *owner, int *offsets, uint16_g *order,
    int size)
{
  int i, prev = -1, last = -1, split = -1, best_extra = INT_MAX;
  int *shared = UtilCalloc(block_count * sizeof(int));
  int *alternate = UtilCalloc(block_count * sizeof(int));
  int *shortest = UtilCalloc(block_count * sizeof(int));

  // In reverse lexicographic order a nearest maximal neighbor shares the
  // longest possible suffix. A shorter suffix may use either root.
  qsort(order, block_count, sizeof(*order), BlockReverseCompare);
  for (i=0; i<block_count; i++)
  {
    int blk = order[i];
    if (owner[blk] != blk) continue;
    shortest[blk] = block_lines[blk][BK_NUM];
    if (prev >= 0)
    {
      int common = CommonSuffix(prev, blk);
      if (common > shared[prev])
      {
        shared[prev] = common;
        alternate[prev] = blk;
      }
      if (common > shared[blk])
      {
        shared[blk] = common;
        alternate[blk] = prev;
      }
    }
    prev = blk;
  }

  // Completed exclusive suffixes of a root appear in decreasing length.
  // At each distinct length n, consider detaching this suffix and all
  // shorter exclusive suffixes. Only the longest detached list is stored.
  for (i=0; i<block_count; i++)
  {
    int blk = order[i], root = owner[blk], n;
    if (root < 0) continue;
    n = block_lines[blk][BK_NUM];
    if (n <= shared[root] || n >= shortest[root]) continue;
    if (size + n + 1 <= BLOCK_WORD_MAX &&
        size + n - shortest[root] <= BLOCK_SIGNED_MAX &&
        n + 1 < best_extra)
    {
      best_extra = n + 1;
      last = root;
      split = blk;
    }
    shortest[root] = n;
  }

  // Prefer moving just the root, without allocating any extra words.
  for (i=0; i<block_count; i++)
  {
    int root = order[i];
    if (owner[root] == root &&
        size - shortest[root] - 1 <= BLOCK_SIGNED_MAX)
    {
      best_extra = 0;
      last = root;
      split = -1;
      break;
    }
  }

  if (last >= 0)
  {
    int pos, cur = 4 + block_count + 1;
    int split_len = split < 0 ? -1 : block_lines[split][BK_NUM];

    // Snapshot the new ownership of every original cell. The moved list
    // (if any) is its own root, including all exact duplicate references.
    for (i=0; i<block_count; i++)
    {
      int n;
      if (owner[i] != last) continue;
      n = block_lines[i][BK_NUM];
      if (n <= shared[last])
        owner[i] = alternate[last];
      else if (split >= 0 && n <= split_len)
        owner[i] = split;
    }

    qsort(order, block_count, sizeof(*order), BlockCompare);
    for (pos=0; pos<block_count && order[pos]!=last; pos++) {}
    assert(pos < block_count);
    memmove(order+pos, order+pos+1, (block_count-pos-1)*sizeof(*order));
    order[block_count-1] = last;

    for (i=0; i<block_count; i++)
    {
      int blk = order[i];
      if (owner[blk]!=blk) continue;
      offsets[blk] = cur;
      cur += block_lines[blk][BK_NUM] + 1;
    }
    assert(cur == size + best_extra);
    size = cur;
    PrintVerbose("Blockmap: recovered signed offsets with exact tail packing (+%d words)\n",
        best_extra);
  }
  else
    size = -1;

  UtilFree(shared);
  UtilFree(alternate);
  UtilFree(shortest);
  return size;
}

// Inspired by ZokumBSP and VigilantBSP subset compression, but ONLY exact ordered suffixes
// are shared. Doom 64 has no dummy list header, so an offset into the tail
// reads exactly the same linedefs in exactly the same order until -1.
// Do not change the origin search objective in this pass: keep the legacy
// chosen grid, then pack its lists more tightly. If extra sharing would put
// a pointer outside the original engine's signed range, try a limit-aware
// tail arrangement before using legacy packing.
static int TrySuffixBlockmap(void)
{
  int i, prev = -1, suffixes = 0;
  int orig_size = 4 + block_count;
  int cur_offset = 4 + block_count + 1;
  int *owner = UtilCalloc(block_count * sizeof(*owner));
  int *offsets = UtilCalloc(block_count * sizeof(*offsets));
  uint16_g *order = UtilCalloc(block_count * sizeof(*order));

  for (i=0; i<block_count; i++)
    order[i] = i;
  qsort(order, block_count, sizeof(*order), BlockReverseCompare);

  for (i=0; i<block_count; i++)
  {
    int blk = order[i];
    const uint16_g *list = block_lines[blk];
    int n = list ? list[BK_NUM] : 0;
    int pn = prev < 0 ? 0 : block_lines[prev][BK_NUM];
    owner[blk] = blk;

    if (n == 0)
    {
      owner[blk] = -1;
      orig_size += 2;
      continue;
    }
    orig_size += n + 1;

    // In this order, if a longer list with this suffix exists, the
    // immediately preceding list is one of its matches.
    if (prev >= 0 && pn >= n &&
        memcmp(block_lines[prev] + BK_FIRST + pn - n,
            list + BK_FIRST, n * sizeof(uint16_g)) == 0)
    {
      owner[blk] = owner[prev];
      if (block_lines[owner[blk]][BK_NUM] > n)
        suffixes++;
    }
    prev = blk;
  }

  if (!suffixes)
    goto fallback;

  // Keep the usual short-to-long ordering for surviving lists.
  qsort(order, block_count, sizeof(*order), BlockCompare);
  for (i=0; i<block_count; i++)
  {
    int blk = order[i];
    if (owner[blk] != blk)
      continue;
    offsets[blk] = cur_offset;
    cur_offset += block_lines[blk][BK_NUM] + 1;
  }

  if (cur_offset > BLOCK_WORD_MAX)
    goto fallback;

  // Most maps use the exact previous packing, byte for byte.
  for (i=0; cur_offset > BLOCK_SIGNED_MAX + 1 && i<block_count; i++)
  {
    int root = owner[i];
    int ptr = root < 0 ? 4 + block_count :
        offsets[root] + block_lines[root][BK_NUM] - block_lines[i][BK_NUM];
    if (ptr > BLOCK_SIGNED_MAX)
    {
      cur_offset = RescueSuffixOrder(owner, offsets, order, cur_offset);
      if (cur_offset < 0)
        goto fallback;
      break;
    }
  }

  for (i=0; i<block_count; i++)
  {
    int root = owner[i];
    if (root < 0)
      offsets[i] = 4 + block_count;
    else if (root != i)
      offsets[i] = offsets[root] +
        block_lines[root][BK_NUM] - block_lines[i][BK_NUM];
    if (offsets[i] > BLOCK_SIGNED_MAX)
      goto fallback;
  }

  block_ptrs = UtilCalloc(block_count * sizeof(*block_ptrs));
  block_dups = order;
  for (i=0; i<block_count; i++)
  {
    int blk = order[i];
    block_ptrs[i] = offsets[i];
    if (owner[blk] != blk)
      order[i] = DUMMY_DUP;
  }
  block_compression = MAX(0, (orig_size - cur_offset) * 100 / orig_size);
  PrintVerbose("Blockmap: shared %d exact suffix blocklists\n", suffixes);
  UtilFree(offsets);
  UtilFree(owner);
  return TRUE;

fallback:
  UtilFree(order);
  UtilFree(offsets);
  UtilFree(owner);
  return FALSE;
}

static void CompressBlockmap(void)
{
  int i;
  int cur_offset;
# if DEBUG_BLOCKMAP
  int dup_count=0;
# endif

  int orig_size, new_size;

  if (TrySuffixBlockmap())
    return;

  block_ptrs = UtilCalloc(block_count * sizeof(uint16_g));
  block_dups = UtilCalloc(block_count * sizeof(uint16_g));

  DisplayTicker();

  // sort duplicate-detecting array.  After the sort, all duplicates
  // will be next to each other.  The duplicate array gives the order
  // of the blocklists in the BLOCKMAP lump.
  
  for (i=0; i < block_count; i++)
    block_dups[i] = i;

  qsort(block_dups, block_count, sizeof(uint16_g), BlockCompare);

  // scan duplicate array and build up offset array

  // Doom 64 blocklists are headerless (as in the original Midway maps):
  // each list is just the linedef numbers followed by -1, and empty blocks
  // all share one list consisting of only the -1 terminator.
  cur_offset = 4 + block_count + 1;

  orig_size = 4 + block_count;
  new_size  = cur_offset;

  DisplayTicker();

  for (i=0; i < block_count; i++)
  {
    int blk_num = block_dups[i];
    int count;

    // empty block ?
    if (block_lines[blk_num] == NULL)
    {
      block_ptrs[blk_num] = 4 + block_count;
      block_dups[i] = DUMMY_DUP;

      orig_size += 2;
      continue;
    }

    count = 1 + block_lines[blk_num][BK_NUM];

    // duplicate ?  Only the very last one of a sequence of duplicates
    // will update the current offset value.

    if (i+1 < block_count && 
        BlockCompare(block_dups + i, block_dups + i+1) == 0)
    {
      block_ptrs[blk_num] = cur_offset;
      block_dups[i] = DUMMY_DUP;

      // free the memory of the duplicated block
      UtilFree(block_lines[blk_num]);
      block_lines[blk_num] = NULL;
      
# if DEBUG_BLOCKMAP
      dup_count++;
# endif

      orig_size += count;
      continue;
    }

    // OK, this block is either the last of a series of duplicates, or
    // just a singleton.

    block_ptrs[blk_num] = cur_offset;

    cur_offset += count;

    orig_size += count;
    new_size  += count;
  }

  if (cur_offset > BLOCK_WORD_MAX)
  {
    block_overflowed = TRUE;
    return;
  }

# if DEBUG_BLOCKMAP
  PrintDebug("Blockmap: Last ptr = %d  duplicates = %d\n", 
      cur_offset, dup_count);
# endif

  block_compression = (orig_size - new_size) * 100 / orig_size;

  // there's a tiny chance of new_size > orig_size
  if (block_compression < 0)
    block_compression = 0;
}


static void WriteBlockmap(void)
{
  int i;
  
  raw_blockmap_header_t header;

  lump_t *lump = CreateLevelLump("BLOCKMAP");

  uint16_g m_neg1 = D64_BLOCKMAP_END;
  
  // leave empty if the blockmap overflowed
  if (block_overflowed)
    return;

  // fill in header
  header.x_origin = UINT16(block_x);
  header.y_origin = UINT16(block_y);
  header.x_blocks = UINT16(block_w);
  header.y_blocks = UINT16(block_h);
  
  AppendLevelLump(lump, &header, sizeof(header));

  // handle pointers
  for (i=0; i < block_count; i++)
  {
    uint16_g ptr = UINT16(block_ptrs[i]);

    if (ptr == 0)
      InternalError("WriteBlockmap: offset %d not set.", i);

    AppendLevelLump(lump, &ptr, sizeof(uint16_g));
  }

  // add the null block which _all_ empty blocks will use (just the terminator)
  AppendLevelLump(lump, &m_neg1, sizeof(uint16_g));

  // handle each block list
  for (i=0; i < block_count; i++)
  {
    int blk_num = block_dups[i];
    uint16_g *blk;

    // ignore duplicate or empty blocks
    if (blk_num == DUMMY_DUP)
      continue;

    blk = block_lines[blk_num];

    if (blk == NULL)
      InternalError("WriteBlockmap: block %d is NULL !", i);

    AppendLevelLump(lump, blk + BK_FIRST, blk[BK_NUM] * sizeof(uint16_g));
    AppendLevelLump(lump, &m_neg1, sizeof(uint16_g));
  }
}


static void FreeBlockmap(void)
{
  int i;

  for (i=0; i < block_count; i++)
  {
    if (block_lines[i])
      UtilFree(block_lines[i]);
  }

  UtilFree(block_lines);
  UtilFree(block_ptrs);
  UtilFree(block_dups);
}


/* ----- top level funcs ------------------------------------ */

static void FindBlockmapLimits(bbox_t *bbox)
{
  int i;

  int mid_x = 0;
  int mid_y = 0;

  bbox->minx = bbox->miny = SHRT_MAX;
  bbox->maxx = bbox->maxy = SHRT_MIN;

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);

    if (! L->zero_len)
    {
      float_g x1 = L->start->x;
      float_g y1 = L->start->y;
      float_g x2 = L->end->x;
      float_g y2 = L->end->y;

      int lx = (int)floor(MIN(x1, x2));
      int ly = (int)floor(MIN(y1, y2));
      int hx = (int)ceil(MAX(x1, x2));
      int hy = (int)ceil(MAX(y1, y2));

      if (lx < bbox->minx) bbox->minx = lx;
      if (ly < bbox->miny) bbox->miny = ly;
      if (hx > bbox->maxx) bbox->maxx = hx;
      if (hy > bbox->maxy) bbox->maxy = hy;

      // compute middle of cluster (roughly, so we don't overflow)
      mid_x += (lx + hx) / 32;
      mid_y += (ly + hy) / 32;
    }
  }

  if (num_linedefs > 0)
  {
    block_mid_x = (mid_x / num_linedefs) * 16;
    block_mid_y = (mid_y / num_linedefs) * 16;
  }

# if DEBUG_BLOCKMAP
  PrintDebug("Blockmap lines centered at (%d,%d)\n", block_mid_x, block_mid_y);
# endif
}

//
// TruncateBlockmap
//
static void TruncateBlockmap(void)
{
  while (block_w * block_h > cur_info->block_limit)
  {
    block_w -= block_w / 8;
    block_h -= block_h / 8;
  }

  block_count = block_w * block_h;

  PrintMiniWarn("Blockmap TOO LARGE!  Truncated to %dx%d blocks\n",
      block_w, block_h);

  MarkSoftFailure(LIMIT_BMAP_TRUNC);

  /* center the truncated blockmap */
  block_x = block_mid_x - block_w * (D64_BLOCK_SIZE / 2);
  block_y = block_mid_y - block_h * (D64_BLOCK_SIZE / 2);

# if DEBUG_BLOCKMAP
  PrintDebug("New blockmap origin: (%d,%d)\n", block_x, block_y);
# endif
}

//
// InitBlockmap
//
void InitBlockmap(void)
{
  bbox_t map_bbox;

  /* find limits of linedefs, and store as map limits */
  FindBlockmapLimits(&map_bbox);

  PrintVerbose("Map goes from (%d,%d) to (%d,%d)\n",
      map_bbox.minx, map_bbox.miny, map_bbox.maxx, map_bbox.maxy);

  block_map_bbox = map_bbox;

  block_x = map_bbox.minx - (map_bbox.minx & BLOCK_ORIGIN_MASK);
  block_y = map_bbox.miny - (map_bbox.miny & BLOCK_ORIGIN_MASK);

  block_w = ((map_bbox.maxx - block_x) / D64_BLOCK_SIZE) + 1;
  block_h = ((map_bbox.maxy - block_y) / D64_BLOCK_SIZE) + 1;
  block_count = block_w * block_h;

}


/* ----- blockmap origin search ------------------------------------- */

// The size of the compressed blockmap depends on where the 128 unit grid
// starts.  Every origin from (minx-127, miny-127) up to (minx, miny) is
// tried (16384 of them) and the one giving the smallest lump is used. Each
// trial interns exact lists in private memory and only counts the words
// the compressed lump would take (header, offsets, one null list and every
// distinct list once). Keep this legacy score to preserve the chosen origin;
// exact suffix sharing is applied only after the search. Trials are shared out over
// threads.  The chosen origin does not depend on the number of threads.

#define SEARCH_RANGE  D64_BLOCK_SIZE

typedef struct
{
  int x1, y1, x2, y2;
  int index;
}
sline_t;

static sline_t *s_lines;
static int s_num;
static int s_minx, s_miny, s_maxx, s_maxy;
static int s_limit;

static long *s_result;       // size for each trial, or -1 if not allowed
static int s_total;
static int s_next;           // next trial to hand out (atomic)
static int *s_trial_ids;
static int s_work_count;
static int *s_representative;
static int *s_alternate;
static sline_t *s_diagonals;
static int s_diag_count;
static int s_mixed_step;
static int s_endpoints_inside;
static int s_rescue;          // only search signed-compatible exact packings on retry

// Intern exact lists, processing linedefs in reverse order. Each node is
// a unique extension of a suffix by a source line, with 0 representing the
// empty list. Nodes created during the current line have IDs >= line_start;
// older extensions cannot match. This leaves room for the parent (tail) ID
// without extra storage or a branch in the per-cell scoring hot path.
typedef struct
{
  int tail;
  int length;
  int extension;
}
snode_t;

typedef struct
{
  int *head;
  int ccap;
  snode_t *nodes;
  int ncap;
  int used;
}
sctx_t;

static INLINE_G void SearchEmit(sctx_t *c, int blk, int line_start)
{
  int tail = c->head[blk];
  int next = c->nodes[tail].extension;

  if (next < line_start)
  {
    if (c->used == c->ncap)
    {
      c->ncap *= 2;
      c->nodes = UtilRealloc(c->nodes, c->ncap * sizeof(snode_t));
    }
    next = c->used++;
    c->nodes[next].tail = tail;
    c->nodes[next].length = c->nodes[tail].length + 1;
    c->nodes[next].extension = 0;
    c->nodes[tail].extension = next;
  }
  c->head[blk] = next;
}

// The endpoints of a diagonal in a 2x2 block rectangle occupy
// opposite corner cells. In either remaining cell, each endpoint is
// outside a different edge. The old clipper accepts exactly when clipping
// its FIRST endpoint to its violated edge puts it inside the other edge.
// If not, both endpoints are now outside that edge and it rejects.
// Preserve its truncation toward zero: floor(n/d) <= k iff n < (k+1)*d.
// All distances are at most 255 in this case; products fit in int.
static INLINE_G int ShortDiagonalOtherCell(const sline_t *L, int x, int y)
{
  int dx = L->x2-L->x1, dy = L->y2-L->y1;
  if (L->y1 < y || L->y1 > y+BLOCK_CELL_LAST)
  {
    int dist = L->y1 < y ? y-L->y1 : L->y1-y-BLOCK_CELL_LAST;
    int room = dx > 0 ? x+D64_BLOCK_SIZE-L->x1 : L->x1-x+1;
    return abs(dx)*dist < room*abs(dy);
  }
  else
  {
    int dist = L->x1 < x ? x-L->x1 : L->x1-x-BLOCK_CELL_LAST;
    int room = dy > 0 ? y+D64_BLOCK_SIZE-L->y1 : L->y1-y+1;
    return abs(dy)*dist < room*abs(dx);
  }
}

// On retry, the interned lists form an exact reverse trie. Every maximal
// completed list is a stored root; any shorter completed list is a suffix.
// Tag each prefix with its unique maximal root, or -1 when shared. This
// scores the same optimal last-root / one detached chain cases as the
// writer, without sorting or reconstructing block lists for each origin.
static long SignedTrialScore(sctx_t *c, int count)
{
  int i, max_len = 0;
  long base = 4 + count + 1;
  long dup = base, suffix = base, best = LONG_MAX;

  for (i=0; i<c->used; i++) c->nodes[i].extension = 0;
  for (i=0; i<count; i++)
  {
    snode_t *n = &c->nodes[c->head[i]];
    if (n->length > 0)
    {
      if (dup <= BLOCK_WORD_MAX) dup += n->length + 1;
      if (n->length > max_len) max_len = n->length;
      n->length = -n->length;
    }
  }

  // Duplicate-only packing puts a longest list last.
  if (dup <= BLOCK_WORD_MAX && dup-max_len-1 <= BLOCK_SIGNED_MAX)
    best = dup;

  // Parents always have smaller IDs. Process children first so we know
  // whether each prefix belongs to one or several completed maximal lists.
  for (i=c->used-1; i>0; i--)
  {
    snode_t *n = &c->nodes[i], *tail = &c->nodes[n->tail];
    if (n->length < 0 && !n->extension)
    {
      n->extension = i;
      if (suffix <= BLOCK_WORD_MAX) suffix += 1 - n->length;
    }
    if (n->extension)
    {
      if (!tail->extension)
        tail->extension = n->extension;
      else if (tail->extension != n->extension)
        tail->extension = -1;
    }
  }
  if (suffix > BLOCK_WORD_MAX || suffix >= best)
    return best == LONG_MAX ? -1 : best;

  // A unique completed suffix chain is visited longest to shortest.
  // Reuse the no-longer-needed tail field of its root to remember the
  // previous length. Detach at most one (nested) chain into its own list.
  for (i=c->used-1; i>0; i--)
  {
    snode_t *n = &c->nodes[i];
    int root = n->extension, len = -n->length;
    if (len <= 0 || root <= 0) continue;
    if (root == i)
      n->tail = len;
    else
    {
      int prev_len = c->nodes[root].tail;
      long size = suffix + len + 1;
      if (size <= BLOCK_WORD_MAX && size-prev_len-1 <= BLOCK_SIGNED_MAX &&
          size < best)
        best = size;
      c->nodes[root].tail = len;
    }
  }
  for (i=1; i<c->used; i++)
    if (c->nodes[i].extension == i &&
        suffix-c->nodes[i].tail-1 <= BLOCK_SIGNED_MAX)
      return suffix;

  return best == LONG_MAX ? -1 : best;
}

// size of the compressed lump for one origin, or -1 when it does not fit
static long SearchTrial(sctx_t *c, int ox, int oy)
{
  int w = ((s_maxx - ox) / D64_BLOCK_SIZE) + 1;
  int h = ((s_maxy - oy) / D64_BLOCK_SIZE) + 1;
  int count = w * h;
  int i;
  long size;

  if (count > s_limit || count > 65530)
    return -1;

  if (count > c->ccap)
  {
    c->ccap = count;
    c->head = UtilRealloc(c->head, count * sizeof(int));
  }
  if (!c->ncap)
  {
    c->ncap = 4096;
    c->nodes = UtilRealloc(c->nodes, c->ncap * sizeof(snode_t));
  }
  memset(c->head, 0, count * sizeof(int));
  c->used = 1;
  c->nodes[0].length = 0;
  c->nodes[0].extension = 0;

  // Each source linedef is visited exactly once in descending list order.
  // A tail only needs to remember its most recent extension, because we
  // never revisit a previous line. Compare its ID to the current line's
  // starting ID rather than loading the extension's linedef index.
  for (i=s_num-1; i >= 0; i--)
  {
    const sline_t *L = &s_lines[i];
    int line_start = c->used;

    int bx1 = (MIN(L->x1, L->x2) - ox) / D64_BLOCK_SIZE;
    int by1 = (MIN(L->y1, L->y2) - oy) / D64_BLOCK_SIZE;
    int bx2 = (MAX(L->x1, L->x2) - ox) / D64_BLOCK_SIZE;
    int by2 = (MAX(L->y1, L->y2) - oy) / D64_BLOCK_SIZE;
    int bx, by;

    if (bx1 < 0) bx1 = 0;
    if (by1 < 0) by1 = 0;
    if (bx2 >= w) bx2 = w - 1;
    if (by2 >= h) by2 = h - 1;

    if (bx2 < bx1 || by2 < by1)
      continue;

    if (by1 == by2)
    {
      for (bx=bx1; bx <= bx2; bx++)
        SearchEmit(c, by1 * w + bx, line_start);
      continue;
    }

    if (bx1 == bx2)
    {
      for (by=by1; by <= by2; by++)
        SearchEmit(c, by * w + bx1, line_start);
      continue;
    }

    // When the endpoint rectangle is exactly 2x2, the two opposite
    // corner cells containing the endpoints are necessarily accepted.
    // Only the other two cells need the legacy integer clipper.
    if (s_endpoints_inside && bx2 == bx1 + 1 && by2 == by1 + 1)
    {
      int minx = ox + bx1 * D64_BLOCK_SIZE, miny = oy + by1 * D64_BLOCK_SIZE;
      int positive = (L->x1 < L->x2) == (L->y1 < L->y2);
      int first = by1*w+bx1, second = first+w;
      if (positive)
      {
        SearchEmit(c, first, line_start);
        if (ShortDiagonalOtherCell(L,minx+D64_BLOCK_SIZE,miny))
          SearchEmit(c,first+1,line_start);
        if (ShortDiagonalOtherCell(L,minx,miny+D64_BLOCK_SIZE))
          SearchEmit(c,second,line_start);
        SearchEmit(c,second+1,line_start);
      }
      else
      {
        if (ShortDiagonalOtherCell(L,minx,miny))
          SearchEmit(c,first,line_start);
        SearchEmit(c,first+1,line_start);
        SearchEmit(c,second,line_start);
        if (ShortDiagonalOtherCell(L,minx+D64_BLOCK_SIZE,miny+D64_BLOCK_SIZE))
          SearchEmit(c,second+1,line_start);
      }
      continue;
    }

    if ((bx2 - bx1 + 1) * (by2 - by1 + 1) <= DIAGONAL_DIRECT_CELLS)
    {
      for (by=by1; by <= by2; by++)
      {
        int miny = oy + by * D64_BLOCK_SIZE;
        for (bx=bx1; bx <= bx2; bx++)
        {
          int minx = ox + bx * D64_BLOCK_SIZE;
          if (CheckLinedefInsideBox(minx, miny, minx + BLOCK_CELL_LAST, miny + BLOCK_CELL_LAST,
                L->x1, L->y1, L->x2, L->y2))
            SearchEmit(c, by * w + bx, line_start);
        }
      }
      continue;
    }

    {
      double slope = (double)(L->x2 - L->x1) / (L->y2 - L->y1);
      for (by=by1; by <= by2; by++)
      {
        int first, last;
        int miny = oy + by * D64_BLOCK_SIZE;
        DiagonalRowSpan(ox, miny, L->x1, L->y1, slope, bx1, bx2, &first, &last);
        for (bx=first; bx <= last; bx++)
        {
          int minx = ox + bx * D64_BLOCK_SIZE;
          if (CheckLinedefInsideBox(minx, miny, minx + BLOCK_CELL_LAST, miny + BLOCK_CELL_LAST,
                L->x1, L->y1, L->x2, L->y2))
            SearchEmit(c, by * w + bx, line_start);
        }
      }
    }
  }

  if (s_rescue)
    return SignedTrialScore(c, count);

  // Every exact list has one ID, even when that list is shared by many
  // cells. Only completed lists count. Negating the length marks an ID
  // as seen; no extensions are made after this point. Keep the legacy
  // origin objective and tie-breaking unchanged.
  size = 4 + count + 1;
  for (i=0; i < count; i++)
  {
    snode_t *node = &c->nodes[c->head[i]];
    if (node->length > 0)
    {
      size += node->length + 1;
      node->length = -node->length;
    }
  }

  if (size > BLOCK_WORD_MAX)
    return -1;

  return size;
}

// Endpoint cell indices and dimensions have already been proved equal.
// For axis-aligned lines (and diagonals that only span one row or column)
// this alone guarantees identical ordered block lists. For the remaining
// diagonals compare the exact legacy clipper results in the two grids.
// The row span for long lines is the same conservative one as SearchTrial.
static int OriginDiagonalsEqual(int ox, int oy, int step)
{
  int px = ox + (step == 1), py = oy + (step == SEARCH_RANGE);
  int i;

  for (i=0; i<s_diag_count; i++)
  {
    const sline_t *L = s_diagonals + i;
    int bx1 = (MIN(L->x1,L->x2) - ox) / D64_BLOCK_SIZE;
    int bx2 = (MAX(L->x1,L->x2) - ox) / D64_BLOCK_SIZE;
    int by1 = (MIN(L->y1,L->y2) - oy) / D64_BLOCK_SIZE;
    int by2 = (MAX(L->y1,L->y2) - oy) / D64_BLOCK_SIZE;
    int bx, by, direct;

    if (bx1 == bx2 || by1 == by2)
      continue;

    direct = (bx2-bx1+1)*(by2-by1+1) <= DIAGONAL_DIRECT_CELLS;

    if (bx2 == bx1+1 && by2 == by1+1)
    {
      // The two endpoint cells cannot differ. Test only the other two.
      int positive = (L->x1 < L->x2) == (L->y1 < L->y2);
      for (by=0; by<2; by++)
      {
        int x, y, a, b;
        bx = positive ? 1-by : by;
        x = ox + (bx1+bx)*D64_BLOCK_SIZE; y = oy + (by1+by)*D64_BLOCK_SIZE;
        a = ShortDiagonalOtherCell(L,x,y);
        x = px + (bx1+bx)*D64_BLOCK_SIZE; y = py + (by1+by)*D64_BLOCK_SIZE;
        b = ShortDiagonalOtherCell(L,x,y);
        if (a != b) return FALSE;
      }
      continue;
    }

    for (by=by1; by<=by2; by++)
    {
      int f=bx1, l=bx2, pf=bx1, pl=bx2;
      int y = oy + by*D64_BLOCK_SIZE, yy = py + by*D64_BLOCK_SIZE;
      if (!direct)
      {
        double slope = (double)(L->x2-L->x1)/(L->y2-L->y1);
        DiagonalRowSpan(ox,y,L->x1,L->y1,slope,bx1,bx2,&f,&l);
        DiagonalRowSpan(px,yy,L->x1,L->y1,slope,bx1,bx2,&pf,&pl);
      }
      for (bx=MIN(f,pf); bx<=MAX(l,pl); bx++)
      {
        int x = ox+bx*D64_BLOCK_SIZE, xx = px+bx*D64_BLOCK_SIZE;
        int a = bx>=f && bx<=l &&
            CheckLinedefInsideBox(x,y,x+BLOCK_CELL_LAST,y+BLOCK_CELL_LAST,L->x1,L->y1,L->x2,L->y2);
        int b = bx>=pf && bx<=pl &&
            CheckLinedefInsideBox(xx,yy,xx+BLOCK_CELL_LAST,yy+BLOCK_CELL_LAST,L->x1,L->y1,L->x2,L->y2);
        if (a != b) return FALSE;
      }
    }
  }
  return TRUE;
}

static void *SearchWorker(void *arg)
{
  sctx_t c;

  (void) arg;
  memset(&c, 0, sizeof(c));

  for (;;)
  {
    int work = __atomic_fetch_add(&s_next, 1, __ATOMIC_RELAXED);
    int t, ox, oy;

    if (work >= s_work_count)
      break;

    t = s_trial_ids[work];
    ox = s_minx - (t % SEARCH_RANGE);
    oy = s_miny - (t / SEARCH_RANGE);
    if (s_mixed_step && s_representative[t] != t)
    {
      if (OriginDiagonalsEqual(ox, oy, t-s_representative[t]))
        continue;
      // A second adjacent phase (on the other axis) may still be
      // equivalent even if the preferred neighbor was different.
      if (s_alternate[t] >= 0 &&
          OriginDiagonalsEqual(ox, oy, t-s_alternate[t]))
      {
        s_representative[t] = s_alternate[t];
        continue;
      }
      s_representative[t] = t;
    }
    s_result[t] = SearchTrial(&c, ox, oy);
  }

  // A thread that starts after the others have already taken every trial
  // (typical for small maps on machines with many cores) never allocates
  // anything, so these can still be NULL.  UtilFree() treats NULL as an
  // internal error, so use plain free() here, which accepts NULL.
  free(c.head);
  free(c.nodes);

  return NULL;
}

// After studying VigilantBSP's origin search, use an exact equivalence:
// Axis-aligned included lines have identical block-list contents whenever
// their endpoint cell indices and grid dimensions are unchanged.
// For mixed geometry use the same cheap endpoint proof on either axis,
// then have the worker verify diagonal membership before sharing a score.
// All candidates still participate in the original tie-breaking scan.
static void MarkOriginChange(int *change, int coord, int min)
{
  int offset = SEARCH_RANGE - ((coord - min) % SEARCH_RANGE);
  if (offset < SEARCH_RANGE)
    change[offset] = TRUE;
}

static void PrepareOriginTrials(int *representative)
{
  int xchange[SEARCH_RANGE] = {0}, ychange[SEARCH_RANGE] = {0};
  int xrep[SEARCH_RANGE], yrep[SEARCH_RANGE];
  int i, t, xgaps=0, ygaps=0, diag_cost=0;
  int axis_aligned;

  s_diag_count = 0;
  s_mixed_step = 0;
  s_endpoints_inside = TRUE;
  s_diagonals = NULL;
  s_alternate = NULL;

  MarkOriginChange(xchange, s_maxx, s_minx);
  MarkOriginChange(ychange, s_maxy, s_miny);

  for (i=0; i<s_num; i++)
  {
    const sline_t *l = s_lines + i;
    if (l->x1 != l->x2 && l->y1 != l->y2)
    {
      s_diag_count++;
      // Approximate how many cells a diagonal can cross. Very long
      // diagonals are expensive to compare even when few in number.
      diag_cost += 1 + (abs(l->x2-l->x1)+abs(l->y2-l->y1))/D64_BLOCK_SIZE;
    }
    // A malformed/outlying endpoint invalidates our endpoint proof.
    if (MIN(l->x1,l->x2)<s_minx || MAX(l->x1,l->x2)>s_maxx ||
        MIN(l->y1,l->y2)<s_miny || MAX(l->y1,l->y2)>s_maxy)
      s_endpoints_inside = FALSE;
    MarkOriginChange(xchange, l->x1, s_minx);
    MarkOriginChange(xchange, l->x2, s_minx);
    MarkOriginChange(ychange, l->y1, s_miny);
    MarkOriginChange(ychange, l->y2, s_miny);
  }

  axis_aligned = s_diag_count == 0 && s_endpoints_inside;
  for (i=1; i<SEARCH_RANGE; i++)
  {
    if (!xchange[i]) xgaps++;
    if (!ychange[i]) ygaps++;
  }
  // On heavily diagonal maps, probing every possible equivalence can cost
  // more than scoring each origin. The cheap short-diagonal path still
  // applies. Restrict pairwise proofs to predominantly orthogonal maps.
  if (s_diag_count && s_endpoints_inside &&
      ((s_diag_count <= 8 && diag_cost <= 16) ||
       diag_cost <= s_num/16))
    s_mixed_step = xgaps >= ygaps ? (xgaps ? 1 : 0) :
                                  (ygaps ? SEARCH_RANGE : 0);

  if (s_mixed_step)
  {
    int n = 0;
    s_diagonals = UtilCalloc(s_diag_count*sizeof(*s_diagonals));
    s_alternate = UtilCalloc(s_total*sizeof(*s_alternate));
    for (i=0; i<s_num; i++)
      if (s_lines[i].x1 != s_lines[i].x2 && s_lines[i].y1 != s_lines[i].y2)
        s_diagonals[n++] = s_lines[i];
  }

  for (i=0; i<SEARCH_RANGE; i++)
  {
    xrep[i] = i == 0 || !axis_aligned || xchange[i] ? i : xrep[i-1];
    yrep[i] = i == 0 || !axis_aligned || ychange[i] ? i : yrep[i-1];
  }

  s_work_count = 0;
  for (t=0; t<s_total; t++)
  {
    int x = t % SEARCH_RANGE, y = t / SEARCH_RANGE;
    // Do not inherit a valid score for an unrepresentable signed origin.
    if (s_minx - x < -32768 || s_miny - y < -32768)
    {
      representative[t] = -1;
      s_result[t] = -1;
      continue;
    }
    if (s_mixed_step)
    {
      // Compare only a direct predecessor, which is always representable
      // when this origin is. Its score may itself be shared.
      int xp = x && !xchange[x] ? t-1 : -1;
      int yp = y && !ychange[y] ? t-SEARCH_RANGE : -1;
      int first = s_mixed_step == 1 ? xp : yp;
      int second = s_mixed_step == 1 ? yp : xp;
      representative[t] = first >= 0 ? first : (second >= 0 ? second : t);
      s_alternate[t] = first >= 0 ? second : -1;
      s_trial_ids[s_work_count++] = t;
    }
    else
    {
      representative[t] = yrep[y] * SEARCH_RANGE + xrep[x];
      if (representative[t] == t)
        s_trial_ids[s_work_count++] = t;
    }
  }
}

static int SearchBlockmapOrigin(int rescue)
{
  int i, t, best, def;
  int started = 0;
  int *representative;

  s_rescue = rescue;
  s_num = 0;
  s_lines = UtilCalloc((num_linedefs + 1) * sizeof(sline_t));

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *L = LookupLinedef(i);

    if (L->zero_len || BlockLineIsOmitted(L))
      continue;

    s_lines[s_num].x1 = (int) L->start->x;
    s_lines[s_num].y1 = (int) L->start->y;
    s_lines[s_num].x2 = (int) L->end->x;
    s_lines[s_num].y2 = (int) L->end->y;
    s_lines[s_num].index = L->index;
    s_num++;
  }

  s_minx = block_map_bbox.minx;  s_maxx = block_map_bbox.maxx;
  s_miny = block_map_bbox.miny;  s_maxy = block_map_bbox.maxy;
  s_limit = cur_info->block_limit;

  s_total = SEARCH_RANGE * SEARCH_RANGE;
  s_result = UtilCalloc(s_total * sizeof(long));
  representative = UtilCalloc(s_total * sizeof(*representative));
  s_trial_ids = UtilCalloc(s_total * sizeof(*s_trial_ids));
  s_next = 0;
  s_representative = representative;
  PrepareOriginTrials(representative);

  DisplayTicker();

  RunWorkers(SearchWorker, NULL, s_work_count, FALSE);

  // Representatives always precede their dependent origins. Resolve
  // chains in ascending order, independent of worker scheduling.
  started = 0;
  for (t=0; t<s_total; t++)
    if (representative[t] >= 0 && representative[t] != t)
      s_result[t] = s_result[representative[t]];
    else if (representative[t] == t)
      started++;

  PrintVerbose("Blockmap: evaluated %d distinct origin candidates (of %d)\n",
      started, s_total);

  free(s_diagonals);
  free(s_alternate);
  s_diagonals = NULL;
  s_alternate = NULL;
  s_representative = NULL;

  UtilFree(representative);
  UtilFree(s_trial_ids);
  s_trial_ids = NULL;

  // pick the smallest; on a tie keep the usual origin, else the first found
  def = (block_map_bbox.miny & BLOCK_ORIGIN_MASK) * SEARCH_RANGE + (block_map_bbox.minx & BLOCK_ORIGIN_MASK);
  best = -1;

  for (t=0; t < s_total; t++)
  {
    if (s_result[t] < 0)
      continue;

    if (best < 0 || s_result[t] < s_result[best])
      best = t;
  }

  if (rescue && best >= 0 && s_result[def] == s_result[best])
    best = def;

  if (best >= 0 && (rescue || s_result[def] < 0 || s_result[best] < s_result[def]))
  {
    block_x = s_minx - (best % SEARCH_RANGE);
    block_y = s_miny - (best / SEARCH_RANGE);
    block_w = ((s_maxx - block_x) / D64_BLOCK_SIZE) + 1;
    block_h = ((s_maxy - block_y) / D64_BLOCK_SIZE) + 1;
    block_count = block_w * block_h;

    PrintVerbose("Blockmap origin search: (%d,%d) %dx%d, %ld words "
        "(usual origin: %ld)\n", block_x, block_y, block_w, block_h,
        s_result[best], s_result[def]);
  }

  UtilFree(s_result);
  UtilFree(s_lines);
  s_result = NULL;
  s_lines = NULL;
  s_rescue = FALSE;
  return best >= 0;
}

/* The BSP (including its root bounds) must still see the full authored
 * map. Only the final collision grid may be smaller. The default pass
 * is intentionally conservative: donor/receptor links alone do not prove
 * that a sector is inaccessible to gameplay. */
static void BoundsAdd(bbox_t *b, int x, int y)
{
  b->minx = MIN(b->minx, x); b->miny = MIN(b->miny, y);
  b->maxx = MAX(b->maxx, x); b->maxy = MAX(b->maxy, y);
}

static void BoundsAddLine(bbox_t *b, const linedef_t *l)
{
  BoundsAdd(b, (int)floor(MIN(l->start->x, l->end->x)),
               (int)floor(MIN(l->start->y, l->end->y)));
  BoundsAdd(b, (int)ceil(MAX(l->start->x, l->end->x)),
               (int)ceil(MAX(l->start->y, l->end->y)));
}

static boolean_g BoundsOverlap(const bbox_t *a, const bbox_t *b)
{
  return a->minx <= b->maxx && a->maxx >= b->minx &&
         a->miny <= b->maxy && a->maxy >= b->miny;
}

static void TrimDonorBlockmapBounds(void)
{
  const bbox_t empty = { SHRT_MAX, SHRT_MAX, SHRT_MIN, SHRT_MIN };
  bbox_t keep = empty, old = block_map_bbox;
  bbox_t *sectors;
  unsigned char *candidate;
  int *parent;
  int i, n = 0, removed = 0;
  int old_w = block_w, old_h = block_h;

  if (cur_info->no_block_rem)
    return;

  /* Require explicit authoring metadata on every control-sector line.
     Do not infer donor status from automatic line removal, nor from a
     sector tag, since either can also describe ordinary gameplay. */
  for (i=0; i<num_sectors; i++)
    if (EnhancedDonorOnly(i) && EnhancedBlind(i)) n++;
  if (!n) return;

  candidate = UtilCalloc(num_sectors * sizeof(*candidate));
  sectors = UtilCalloc(num_sectors * sizeof(*sectors));
  parent = UtilCalloc(num_sectors * sizeof(*parent));
  for (i=0; i<num_sectors; i++)
  {
    candidate[i] = EnhancedDonorOnly(i) && EnhancedBlind(i);
    sectors[i] = empty;
    parent[i] = i;
  }

  /* A connected group is eligible only as a whole. This permits paired
     wall-band donors, while keeping any donor joined to a playable room. */
  for (i=0; i<num_linedefs; i++)
  {
    linedef_t *l = LookupLinedef(i);
    int a = l->right && l->right->sector ? l->right->sector->index : -1;
    int b = l->left && l->left->sector ? l->left->sector->index : -1;
    if (a>=0 && b>=0 && !l->zero_len)
      parent[UtilComponentRoot(parent, a)] = UtilComponentRoot(parent, b);
  }
  for (i=0; i<num_sectors; i++)
    if (!candidate[i]) candidate[UtilComponentRoot(parent,i)] = 0;

  for (i=0; i<num_linedefs; i++)
  {
    linedef_t *l = LookupLinedef(i);
    int a = l->right && l->right->sector ? UtilComponentRoot(parent,l->right->sector->index) : -1;
    int b = l->left && l->left->sector ? UtilComponentRoot(parent,l->left->sector->index) : -1;
    if (l->zero_len) continue;

    /* A line still in the BLOCKMAP disqualifies the entire group.
       Native or enhanced No Blockmap is acceptable, but it must be
       an explicit exclusion. */
    if (!(l->texture_flags & LINEFLAG_NO_BLOCKMAP) &&
        !EnhancedNoBlockmap(l->source_index))
    {
      if (a>=0) candidate[a]=0;
      if (b>=0) candidate[b]=0;
    }
    if (a>=0) BoundsAddLine(&sectors[a], l);
    if (b>=0 && b!=a) BoundsAddLine(&sectors[b], l);
  }

  /* Keep all non-donor geometry, including disconnected playable rooms,
     collision-only lines and lines automatically dropped from BLOCKMAP. */
  for (i=0; i<num_linedefs; i++)
  {
    linedef_t *l = LookupLinedef(i);
    int a = l->right && l->right->sector ? UtilComponentRoot(parent,l->right->sector->index) : -1;
    int b = l->left && l->left->sector ? UtilComponentRoot(parent,l->left->sector->index) : -1;
    if (l->zero_len) continue;
    if ((a<0 || !candidate[a]) && (b<0 || !candidate[b]))
      BoundsAddLine(&keep, l);
  }

  /* A thing (including teleport destinations) in a detached control
     room is evidence it may be used by gameplay. Including ALL thing
     coordinates in the retained rectangle also handles unowned things.
     Out-of-map thing placement is not changed by this pass. */
  if (keep.minx > keep.maxx) goto done;
  for (i=0; i<num_things; i++)
  {
    thing_t *t = LookupThing(i);
    if (t->x < old.minx || t->x > old.maxx ||
        t->y < old.miny || t->y > old.maxy)
      goto done;
    BoundsAdd(&keep, t->x, t->y);
  }

  {
    bbox_t playable = keep;
    for (i=0; i<num_sectors; i++)
      if (candidate[i] && sectors[i].minx<=sectors[i].maxx)
      {
        if (BoundsOverlap(&playable, &sectors[i]))
        {
          BoundsAdd(&keep, sectors[i].minx, sectors[i].miny);
          BoundsAdd(&keep, sectors[i].maxx, sectors[i].maxy);
        }
        else removed++;
      }
  }

  if (!removed) goto done;

  /* Retain one extra block of breathing room towards removed geometry,
     but never enlarge the original map limits. */
  keep.minx = MAX(old.minx, keep.minx-D64_BLOCK_SIZE);
  keep.miny = MAX(old.miny, keep.miny-D64_BLOCK_SIZE);
  keep.maxx = MIN(old.maxx, keep.maxx+D64_BLOCK_SIZE);
  keep.maxy = MIN(old.maxy, keep.maxy+D64_BLOCK_SIZE);
  if (keep.minx==old.minx && keep.miny==old.miny &&
      keep.maxx==old.maxx && keep.maxy==old.maxy) goto done;

  block_map_bbox = keep;
  block_x = keep.minx - (keep.minx & BLOCK_ORIGIN_MASK);
  block_y = keep.miny - (keep.miny & BLOCK_ORIGIN_MASK);
  block_w = (keep.maxx - block_x)/D64_BLOCK_SIZE+1;
  block_h = (keep.maxy - block_y)/D64_BLOCK_SIZE+1;
  block_count = block_w * block_h;
  block_mid_x = (keep.minx+keep.maxx)/2;
  block_mid_y = (keep.miny+keep.maxy)/2;
  PrintVerbose("BLOCKMAP donor bounds: %dx%d -> %dx%d (%d detached donor groups)\n",
      old_w, old_h, block_w, block_h, removed);

done:
  UtilFree(parent);
  UtilFree(sectors);
  UtilFree(candidate);
}

// The original engine reads each pointer as a signed short. A list may
// extend beyond the signed limit; only the starting offset has to fit.
static int MaxBlockOffset(void)
{
  int i, max = 0;
  if (block_overflowed) return BLOCK_WORD_MAX + 1;
  for (i=0; i<block_count; i++)
    if (block_ptrs[i] > max) max = block_ptrs[i];
  return max;
}

//
// PutBlockmap
//
void PutBlockmap(void)
{
  int search_origins, max_offset;
  block_overflowed = FALSE;

  TrimDonorBlockmapBounds();

  // truncate blockmap if too large.  We're limiting the number of
  // blocks to around 16000 (user changeable), this leaves about 48K
  // of shorts for the actual line lists.
 
  if (block_count > cur_info->block_limit)
    TruncateBlockmap();

  // initial phase: create internal blockmap containing the index of
  // all lines in each block.
  
  if (cur_info->comp_edge && ! cur_info->no_block_rem)
  {
    PrepareStepSafety();
    PrepareHangSafety();
  }

  // Keep the established origin objective for ordinary maps.
  search_origins = !cur_info->no_origin_search && !cur_info->fast &&
      block_count <= cur_info->block_limit && num_linedefs > 0;
  if (search_origins)
    SearchBlockmapOrigin(FALSE);

  CreateBlockmap();
  CompressBlockmap();

  // Only if the actual packing cannot be read by the original engine,
  // rerun the exhaustive origin search with exact signed-aware scoring.
  // Keep the old unsigned output (or empty overflow result) if no signed
  // packing exists. Respect -xo / -fast and use the same collision rules.
  max_offset = MaxBlockOffset();
  if (search_origins && max_offset > BLOCK_SIGNED_MAX)
  {
    int old_x = block_x, old_y = block_y, old_w = block_w, old_h = block_h;
    int old_count = block_count;
    PrintVerbose("Blockmap: searching for signed-compatible offsets\n");
    if (SearchBlockmapOrigin(TRUE))
    {
      int new_x = block_x, new_y = block_y, new_w = block_w, new_h = block_h;
      // Free the old lists using their allocation's original cell count.
      block_count = old_count;
      FreeBlockmap();
      block_x = new_x; block_y = new_y;
      block_w = new_w; block_h = new_h;
      block_count = new_w * new_h;
      block_overflowed = FALSE;
      CreateBlockmap();
      CompressBlockmap();
      max_offset = MaxBlockOffset();
      if (max_offset > BLOCK_SIGNED_MAX)
      {
        // Never replace the established fallback with an unverified
        // alternative if the estimated and actual packings disagree.
        PrintVerbose("Blockmap: signed score disagreed with actual packing; restoring original grid\n");
        FreeBlockmap();
        block_x = old_x; block_y = old_y;
        block_w = old_w; block_h = old_h; block_count = old_count;
        block_overflowed = FALSE;
        CreateBlockmap();
        CompressBlockmap();
        max_offset = MaxBlockOffset();
      }
    }
  }

  if (block_keep)
  {
    UtilFree(block_keep);
    block_keep = NULL;
  }

  if (max_offset > BLOCK_SIGNED_MAX)
  {
    MarkSoftFailure(LIMIT_BLOCKMAP);
    if (!block_overflowed)
      PrintWarn("BLOCKMAP offset %d exceeds the original Doom 64 limit (%d words); "
          "retaining the unsigned blockmap\n", max_offset, BLOCK_SIGNED_MAX);
  }

  // final phase: write it out in the correct format

  WriteBlockmap();

  if (block_overflowed)
    PrintVerbose("Blockmap overflowed (lump will be empty)\n");
  else
    PrintVerbose("Completed blockmap, size %dx%d (compression: %d%%)\n",
        block_w, block_h, block_compression);

  FreeBlockmap();
}

