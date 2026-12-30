//------------------------------------------------------------------------
// SEG : Choose the best Seg to use for a node line.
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
//
// To be able to divide the nodes down, this routine must decide which
// is the best Seg to use as a nodeline. It does this by selecting the
// line with least splits and has least difference of Segs on either
// side of it.
//
// Credit to Raphael Quinet and DEU, this routine is a copy of the
// nodeline picker used in DEU5beta. I am using this method because
// the method I originally used was not so good.
//
// Rewritten by Lee Killough to significantly improve performance,
// while not affecting results one bit in >99% of cases (some tiny
// differences due to roundoff error may occur, but they are
// insignificant).
//
// Rewritten again by Andrew Apted (-AJA-), 1999-2000.
//

#include "system.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <assert.h>

#include "analyze.h"
#include "blockmap.h"
#include "level.h"
#include "node.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"


#define PRECIOUS_MULTIPLY  100

// ---------------------------------------------------------------------
// Partition cost presets (BSP64 Enhanced).
//
// glBSP's partition cost (tuned for software renderers, where the number
// of splits, slime trails, etc. matter most) is rather generous with seg
// splits.  Doom 64 stores a lot of data per seg / vertex / leaf, so the
// best trade-off for *lump size* is to hate splits much more.  Which
// weights win depends on the map, so BuildLevel() builds the tree with a
// handful of presets and keeps whichever gives the smallest lumps
// (see glbsp.c).  Preset 0 is the classic glBSP cost.
// ---------------------------------------------------------------------

typedef struct cost_preset_s
{
  double split;     // cost per seg split
  double balance;   // per real seg of left/right imbalance
  double mini;      // per miniseg of left/right imbalance
  double near_r;    // near miss on the right side
  double near_l;    // near miss on the left side
  double iffy;      // split very close to a seg end
  double diag;      // surcharge for non axis-aligned partitions
  int    factor;    // multiplies split / near miss / iffy costs
  double frag;      // per sector which ends up with segs on both sides
}
cost_preset_t;

static const cost_preset_t cost_presets[NUM_COST_PRESETS] =
{
  {  100.0,   100.0,   50.0, 100.0,  70.0, 140.0, 25.0, 0, 0.0 },  // glBSP (factor from -c)

  // The trial presets, best all-round one first.  They were found with an
  // evolutionary search for the smallest lumps over a range of maps (small
  // and very large), then the two variants were picked as the pair that
  // most often beats the first one on a particular map.  The "frag" weight
  // charges every sector which the partition cuts in two (see FragCount).
  { 2893.2,   292.8,  234.7,   3.4,   0.8,   5.2,  3.7, 15,  5511.9 },
  { 2893.2,   292.8,  234.7,   3.4,   0.8,   5.2,  3.7, 15, 10000.0 },
  { 2893.2,   500.0,  234.7,   3.4,   0.8,   5.2,  3.7, 15,  5511.9 },

  // the previous best all-round preset (no sector term): a safety net, so
  // that small maps are never larger than they used to be
  { 6660.9,   249.7,   72.2,  16.9,   8.3,  32.4, 70.7, 15,     0.0 }
};

static cost_preset_t cur_cost;
static double miniseg_split_weight;

void SetCostPreset(int index)
{
  cur_cost = cost_presets[index];

  // Real segs are exported to SEGS; minisegs only close leaf polygons.
  // Experiment only on large ordinary maps (which normally use a
  // single optimized preset). Keep the existing small-map trials,
  // classic, N64 and ENHANCED partition choices intact.
  miniseg_split_weight = (index == 1 && num_linedefs > 4000 &&
      !cur_info->n64 && !FindLevelLump("ENHANCED")) ? 0.5 : 1.0;

#ifdef BSP_TUNING
  // development aid: BSP_P="split,balance,mini,near_r,near_l,iffy,diag,factor,frag"
  // overrides preset 1 (used by the tools which tune the presets)
  if (index == 1 && getenv("BSP_P"))
  {
    double v[9];

    if (sscanf(getenv("BSP_P"), "%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf",
        &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 9)
    {
      cur_cost.split = v[0];  cur_cost.balance = v[1];  cur_cost.mini = v[2];
      cur_cost.near_r = v[3]; cur_cost.near_l = v[4];   cur_cost.iffy = v[5];
      cur_cost.diag = v[6];   cur_cost.factor = (int) v[7];
      cur_cost.frag = v[8];
    }
  }
#endif

  if (index == 0 || cur_cost.factor <= 0)
    cur_cost.factor = cur_info->factor;
}

#define ADD_COST(v)  \
  do {  \
    double t_ = (double) info->cost + (double) (v);  \
    info->cost = (t_ > 2000000000.0) ? 2000000000 : (int) t_;  \
  } while (0)

#define SEG_FAST_THRESHHOLD  200


#define DEBUG_PICKNODE  0
#define DEBUG_SPLIT     0
#define DEBUG_CUTLIST   0


typedef struct eval_info_s
{
  int cost;
  int splits;
  int iffy;
  int near_miss;

  int real_left;
  int real_right;
  int mini_left;
  int mini_right;
}
eval_info_t;


static intersection_t *quick_alloc_cuts = NULL;


//
// NewIntersection
//
static intersection_t *NewIntersection(void)
{
  intersection_t *cut;

  if (quick_alloc_cuts)
  {
    cut = quick_alloc_cuts;
    quick_alloc_cuts = cut->next;
  }
  else
  {
    cut = UtilCalloc(sizeof(intersection_t));
  }

  return cut;
}

//
// FreeQuickAllocCuts
//
void FreeQuickAllocCuts(void)
{
  while (quick_alloc_cuts)
  {
    intersection_t *cut = quick_alloc_cuts;
    quick_alloc_cuts = cut->next;

    UtilFree(cut);
  }
}


//
// RecomputeSeg
//
// Fill in the fields 'angle', 'len', 'pdx', 'pdy', etc...
//
void RecomputeSeg(seg_t *seg)
{
  seg->psx = seg->start->x;
  seg->psy = seg->start->y;
  seg->pex = seg->end->x;
  seg->pey = seg->end->y;
  seg->pdx = seg->pex - seg->psx;
  seg->pdy = seg->pey - seg->psy;
  
  seg->p_length = UtilComputeDist(seg->pdx, seg->pdy);
  seg->p_angle  = UtilComputeAngle(seg->pdx, seg->pdy);

  if (seg->p_length <= 0)
    InternalError("Seg %p has zero p_length.", seg);

  seg->p_perp =  seg->psy * seg->pdx - seg->psx * seg->pdy;
  seg->p_para = -seg->psx * seg->pdx - seg->psy * seg->pdy;
}


//
// SplitSeg
//
// -AJA- Splits the given seg at the point (x,y).  The new seg is
//       returned.  The old seg is shortened (the original start
//       vertex is unchanged), whereas the new seg becomes the cut-off
//       tail (keeping the original end vertex).
//
//       If the seg has a partner, than that partner is also split.
//       NOTE WELL: the new piece of the partner seg is inserted into
//       the same list as the partner seg (and after it) -- thus ALL
//       segs (except the one we are currently splitting) must exist
//       on a singly-linked list somewhere. 
//
// Note: we must update the count values of any superblock that
//       contains the seg (and/or partner), so that future processing
//       is not fucked up by incorrect counts.
//
static seg_t *SplitSeg(seg_t *old_seg, float_g x, float_g y)
{
  seg_t *new_seg;
  vertex_t *new_vert;

# if DEBUG_SPLIT
  if (old_seg->linedef)
    PrintDebug("Splitting Linedef %d (%p) at (%1.1f,%1.1f)\n",
        old_seg->linedef->index, old_seg, x, y);
  else
    PrintDebug("Splitting Miniseg %p at (%1.1f,%1.1f)\n", old_seg, x, y);
# endif

  // update superblock, if needed
  if (old_seg->block)
    SplitSegInSuper(old_seg->block, old_seg);

  new_vert = NewVertexFromSplitSeg(old_seg, x, y);
  new_seg  = NewSeg();

  // copy seg info
  new_seg[0] = old_seg[0];
  new_seg->next = NULL;

  old_seg->end = new_vert;
  RecomputeSeg(old_seg);

  new_seg->start = new_vert;
  RecomputeSeg(new_seg);

# if DEBUG_SPLIT
  PrintDebug("Splitting Vertex is %04X at (%1.1f,%1.1f)\n",
      new_vert->index, new_vert->x, new_vert->y);
# endif

  // handle partners

  if (old_seg->partner)
  {
#   if DEBUG_SPLIT
    PrintDebug("Splitting Partner %p\n", old_seg->partner);
#   endif

    // update superblock, if needed
    if (old_seg->partner->block)
      SplitSegInSuper(old_seg->partner->block, old_seg->partner);

    new_seg->partner = NewSeg();

    // copy seg info
    new_seg->partner[0] = old_seg->partner[0];

    // IMPORTANT: keep partner relationship valid.
    new_seg->partner->partner = new_seg;

    old_seg->partner->start = new_vert;
    RecomputeSeg(old_seg->partner);

    new_seg->partner->end = new_vert;
    RecomputeSeg(new_seg->partner);

    // link it into list
    old_seg->partner->next = new_seg->partner;
  }

  return new_seg;
}


//
// ComputeIntersection
//
// -AJA- In the quest for slime-trail annihilation :->, this routine
//       calculates the intersection location between the current seg
//       and the partitioning seg, and takes advantage of some common
//       situations like horizontal/vertical lines.
//
static INLINE_G void ComputeIntersection(seg_t *cur, seg_t *part,
  float_g perp_c, float_g perp_d, float_g *x, float_g *y)
{
  double ds;

  // horizontal partition against vertical seg
  if (part->pdy == 0 && cur->pdx == 0)
  {
    *x = cur->psx;
    *y = part->psy;
    return;
  }
  
  // vertical partition against horizontal seg
  if (part->pdx == 0 && cur->pdy == 0)
  {
    *x = part->psx;
    *y = cur->psy;
    return;
  }
  
  // 0 = start, 1 = end
  ds = perp_c / (perp_c - perp_d);

  if (cur->pdx == 0)
    *x = cur->psx;
  else
    *x = cur->psx + (cur->pdx * ds);

  if (cur->pdy == 0)
    *y = cur->psy;
  else
    *y = cur->psy + (cur->pdy * ds);
}


//
// AddIntersection
//
typedef struct
{
  intersection_t *head, *tail;
} cut_builder_t;

static void AddIntersection(cut_builder_t *cuts,
    vertex_t *vert, seg_t *part, boolean_g self_ref)
{
  intersection_t *cut;

  // The old scan compared vertex pointers, not coordinates. Preserve
  // that identity and the first encounter's sector / self-ref information.
  if (vert->cut_seen)
    return;
  vert->cut_seen = TRUE;

  cut = NewIntersection();
  cut->vertex = vert;
  cut->along_dist = UtilParallelDist(part, vert->x, vert->y);
  cut->self_ref = self_ref;
  cut->before = VertexCheckOpen(vert, -part->pdx, -part->pdy);
  cut->after = VertexCheckOpen(vert, part->pdx, part->pdy);

  cut->next = NULL;
  cut->prev = cuts->tail;
  if (cuts->tail)
    cuts->tail->next = cut;
  else
    cuts->head = cut;
  cuts->tail = cut;
}

// Inspired by ZDBSP's ordered intersection events. Stable merge sort:
// equality keeps the original encounter order, just
// like the old insertion sort. AddMinisegs still performs all its original
// near/coincident intersection merging and sector checks.
static intersection_t *SortCuts(intersection_t *head)
{
  intersection_t *slow, *fast, *a, *b, *tail = NULL, *result = NULL;
  if (!head || !head->next)
    return head;

  slow = head;
  fast = head->next;
  while (fast && fast->next)
  {
    slow = slow->next;
    fast = fast->next->next;
  }
  b = slow->next;
  slow->next = NULL;
  a = SortCuts(head);
  b = SortCuts(b);

  while (a || b)
  {
    intersection_t *next;
    if (!b || (a && !(b->along_dist < a->along_dist)))
    {
      next = a;
      a = a->next;
    }
    else
    {
      next = b;
      b = b->next;
    }
    next->prev = tail;
    if (tail)
      tail->next = next;
    else
      result = next;
    tail = next;
  }
  tail->next = NULL;
  return result;
}


//
// EvalPartitionWorker
//
// Returns TRUE if a "bad seg" was found early.
//
static int EvalPartitionWorker(superblock_t *seg_list, seg_t *part, 
    int best_cost, eval_info_t *info)
{
  seg_t *check;

  float_g qnty;
  float_g a, b, fa, fb;

  int num;
  int factor = cur_cost.factor;

  // -AJA- this is the heart of my superblock idea, it tests the
  //       _whole_ block against the partition line to quickly handle
  //       all the segs within it at once.  Only when the partition
  //       line intercepts the box do we need to go deeper into it.

  num = BoxOnLineSide(seg_list, part);

  if (num < 0)
  {
    // LEFT

    info->real_left += seg_list->real_num;
    info->mini_left += seg_list->mini_num;

    return FALSE;
  }
  else if (num > 0)
  {
    // RIGHT

    info->real_right += seg_list->real_num;
    info->mini_right += seg_list->mini_num;
    
    return FALSE;
  }

# define ADD_LEFT()  \
      do {  \
        if (check->linedef) info->real_left += 1;  \
        else                info->mini_left += 1;  \
      } while (0)

# define ADD_RIGHT()  \
      do {  \
        if (check->linedef) info->real_right += 1;  \
        else                info->mini_right += 1;  \
      } while (0)

  /* check partition against all Segs */

  for (check=seg_list->segs; check; check=check->next)
  { 
    // This is the heart of my pruning idea - it catches
    // bad segs early on. Killough

    if (info->cost > best_cost)
      return TRUE;

    /* get state of lines' relation to each other */
    if (check->source_line == part->source_line)
    {
      a = b = fa = fb = 0;
    }
    else
    {
      a = UtilPerpDist(part, check->psx, check->psy);
      b = UtilPerpDist(part, check->pex, check->pey);

      fa = fabs(a);
      fb = fabs(b);
    }

    /* check for being on the same line */
    if (fa <= DIST_EPSILON && fb <= DIST_EPSILON)
    {
      // this seg runs along the same line as the partition.  Check
      // whether it goes in the same direction or the opposite.

      if (check->pdx*part->pdx + check->pdy*part->pdy < 0)
      {
        ADD_LEFT();
      }
      else
      {
        ADD_RIGHT();
      }

      continue;
    }

    // -AJA- check for passing through a vertex.  Normally this is fine
    //       (even ideal), but the vertex could on a sector that we
    //       DONT want to split, and the normal linedef-based checks
    //       may fail to detect the sector being cut in half.  Thanks
    //       to Janis Legzdinsh for spotting this obscure bug.

    if (fa <= DIST_EPSILON || fb <= DIST_EPSILON)
    {
      if (check->linedef && check->linedef->is_precious)
        ADD_COST(0.4 * cur_cost.split * factor * PRECIOUS_MULTIPLY);
    }

    /* check for right side */
    if (a > -DIST_EPSILON && b > -DIST_EPSILON)
    {
      ADD_RIGHT();

      /* check for a near miss */
      if ((a >= IFFY_LEN && b >= IFFY_LEN) ||
          (a <= DIST_EPSILON && b >= IFFY_LEN) ||
          (b <= DIST_EPSILON && a >= IFFY_LEN))
      {
        continue;
      }
      
      info->near_miss++;

      // -AJA- near misses are bad, since they have the potential to
      //       cause really short minisegs to be created in future
      //       processing.  Thus the closer the near miss, the higher
      //       the cost.

      if (a <= DIST_EPSILON || b <= DIST_EPSILON)
        qnty = IFFY_LEN / MAX(a, b);
      else
        qnty = IFFY_LEN / MIN(a, b);

      ADD_COST(cur_cost.near_r * factor * (qnty * qnty - 1.0));
      continue;
    }

    /* check for left side */
    if (a < DIST_EPSILON && b < DIST_EPSILON)
    {
      ADD_LEFT();

      /* check for a near miss */
      if ((a <= -IFFY_LEN && b <= -IFFY_LEN) ||
          (a >= -DIST_EPSILON && b <= -IFFY_LEN) ||
          (b >= -DIST_EPSILON && a <= -IFFY_LEN))
      {
        continue;
      }

      info->near_miss++;

      // the closer the miss, the higher the cost (see note above)
      if (a >= -DIST_EPSILON || b >= -DIST_EPSILON)
        qnty = IFFY_LEN / -MIN(a, b);
      else
        qnty = IFFY_LEN / -MAX(a, b);

      ADD_COST(cur_cost.near_l * factor * (qnty * qnty - 1.0));
      continue;
    }

    // When we reach here, we have a and b non-zero and opposite sign,
    // hence this seg will be split by the partition line.

    info->splits++;

    // If the linedef associated with this seg has a tag >= 900, treat
    // it as precious; i.e. don't split it unless all other options
    // are exhausted. This is used to protect deep water and invisible
    // lifts/stairs from being messed up accidentally by splits.

    if (check->linedef && check->linedef->is_precious)
      ADD_COST(cur_cost.split * factor * PRECIOUS_MULTIPLY);
    else
      ADD_COST(cur_cost.split * factor * (check->linedef ? 1.0 : miniseg_split_weight));

    // -AJA- check if the split point is very close to one end, which
    //       is quite an undesirable situation (producing really short
    //       segs).  This is perhaps _one_ source of those darn slime
    //       trails.  Hence the name "IFFY segs", and a rather hefty
    //       surcharge :->.

    if (fa < IFFY_LEN || fb < IFFY_LEN)
    {
      info->iffy++;

      // the closer to the end, the higher the cost
      qnty = IFFY_LEN / MIN(fa, fb);
      ADD_COST(cur_cost.iffy * factor * (qnty * qnty - 1.0));
    }
  }

  /* handle sub-blocks recursively */

  for (num=0; num < 2; num++)
  {
    if (! seg_list->subs[num])
      continue;

    if (EvalPartitionWorker(seg_list->subs[num], part, best_cost, info))
      return TRUE;
  }

  /* no "bad seg" was found */
  return FALSE;
}

// ---------------------------------------------------------------------
// Sector fragmentation.  Every sector which has segs on both sides of
// the partition is cut in two, which needs at least one more subsector
// (and hence another node, SSECTORS entry and LEAFS list).  This is
// only measured for partitions which survived the cheap tests, as it
// has to look at every seg.
// ---------------------------------------------------------------------

static unsigned *frag_left = NULL;
static unsigned *frag_right = NULL;
static int frag_cap = 0;
static unsigned frag_stamp = 0;
static int frag_count;
static int frag_limit;
typedef struct
{
  const linedef_t *source;
  int sector;
  float_g sx, sy, ex, ey, dx, dy;
}
frag_seg_t;
static frag_seg_t *frag_segs;
static int frag_seg_cap, frag_seg_num;
static superblock_t *frag_root;

static void FragCollect(superblock_t *block)
{
  seg_t *c;
  int num;
  for (c=block->segs; c; c=c->next)
  {
    int i = c->sector ? c->sector->index : -1;
    frag_seg_t *f;
    if (i < 0 || i >= frag_cap) continue;
    f = &frag_segs[frag_seg_num++];
    f->sector = i;
    f->source = c->source_line;
    f->sx = c->psx; f->sy = c->psy; f->ex = c->pex; f->ey = c->pey;
    f->dx = c->pdx; f->dy = c->pdy;
  }
  for (num=0; num<2; num++)
    if (block->subs[num]) FragCollect(block->subs[num]);
}


static INLINE_G void FragMark(int i, int left, int right)
{
  if (left && frag_left[i] != frag_stamp)
  {
    frag_left[i] = frag_stamp;
    if (frag_right[i] == frag_stamp) frag_count++;
  }
  if (right && frag_right[i] != frag_stamp)
  {
    frag_right[i] = frag_stamp;
    if (frag_left[i] == frag_stamp) frag_count++;
  }
}

static void FragWorker(seg_t *part)
{
  int i;
  for (i=0; i<frag_seg_num && frag_count<frag_limit; i++)
  {
    frag_seg_t *c = frag_segs+i;
    float_g a, b;
    if (c->source == part->source_line)
      a = b = 0;
    else
    {
      a = UtilPerpDist(part, c->sx, c->sy);
      b = UtilPerpDist(part, c->ex, c->ey);
    }
    if (fabs(a) <= DIST_EPSILON && fabs(b) <= DIST_EPSILON)
    {
      if (c->dx*part->pdx + c->dy*part->pdy < 0)
        FragMark(c->sector, 1, 0);
      else
        FragMark(c->sector, 0, 1);
    }
    else if (a > -DIST_EPSILON && b > -DIST_EPSILON)
      FragMark(c->sector, 0, 1);
    else if (a < DIST_EPSILON && b < DIST_EPSILON)
      FragMark(c->sector, 1, 0);
    else
      FragMark(c->sector, 1, 1);
  }
}

static int FragCount(superblock_t *seg_list, seg_t *part, int limit)
{
  if (frag_cap < num_sectors)
  {
    frag_cap = num_sectors;

    frag_left  = (unsigned *) UtilRealloc(frag_left,  frag_cap * sizeof(unsigned));
    frag_right = (unsigned *) UtilRealloc(frag_right, frag_cap * sizeof(unsigned));

    memset(frag_left,  0, frag_cap * sizeof(unsigned));
    memset(frag_right, 0, frag_cap * sizeof(unsigned));

    frag_stamp = 0;
  }

  // A partition search does not alter the seg list. Snapshot its
  // geometry once, then scan contiguous records for each candidate.
  if (frag_root != seg_list)
  {
    int count = seg_list->real_num + seg_list->mini_num;
    if (frag_seg_cap < count)
    {
      frag_seg_cap = count;
      frag_segs = UtilRealloc(frag_segs, count * sizeof(*frag_segs));
    }
    frag_seg_num = 0;
    FragCollect(seg_list);
    frag_root = seg_list;
  }

  if (++frag_stamp == 0)
  {
    memset(frag_left, 0, frag_cap * sizeof(unsigned));
    memset(frag_right, 0, frag_cap * sizeof(unsigned));
    frag_stamp = 1;
  }
  frag_count = 0;
  frag_limit = limit;
  FragWorker(part);

  return frag_count;
}

//
// EvalPartition
//
// -AJA- Evaluate a partition seg & determine the cost, taking into
//       account the number of splits, difference between left &
//       right, and linedefs that are tagged 'precious'.
//
// Returns the computed cost, or a negative value if the seg should be
// skipped altogether.
//
static int EvalPartition(superblock_t *seg_list, seg_t *part, 
    int best_cost)
{
  eval_info_t info;

  /* initialise info structure */
  info.cost   = 0;
  info.splits = 0;
  info.iffy   = 0;
  info.near_miss  = 0;

  info.real_left  = 0;
  info.real_right = 0;
  info.mini_left  = 0;
  info.mini_right = 0;
  
  if (EvalPartitionWorker(seg_list, part, best_cost, &info))
    return -1;
  
  /* make sure there is at least one real seg on each side */
  if (info.real_left == 0 || info.real_right == 0)
  {
#   if DEBUG_PICKNODE
    PrintDebug("Eval : No real segs on %s%sside\n", 
        info.real_left  ? "" : "left ", 
        info.real_right ? "" : "right ");
#   endif

    return -1;
  }

  /* increase cost by the difference between left & right */
  {
    eval_info_t *pi = &info;
    double v = cur_cost.balance * abs(info.real_left - info.real_right);
    double t = (double) pi->cost + v;
    pi->cost = (t > 2000000000.0) ? 2000000000 : (int) t;
  }

  // -AJA- allow miniseg counts to affect the outcome, but only to a
  //       lesser degree than real segs.
  
  {
    eval_info_t *pi = &info;
    double v = cur_cost.mini * abs(info.mini_left - info.mini_right);
    double t = (double) pi->cost + v;
    pi->cost = (t > 2000000000.0) ? 2000000000 : (int) t;
  }

  // -AJA- Another little twist, here we show a slight preference for
  //       partition lines that lie either purely horizontally or
  //       purely vertically.
  
  if (part->pdx != 0 && part->pdy != 0)
    info.cost += (int) cur_cost.diag;

  if (cur_cost.frag > 0)
  {
    // Fragmentation is nonnegative. Once the current cost cannot beat
    // the incumbent, further sector tests cannot affect selection.
    int limit;
    double needed;
    double t;
    if (info.cost >= best_cost) return -1;
    needed = ((double)best_cost - info.cost) / cur_cost.frag;
    // Round conservatively upward: an extra fragment is harmless,
    // while stopping even one fragment early could change the winner.
    limit = best_cost > 2000000000 || needed >= INT_MAX-1
      ? INT_MAX : (int)ceil(needed)+1;
    t = (double) info.cost + cur_cost.frag * FragCount(seg_list, part, limit);
    info.cost = (t > 2000000000.0) ? 2000000000 : (int) t;
  }

# if DEBUG_PICKNODE
  PrintDebug("Eval %p: splits=%d iffy=%d near=%d left=%d+%d right=%d+%d "
      "cost=%d.%02d\n", part, info.splits, info.iffy, info.near_miss, 
      info.real_left, info.mini_left, info.real_right, info.mini_right, 
      info.cost / 100, info.cost % 100);
# endif
 
  return info.cost;
}


static void EvaluateFastWorker(superblock_t *seg_list,
    seg_t **best_H, seg_t **best_V, int mid_x, int mid_y)
{
  seg_t *part;
  int num;

for (part=seg_list->segs; part; part = part->next)
  {
    /* ignore minisegs as partition candidates */
    if (! part->linedef)
      continue;
    
    if (part->pdy == 0)
    {
      // horizontal seg
      if (! *best_H)
        *best_H = part;
      else
      {
        int old_dist = abs((int)(*best_H)->psy - mid_y);
        int new_dist = abs((int)(   part)->psy - mid_y);

        if (new_dist < old_dist)
          *best_H = part;
      }
    }
    else if (part->pdx == 0)
    {
      // vertical seg
      if (! *best_V)
        *best_V = part;
      else
      {
        int old_dist = abs((int)(*best_V)->psx - mid_x);
        int new_dist = abs((int)(   part)->psx - mid_x);

        if (new_dist < old_dist)
          *best_V = part;
      }
    }
  }

  /* handle sub-blocks recursively */

  for (num=0; num < 2; num++)
  {
    if (! seg_list->subs[num])
      continue;

    EvaluateFastWorker(seg_list->subs[num], best_H, best_V, mid_x, mid_y);
  }
}


static seg_t *FindFastSeg(superblock_t *seg_list, const bbox_t *bbox)
{
  seg_t *best_H = NULL;
  seg_t *best_V = NULL;

  int mid_x = (bbox->minx + bbox->maxx) / 2;
  int mid_y = (bbox->miny + bbox->maxy) / 2;

  EvaluateFastWorker(seg_list, &best_H, &best_V, mid_x, mid_y);

  int H_cost = -1;
  int V_cost = -1;

  if (best_H)
    H_cost = EvalPartition(seg_list, best_H, INT_MAX);

  if (best_V)
    V_cost = EvalPartition(seg_list, best_V, INT_MAX);

# if DEBUG_PICKNODE
  PrintDebug("FindFastSeg: best_H=%p (cost %d) | best_V=%p (cost %d)\n",
             best_H, H_cost, best_V, V_cost);
# endif

  if (H_cost < 0 && V_cost < 0)
    return NULL;

  if (H_cost < 0) return best_V;
  if (V_cost < 0) return best_H;

  return (V_cost < H_cost) ? best_V : best_H;
}


// ---------------------------------------------------------------------
// Candidate de-duplication.  Segs lying on the same line, pointing the
// same way, make exactly the same partition (the cost is identical), so
// only the first one met needs evaluating.  Maps drawn on a grid have
// many such segs, so this saves a lot of time.
// ---------------------------------------------------------------------

typedef struct line_key_s
{
  int a, b, d;
  int used;
}
line_key_t;

static line_key_t *line_table = NULL;
static int line_table_cap = 0;
static int line_table_mask = 0;

static void LineTableReset(int count)
{
  int cap = 64;

  while (cap < 2 * count)
    cap *= 2;

  if (cap > line_table_cap)
  {
    line_table = (line_key_t *) UtilRealloc(line_table, cap * sizeof(line_key_t));
    line_table_cap = cap;
  }

  line_table_mask = cap - 1;
  memset(line_table, 0, cap * sizeof(line_key_t));
}

// returns TRUE if a seg on the same line and direction was seen before
static int LineSeenBefore(const seg_t *part)
{
  double ux = part->pdx / part->p_length;
  double uy = part->pdy / part->p_length;
  double d  = part->psy * ux - part->psx * uy;

  int a = (int) floor(ux * 1000000.0 + 0.5);
  int b = (int) floor(uy * 1000000.0 + 0.5);
  int q = (int) floor(d * 64.0 + 0.5);

  unsigned h = ((unsigned) a * 73856093u) ^ ((unsigned) b * 19349663u) ^
               ((unsigned) q * 83492791u);
  int i = (int) (h & (unsigned) line_table_mask);

  for (;;)
  {
    line_key_t *e = line_table + i;

    if (! e->used)
    {
      e->used = 1;  e->a = a;  e->b = b;  e->d = q;
      return FALSE;
    }

    if (e->a == a && e->b == b && e->d == q)
      return TRUE;

    i = (i + 1) & line_table_mask;
  }
}

/* returns FALSE if cancelled */
static int PickNodeWorker(superblock_t *part_list, 
    superblock_t *seg_list, seg_t ** best, int *best_cost,
    int *progress, int prog_step)
{
  seg_t *part;

  int num;
  int cost;

  /* use each Seg as partition */
  for (part=part_list->segs; part; part = part->next)
  {
    if (cur_comms->cancelled)
      return FALSE;

#   if DEBUG_PICKNODE
    PrintDebug("PickNode:   %sSEG %p  sector=%d  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
      part->linedef ? "" : "MINI", part, 
      part->sector ? part->sector->index : -1,
      part->start->x, part->start->y, part->end->x, part->end->y);
#   endif

    /* something for the user to look at */
    (*progress) += 1;

    if ((*progress % prog_step) == 0)
    {
      cur_comms->build_pos++;
      DisplaySetBar(1, cur_comms->build_pos);
      DisplaySetBar(2, cur_comms->file_pos + cur_comms->build_pos / 100);
    }

    /* ignore minisegs as partition candidates */
    if (! part->linedef)
      continue;

    /* same line as an earlier candidate ?  (see above) */
    if (LineSeenBefore(part))
      continue;
    
    cost = EvalPartition(seg_list, part, *best_cost);

    /* seg unsuitable or too costly ? */
    if (cost < 0 || cost >= *best_cost)
      continue;

    /* we have a new better choice */
    (*best_cost) = cost;

    /* remember which Seg */
    (*best) = part;
  }

  DisplayTicker();

  /* recursively handle sub-blocks */

  for (num=0; num < 2; num++)
  {
    if (part_list->subs[num])
      PickNodeWorker(part_list->subs[num], seg_list, best, best_cost,
        progress, prog_step);
  }

  return TRUE;
}

//
// PickNode
//
// Find the best seg in the seg_list to use as a partition line.
//
seg_t *PickNode(superblock_t *seg_list, int depth, const bbox_t *bbox)
{
  seg_t *best=NULL;

  int best_cost=INT_MAX;

  int progress=0;
  int prog_step=1<<24;
  int build_step=0;

# if DEBUG_PICKNODE
  PrintDebug("PickNode: BEGUN (depth %d)\n", depth);
# endif

  /* compute info for showing progress */
  if (depth <= 6)
  {
    static int depth_counts[7] = { 248, 100, 30, 10, 6, 4, 2 };
    
    int total = seg_list->real_num + seg_list->mini_num;

    build_step = depth_counts[depth];
    prog_step = 1 + ((total - 1) / build_step);

    if (total / prog_step < build_step)
    {
      cur_comms->build_pos += build_step - total / prog_step;
      build_step = total / prog_step;

      DisplaySetBar(1, cur_comms->build_pos);
      DisplaySetBar(2, cur_comms->file_pos + cur_comms->build_pos / 100);
    }
  }

  frag_root = NULL;
  DisplayTicker();

  /* -AJA- another (optional) optimisation, when building just the GL
   *       nodes.  We assume that the original nodes are reasonably
   *       good choices, and re-use them as much as possible, saving
   *       *heaps* of time on really large levels.
   */
  if (cur_info->fast && seg_list->real_num >= SEG_FAST_THRESHHOLD)
  {


#   if DEBUG_PICKNODE
    PrintDebug("PickNode: Looking for Fast node...\n");
#   endif

    best = FindFastSeg(seg_list, bbox);

    if (best)
    {
      /* update progress */
      cur_comms->build_pos += build_step;
      DisplaySetBar(1, cur_comms->build_pos);
      DisplaySetBar(2, cur_comms->file_pos + cur_comms->build_pos / 100);

#     if DEBUG_PICKNODE
      PrintDebug("PickNode: Using Fast node (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
          best->start->x, best->start->y, best->end->x, best->end->y);
#     endif

      return best;
    }
  }


  LineTableReset(seg_list->real_num);

  if (FALSE == PickNodeWorker(seg_list, seg_list, &best, &best_cost, 
      &progress, prog_step))
  {
    /* hack here : BuildNodes will detect the cancellation */
    return NULL;
  }

# if DEBUG_PICKNODE
  if (! best)
  {
    PrintDebug("PickNode: NO BEST FOUND !\n");
  }
  else
  {
    PrintDebug("PickNode: Best has score %d.%02d  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n", 
      best_cost / 100, best_cost % 100, best->start->x, best->start->y,
      best->end->x, best->end->y);
  }
# endif

  /* all finished, return best Seg */
  return best;
}


//
// DivideOneSeg
//
// Apply the partition line to the given seg, taking the necessary
// action (moving it into either the left list, right list, or
// splitting it).
//
// -AJA- I have rewritten this routine based on the EvalPartition
//       routine above (which I've also reworked, heavily).  I think
//       it is important that both these routines follow the exact
//       same logic when determining which segs should go left, right
//       or be split.
//
static void DivideOneSeg(seg_t *cur, seg_t *part,
    superblock_t *left_list, superblock_t *right_list,
    cut_builder_t *cut_list)
{
  seg_t *new_seg;

  float_g x, y;

  /* get state of lines' relation to each other */
  float_g a = UtilPerpDist(part, cur->psx, cur->psy);
  float_g b = UtilPerpDist(part, cur->pex, cur->pey);

  boolean_g self_ref = cur->linedef ? cur->linedef->self_ref : FALSE;

  if (cur->source_line == part->source_line)
    a = b = 0;

  /* check for being on the same line */
  if (fabs(a) <= DIST_EPSILON && fabs(b) <= DIST_EPSILON)
  {
    AddIntersection(cut_list, cur->start, part, self_ref);
    AddIntersection(cut_list, cur->end,   part, self_ref);

    // this seg runs along the same line as the partition.  check
    // whether it goes in the same direction or the opposite.

    if (cur->pdx*part->pdx + cur->pdy*part->pdy < 0)
    {
      AddSegToSuper(left_list, cur);
    }
    else
    {
      AddSegToSuper(right_list, cur);
    }

    return;
  }

  /* check for right side */
  if (a > -DIST_EPSILON && b > -DIST_EPSILON)
  {
    if (a < DIST_EPSILON)
      AddIntersection(cut_list, cur->start, part, self_ref);
    else if (b < DIST_EPSILON)
      AddIntersection(cut_list, cur->end, part, self_ref);

    AddSegToSuper(right_list, cur);
    return;
  }
 
  /* check for left side */
  if (a < DIST_EPSILON && b < DIST_EPSILON)
  {
    if (a > -DIST_EPSILON)
      AddIntersection(cut_list, cur->start, part, self_ref);
    else if (b > -DIST_EPSILON)
      AddIntersection(cut_list, cur->end, part, self_ref);

    AddSegToSuper(left_list, cur);
    return;
  }
 
  // when we reach here, we have a and b non-zero and opposite sign,
  // hence this seg will be split by the partition line.
  
  ComputeIntersection(cur, part, a, b, &x, &y);

  new_seg = SplitSeg(cur, x, y);

  AddIntersection(cut_list, cur->end, part, self_ref);

  if (a < 0)
  {
    AddSegToSuper(left_list,  cur);
    AddSegToSuper(right_list, new_seg);
  }
  else
  {
    AddSegToSuper(right_list, cur);
    AddSegToSuper(left_list,  new_seg);
  }
}

//
// SeparateSegs
//
static void SeparateSegsWorker(superblock_t *seg_list, seg_t *part,
    superblock_t *lefts, superblock_t *rights,
    cut_builder_t *cut_list)
{
  int num;

  while (seg_list->segs)
  {
    seg_t *cur = seg_list->segs;
    seg_list->segs = cur->next;

    cur->block = NULL;

    DivideOneSeg(cur, part, lefts, rights, cut_list);
  }

  // recursively handle sub-blocks
  for (num=0; num < 2; num++)
  {
    superblock_t *A = seg_list->subs[num];

    if (A)
    {
      SeparateSegsWorker(A, part, lefts, rights, cut_list);

      if (A->real_num + A->mini_num > 0)
        InternalError("SeparateSegs: child %d not empty !", num);

      FreeSuper(A);
      seg_list->subs[num] = NULL;
    }
  }

  seg_list->real_num = seg_list->mini_num = 0;
}


void SeparateSegs(superblock_t *seg_list, seg_t *part,
    superblock_t *lefts, superblock_t *rights,
    intersection_t **cut_list)
{
  cut_builder_t cuts = { NULL, NULL };
  intersection_t *cut;
  SeparateSegsWorker(seg_list, part, lefts, rights, &cuts);

  for (cut = cuts.head; cut; cut = cut->next)
    cut->vertex->cut_seen = FALSE;

  *cut_list = SortCuts(cuts.head);
  if (*cut_list)
    (*cut_list)->prev = NULL;
}


static void FindLimitWorker(superblock_t *block, bbox_t *bbox)
{
  seg_t *cur;
  int num;

  for (cur=block->segs; cur; cur=cur->next)
  {
    float_g x1 = cur->start->x;
    float_g y1 = cur->start->y;
    float_g x2 = cur->end->x;
    float_g y2 = cur->end->y;

    int lx = (int) floor(MIN(x1, x2));
    int ly = (int) floor(MIN(y1, y2));
    int hx = (int) ceil(MAX(x1, x2));
    int hy = (int) ceil(MAX(y1, y2));

    if (lx < bbox->minx) bbox->minx = lx;
    if (ly < bbox->miny) bbox->miny = ly;
    if (hx > bbox->maxx) bbox->maxx = hx;
    if (hy > bbox->maxy) bbox->maxy = hy;
  }

  // recursive handle sub-blocks

  for (num=0; num < 2; num++)
  {
    if (block->subs[num])
      FindLimitWorker(block->subs[num], bbox);
  }
}

//
// FindLimits
//
// Find the limits from a list of segs, by stepping through the segs
// and comparing the vertices at both ends.
//
void FindLimits(superblock_t *seg_list, bbox_t *bbox)
{
  bbox->minx = bbox->miny = SHRT_MAX;
  bbox->maxx = bbox->maxy = SHRT_MIN;

  FindLimitWorker(seg_list, bbox);
}



//
// -n64 helper linedef
//
// A subsector gets its sector from one of its real segs, so a cut which
// would leave one side with only minisegs cannot be used as it is.  The two
// minisegs of such a cut become the two sides of a new two-sided linedef
// inside the sector: the same sector on both sides, no textures, hidden on
// the automap, left out of the blockmap and not blocking.  It lies on the
// cut through a convex subsector, so it cannot cross any existing line.
//
int n64_helper_lines = FALSE;

static void MakeHelperLine(seg_t *seg, seg_t *buddy)
{
  linedef_t *line = NewLinedef();
  sidedef_t *right = NewSidedef();
  sidedef_t *left = NewSidedef();
  sector_t *sec = seg->sector;

  right->sector = left->sector = sec;
  sec->ref_count += 2;
  right->index = num_sidedefs - 2;
  left->index = num_sidedefs - 1;
  right->ref_count = left->ref_count = 1;
  /* texture hashes 0 are "no texture" (the most common value in Doom 64 maps) */

  line->index = num_linedefs - 1;
  line->start = seg->start;
  line->end = seg->end;
  line->start->ref_count++;
  line->end->ref_count++;
  line->right = right;
  line->left = left;
  line->two_sided = TRUE;
  line->self_ref = TRUE;
  line->flags = LINEFLAG_TWO_SIDED | LINEFLAG_HIDE_AUTOMAP;
  line->texture_flags = LINEFLAG_NO_BLOCKMAP;

  seg->linedef = line;
  seg->side = 0;
  seg->source_line = line;

  buddy->linedef = line;
  buddy->side = 1;
  buddy->source_line = line;
}

//
// AddMinisegs
//
void AddMinisegs(seg_t *part, 
    superblock_t *left_list, superblock_t *right_list, 
    intersection_t *cut_list)
{
  intersection_t *cur, *next;
  seg_t *seg, *buddy;

  if (! cut_list)
    return;

# if DEBUG_CUTLIST
  PrintDebug("CUT LIST:\n");
  PrintDebug("PARTITION: (%1.1f,%1.1f) += (%1.1f,%1.1f)\n",
      part->psx, part->psy, part->pdx, part->pdy);

  for (cur=cut_list; cur; cur=cur->next)
  {
    PrintDebug("  Vertex %8X (%1.1f,%1.1f)  Along %1.2f  [%d/%d]  %s\n", 
        cur->vertex->index, cur->vertex->x, cur->vertex->y,
        cur->along_dist,
        cur->before ? cur->before->index : -1,
        cur->after ? cur->after->index : -1,
        cur->self_ref ? "SELFREF" : "");
  }
# endif

  // STEP 1: fix problems the intersection list...

  cur  = cut_list;
  next = cur->next;

  while (cur && next)
  {
    float_g len = next->along_dist - cur->along_dist;

    if (len < -0.1)
      InternalError("Bad order in intersect list: %1.3f > %1.3f\n",
          cur->along_dist, next->along_dist);

    if (len > 0.2)
    {
      cur  = next;
      next = cur->next;
      continue;
    }

    if (len > DIST_EPSILON)
    {
      PrintMiniWarn("Skipping very short seg (len=%1.3f) near (%1.1f,%1.1f)\n",
          len, cur->vertex->x, cur->vertex->y);
    }

    // merge the two intersections into one

# if DEBUG_CUTLIST
    PrintDebug("Merging cut (%1.0f,%1.0f) [%d/%d] with %p (%1.0f,%1.0f) [%d/%d]\n",
        cur->vertex->x, cur->vertex->y,
        cur->before ? cur->before->index : -1,
        cur->after ? cur->after->index : -1,
        next->vertex,
        next->vertex->x, next->vertex->y,
        next->before ? next->before->index : -1,
        next->after ? next->after->index : -1);
# endif

    if (cur->self_ref && !next->self_ref)
    {
      if (cur->before && next->before)
        cur->before = next->before;

      if (cur->after && next->after)
        cur->after = next->after;

      cur->self_ref = FALSE;
    }

    if (!cur->before && next->before)
      cur->before = next->before;

    if (!cur->after && next->after)
      cur->after = next->after;

# if DEBUG_CUTLIST
    PrintDebug("---> merged (%1.0f,%1.0f) [%d/%d] %s\n",
        cur->vertex->x, cur->vertex->y,
        cur->before ? cur->before->index : -1,
        cur->after ? cur->after->index : -1,
        cur->self_ref ? "SELFREF" : "");
# endif

    // free the unused cut

    cur->next = next->next;

    next->next = quick_alloc_cuts;
    quick_alloc_cuts = next;

    next = cur->next;
  }

  // STEP 2: find connections in the intersection list...

  for (cur = cut_list; cur && cur->next; cur = cur->next)
  {
    next = cur->next;
    
    if (!cur->after && !next->before)
      continue;
 
    // check for some nasty OPEN/CLOSED or CLOSED/OPEN cases
    if (cur->after && !next->before)
    {
      if (!cur->self_ref && !cur->after->warned_unclosed)
      {
        PrintMiniWarn("Sector #%d is unclosed near (%1.1f,%1.1f)\n",
            cur->after->index,
            (cur->vertex->x + next->vertex->x) / 2.0,
            (cur->vertex->y + next->vertex->y) / 2.0);
        cur->after->warned_unclosed = 1;
      }
      continue;
    }
    else if (!cur->after && next->before)
    {
      if (!next->self_ref && !next->before->warned_unclosed)
      {
        PrintMiniWarn("Sector #%d is unclosed near (%1.1f,%1.1f)\n",
            next->before->index,
            (cur->vertex->x + next->vertex->x) / 2.0,
            (cur->vertex->y + next->vertex->y) / 2.0);
        next->before->warned_unclosed = 1;
      }
      continue;
    }

    // righteo, here we have definite open space.
    // do a sanity check on the sectors (just for good measure).

    if (cur->after != next->before)
    {
      if (!cur->self_ref && !next->self_ref)
        PrintMiniWarn("Sector mismatch: #%d (%1.1f,%1.1f) != #%d (%1.1f,%1.1f)\n",
            cur->after->index, cur->vertex->x, cur->vertex->y,
            next->before->index, next->vertex->x, next->vertex->y);

      // choose the non-self-referencing sector when we can
      if (cur->self_ref && !next->self_ref)
      {
        cur->after = next->before;
      }
    }

    // create the miniseg pair
    seg = NewSeg();
    buddy = NewSeg();

    seg->partner = buddy;
    buddy->partner = seg;

    seg->start = cur->vertex;
    seg->end   = next->vertex;

    buddy->start = next->vertex;
    buddy->end   = cur->vertex;

    // leave 'linedef' field as NULL.
    // leave 'side' as zero too (not needed for minisegs).

    seg->sector = buddy->sector = cur->after;

    seg->index = buddy->index = -1;

    seg->source_line = buddy->source_line = part->linedef;

    if (n64_helper_lines && seg->sector)
      MakeHelperLine(seg, buddy);

    RecomputeSeg(seg);
    RecomputeSeg(buddy);

    // add the new segs to the appropriate lists
    AddSegToSuper(right_list, seg);
    AddSegToSuper(left_list, buddy);

#   if DEBUG_CUTLIST
    PrintDebug("AddMiniseg: %p RIGHT  sector %d  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
        seg, seg->sector ? seg->sector->index : -1, 
        seg->start->x, seg->start->y, seg->end->x, seg->end->y);

    PrintDebug("AddMiniseg: %p LEFT   sector %d  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
        buddy, buddy->sector ? buddy->sector->index : -1, 
        buddy->start->x, buddy->start->y, buddy->end->x, buddy->end->y);
#   endif
  }

  // free intersection structures into quick-alloc list
  while (cut_list)
  {
    cur = cut_list;
    cut_list = cur->next;

    cur->next = quick_alloc_cuts;
    quick_alloc_cuts = cur;
  }
}

