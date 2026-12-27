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
#include "reject.h"
#include <pthread.h>
#include "level.h"
#include "false_surface.h"
#include "node.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"


#define DEBUG_BLOCKMAP  0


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

#define DUMMY_DUP  0xFFFF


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

static int StepFind(int *parent, int i)
{
  while (parent[i] != i)
  {
    parent[i] = parent[parent[i]];
    i = parent[i];
  }
  return i;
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

      parent[StepFind(parent, a)] = StepFind(parent, b);
    }

    for (j=0; j < n; j++)
    {
      linedef_t *L = LookupLinedef(sec_lines[s][j] >> 1);
      int a = L->start->index;

      comp[j] = (a >= 0 && a < num_vertices) ? StepFind(parent, a) : -1;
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
    return ((L->specials[1] & LINEFLAG_NO_BLOCKMAP) ||
            EnhancedNoBlockmap(L->source_index)) ? 1 : 0;

  if (cur_info->no_block_rem)
    return 0;

  if((L->flags & LINEFLAG_HIDE_AUTOMAP) && (L->flags & LINEFLAG_SHOW_AUTOMAP)) return 1; //dma: if both "show" and "hide" (on automap), then skip this line.

  if((L->specials[1] & LINEFLAG_NO_BLOCKMAP) || EnhancedNoBlockmap(L->source_index)) return 1; //immorpher: unused flag to hide line from blockmap

  if ((L->flags & LINEFLAG_TWO_SIDED) && (L->tag == 0) && (L->specials[2] == 0) && (L->specials[3] == 0) && !(L->flags & LINEFLAG_IMPASSABLE) && !(L->flags & LINEFLAG_BLOCK_MONSTERS) && !(L->flags & LINEFLAG_BLOCK_PROJ) && !(L->specials[1] & LINEFLAG_BLOCK_PLAYER)) //immorpher: does the line have the right properties to be considered to be automatically excluded?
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
  double b = x1 + (miny + 127.0 + 5.0 - y1) * slope;
  int lo = (int)floor((MIN(a, b) - 5.0 - ox) / 128.0);
  int hi = (int)floor((MAX(a, b) + 5.0 - ox) / 128.0);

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

  int bx1 = (MIN(x1,x2) - block_x) / 128;
  int by1 = (MIN(y1,y2) - block_y) / 128;
  int bx2 = (MAX(x1,x2) - block_x) / 128;
  int by2 = (MAX(y1,y2) - block_y) / 128;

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

  // Handle diagonals by walking narrow row spans, not the full rectangle.
  {
    double slope = (double)(x2 - x1) / (y2 - y1);
    for (by=by1; by <= by2; by++)
    {
      int first, last;
      int miny = block_y + by * 128;
      DiagonalRowSpan(block_x, miny, x1, y1, slope, bx1, bx2, &first, &last);
      for (bx=first; bx <= last; bx++)
      {
        int minx = block_x + bx * 128;
        if (CheckLinedefInsideBox(minx, miny, minx + 127, miny + 127,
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

// Inspired by ZokumBSP and VigilantBSP subset compression, but ONLY exact ordered suffixes
// are shared. Doom 64 has no dummy list header, so an offset into the tail
// reads exactly the same linedefs in exactly the same order until -1.
// Do not change the origin search objective in this pass: keep the legacy
// chosen grid, then pack its lists more tightly. If extra sharing would put
// a pointer outside the original engine's signed range, use legacy packing.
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

  if (cur_offset > 65535)
    goto fallback;

  for (i=0; i<block_count; i++)
  {
    int root = owner[i];
    if (root < 0)
      offsets[i] = 4 + block_count;
    else if (root != i)
      offsets[i] = offsets[root] +
        block_lines[root][BK_NUM] - block_lines[i][BK_NUM];
    if (offsets[i] > 32767)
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

  if (cur_offset > 65535)
  {
    MarkSoftFailure(LIMIT_BLOCKMAP);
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

  uint16_g m_neg1 = 0xFFFF;
  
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
  block_x = block_mid_x - block_w * 64;
  block_y = block_mid_y - block_h * 64;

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

  block_x = map_bbox.minx - (map_bbox.minx & 0x7);
  block_y = map_bbox.miny - (map_bbox.miny & 0x7);

  block_w = ((map_bbox.maxx - block_x) / 128) + 1;
  block_h = ((map_bbox.maxy - block_y) / 128) + 1;
  block_count = block_w * block_h;

}


/* ----- blockmap origin search ------------------------------------- */

// The size of the compressed blockmap depends on where the 128 unit grid
// starts.  Every origin from (minx-127, miny-127) up to (minx, miny) is
// tried (16384 of them) and the one giving the smallest lump is used.  Each
// trial builds the block lists in private memory and only counts the bytes
// the compressed lump would take (header, offsets, one null list and every
// distinct list once). Keep this legacy score to preserve the chosen origin;
// exact suffix sharing is applied only after the search. Trials are shared out over
// threads.  The chosen origin does not depend on the number of threads.

#define SEARCH_RANGE  128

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

typedef struct
{
  int *pb;               // (block, line) pairs in line order
  int *pl;
  int pcap;

  int *cnt;              // per block count / start of its list
  int *start;
  uint16_g *flat;
  int *table;            // hash table of block numbers
  int ccap;              // capacity of cnt / start / table
  int tcap;
}
sctx_t;

static void SearchEmit(sctx_t *c, int *n, int blk, int line)
{
  if (*n == c->pcap)
  {
    c->pcap = c->pcap ? c->pcap * 2 : 4096;
    c->pb = UtilRealloc(c->pb, c->pcap * sizeof(int));
    c->pl = UtilRealloc(c->pl, c->pcap * sizeof(int));
  }
  c->pb[*n] = blk;
  c->pl[*n] = line;
  (*n)++;
}

// size of the compressed lump for one origin, or -1 when it does not fit
static long SearchTrial(sctx_t *c, int ox, int oy)
{
  int w = ((s_maxx - ox) / 128) + 1;
  int h = ((s_maxy - oy) / 128) + 1;
  int count = w * h;
  int n = 0;
  int i, j, tmask;
  long size;

  if (count > s_limit)
    return -1;

  if (count > c->ccap)
  {
    int tc = 16;
    while (tc < count * 2) tc *= 2;
    c->ccap = count;
    c->tcap = tc;
    c->cnt   = UtilRealloc(c->cnt,   count * sizeof(int));
    c->start = UtilRealloc(c->start, (count + 1) * sizeof(int));
    c->table = UtilRealloc(c->table, tc * sizeof(int));
  }

  for (i=0; i < s_num; i++)
  {
    const sline_t *L = &s_lines[i];

    int bx1 = (MIN(L->x1, L->x2) - ox) / 128;
    int by1 = (MIN(L->y1, L->y2) - oy) / 128;
    int bx2 = (MAX(L->x1, L->x2) - ox) / 128;
    int by2 = (MAX(L->y1, L->y2) - oy) / 128;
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
        SearchEmit(c, &n, by1 * w + bx, L->index);
      continue;
    }

    if (bx1 == bx2)
    {
      for (by=by1; by <= by2; by++)
        SearchEmit(c, &n, by * w + bx1, L->index);
      continue;
    }

    {
      double slope = (double)(L->x2 - L->x1) / (L->y2 - L->y1);
      for (by=by1; by <= by2; by++)
      {
        int first, last;
        int miny = oy + by * 128;
        DiagonalRowSpan(ox, miny, L->x1, L->y1, slope, bx1, bx2, &first, &last);
        for (bx=first; bx <= last; bx++)
        {
          int minx = ox + bx * 128;
          if (CheckLinedefInsideBox(minx, miny, minx + 127, miny + 127,
                L->x1, L->y1, L->x2, L->y2))
            SearchEmit(c, &n, by * w + bx, L->index);
        }
      }
    }
  }

  // counting sort into one flat array (keeps the lines in order)
  memset(c->cnt, 0, count * sizeof(int));
  for (i=0; i < n; i++)
    c->cnt[c->pb[i]]++;

  c->flat = UtilRealloc(c->flat, (n + 1) * sizeof(uint16_g));

  j = 0;
  for (i=0; i < count; i++)
  {
    c->start[i] = j;
    j += c->cnt[i];
  }
  c->start[count] = j;

  // reuse cnt as a fill position
  for (i=0; i < count; i++)
    c->cnt[i] = c->start[i];

  for (i=0; i < n; i++)
    c->flat[c->cnt[c->pb[i]]++] = (uint16_g) c->pl[i];

  // count distinct non-empty lists
  tmask = c->tcap - 1;
  for (i=0; i < c->tcap; i++)
    c->table[i] = -1;

  size = 4 + count + 1;

  for (i=0; i < count; i++)
  {
    int len = c->start[i+1] - c->start[i];
    const uint16_g *a = c->flat + c->start[i];
    unsigned int hsh = 2166136261u ^ (unsigned int) len;
    int slot;

    if (len == 0)
      continue;

    for (j=0; j < len; j++)
      hsh = (hsh ^ a[j]) * 16777619u;

    slot = (int) (hsh & tmask);

    for (;;)
    {
      int other = c->table[slot];

      if (other < 0)
      {
        c->table[slot] = i;
        size += len + 1;
        break;
      }

      if (c->start[other+1] - c->start[other] == len &&
          memcmp(c->flat + c->start[other], a, len * sizeof(uint16_g)) == 0)
        break;   // duplicate

      slot = (slot + 1) & tmask;
    }
  }

  if (size > 65535)
    return -1;

  return size;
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
    s_result[t] = SearchTrial(&c, ox, oy);
  }

  // A thread that starts after the others have already taken every trial
  // (typical for small maps on machines with many cores) never allocates
  // anything, so these can still be NULL.  UtilFree() treats NULL as an
  // internal error, so use plain free() here, which accepts NULL.
  free(c.pb);   free(c.pl);
  free(c.cnt);  free(c.start);
  free(c.flat); free(c.table);

  return NULL;
}

// After studying VigilantBSP's origin search, use an exact equivalence:
// with only axis-aligned included lines, two origins give identical
// block-list contents whenever every endpoint's cell index and the grid
// dimensions are identical. Skip repeated trials, not possible origins:
// their scores are copied back before the original tie-breaking scan.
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
  int i, t, axis_aligned = TRUE;

  MarkOriginChange(xchange, s_maxx, s_minx);
  MarkOriginChange(ychange, s_maxy, s_miny);

  for (i=0; i<s_num; i++)
  {
    const sline_t *l = s_lines + i;
    if (l->x1 != l->x2 && l->y1 != l->y2)
    {
      axis_aligned = FALSE;
      break;
    }
    MarkOriginChange(xchange, l->x1, s_minx);
    MarkOriginChange(xchange, l->x2, s_minx);
    MarkOriginChange(ychange, l->y1, s_miny);
    MarkOriginChange(ychange, l->y2, s_miny);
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
    representative[t] = yrep[y] * SEARCH_RANGE + xrep[x];
    if (representative[t] == t)
      s_trial_ids[s_work_count++] = t;
  }
}

static void SearchBlockmapOrigin(void)
{
  int i, t, best, def;
  int num_threads, started = 0;
  int *representative;
  pthread_t threads[64];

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
  PrepareOriginTrials(representative);

  DisplayTicker();

  num_threads = DefaultThreads();
  if (num_threads > 64) num_threads = 64;
  if (num_threads > s_work_count) num_threads = s_work_count;

  for (t=1; t < num_threads; t++)
  {
    if (pthread_create(&threads[started], NULL, SearchWorker, NULL) != 0)
      break;
    started++;
  }

  SearchWorker(NULL);

  for (t=0; t < started; t++)
    pthread_join(threads[t], NULL);

  for (t=0; t<s_total; t++)
    if (representative[t] >= 0 && representative[t] != t)
      s_result[t] = s_result[representative[t]];

  PrintVerbose("Blockmap: evaluated %d distinct origin candidates (of %d)\n",
      s_work_count, s_total);

  UtilFree(representative);
  UtilFree(s_trial_ids);
  s_trial_ids = NULL;

  // pick the smallest; on a tie keep the usual origin, else the first found
  def = (block_map_bbox.miny & 7) * SEARCH_RANGE + (block_map_bbox.minx & 7);
  best = -1;

  for (t=0; t < s_total; t++)
  {
    if (s_result[t] < 0)
      continue;

    if (best < 0 || s_result[t] < s_result[best])
      best = t;
  }

  if (best >= 0 && (s_result[def] < 0 || s_result[best] < s_result[def]))
  {
    block_x = s_minx - (best % SEARCH_RANGE);
    block_y = s_miny - (best / SEARCH_RANGE);
    block_w = ((s_maxx - block_x) / 128) + 1;
    block_h = ((s_maxy - block_y) / 128) + 1;
    block_count = block_w * block_h;

    PrintVerbose("Blockmap origin search: (%d,%d) %dx%d, %ld words "
        "(usual origin: %ld)\n", block_x, block_y, block_w, block_h,
        s_result[best], s_result[def]);
  }

  UtilFree(s_result);
  UtilFree(s_lines);
  s_result = NULL;
  s_lines = NULL;
}

//
// PutBlockmap
//
void PutBlockmap(void)
{
  block_overflowed = FALSE;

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

  // look for the grid origin that gives the smallest lump
  if (! cur_info->no_origin_search && ! cur_info->fast &&
      block_count <= cur_info->block_limit && num_linedefs > 0)
    SearchBlockmapOrigin();

  CreateBlockmap();

  if (block_keep)
  {
    UtilFree(block_keep);
    block_keep = NULL;
  }

  // -AJA- second phase: compress the blockmap.  We do this by sorting
  //       the blocks, which is a typical way to detect duplicates in
  //       a large list.

  CompressBlockmap();
 
  // final phase: write it out in the correct format

  WriteBlockmap();

  if (block_overflowed)
    PrintVerbose("Blockmap overflowed (lump will be empty)\n");
  else
    PrintVerbose("Completed blockmap, size %dx%d (compression: %d%%)\n",
        block_w, block_h, block_compression);

  FreeBlockmap();
}

