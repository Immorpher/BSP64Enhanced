//------------------------------------------------------------------------
// NODE : Recursively create nodes and return the pointers.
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
// Split a list of segs into two using the method described at bottom
// of the file, this was taken from OBJECTS.C in the DEU5beta source.
//
// This is done by scanning all of the segs and finding the one that
// does the least splitting and has the least difference in numbers of
// segs on either side.
//
// If the ones on the left side make a SSector, then create another SSector
// else put the segs into lefts list.
// If the ones on the right side make a SSector, then create another SSector
// else put the segs into rights list.
//
// Rewritten by Andrew Apted (-AJA-), 1999-2000.
//

#include "system.h"
#include "false_surface.h"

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


#define DEBUG_BUILDER  0
#define DEBUG_SORTER   0
#define DEBUG_SUBSEC   0


static superblock_t *quick_alloc_supers = NULL;


//
// PointOnLineSide
//
// Returns -1 for left, +1 for right, or 0 for intersect.
//
static int PointOnLineSide(seg_t *part, float_g x, float_g y)
{
  float_g perp = UtilPerpDist(part, x, y);
  
  if (fabs(perp) <= DIST_EPSILON)
    return 0;
  
  return (perp < 0) ? -1 : +1;
}

//
// BoxOnLineSide
//
int BoxOnLineSide(superblock_t *box, seg_t *part)
{
  float_g x1 = (float_g)box->x1 - IFFY_LEN * 1.5;
  float_g y1 = (float_g)box->y1 - IFFY_LEN * 1.5;
  float_g x2 = (float_g)box->x2 + IFFY_LEN * 1.5;
  float_g y2 = (float_g)box->y2 + IFFY_LEN * 1.5;

  int p1, p2;

  // handle simple cases (vertical & horizontal lines)
  if (part->pdx == 0)
  {
    p1 = (x1 > part->psx) ? +1 : -1;
    p2 = (x2 > part->psx) ? +1 : -1;

    if (part->pdy < 0)
    {
      p1 = -p1;
      p2 = -p2;
    }
  }
  else if (part->pdy == 0)
  {
    p1 = (y1 < part->psy) ? +1 : -1;
    p2 = (y2 < part->psy) ? +1 : -1;

    if (part->pdx < 0)
    {
      p1 = -p1;
      p2 = -p2;
    }
  }
  // now handle the cases of positive and negative slope
  else if (part->pdx * part->pdy > 0)
  {
    p1 = PointOnLineSide(part, x1, y2);
    p2 = PointOnLineSide(part, x2, y1);
  }
  else  // NEGATIVE
  {
    p1 = PointOnLineSide(part, x1, y1);
    p2 = PointOnLineSide(part, x2, y2);
  }

  if (p1 == p2)
    return p1;

  return 0;
}


/* ----- super block routines ------------------------------------ */

//
// NewSuperBlock
//
static superblock_t *NewSuperBlock(void)
{
  superblock_t *block;

  if (quick_alloc_supers == NULL)
    return UtilCalloc(sizeof(superblock_t));

  block = quick_alloc_supers;
  quick_alloc_supers = block->subs[0];

  // clear out any old rubbish
  memset(block, 0, sizeof(superblock_t));

  return block;
}

//
// FreeQuickAllocSupers
//
void FreeQuickAllocSupers(void)
{
  while (quick_alloc_supers)
  {
    superblock_t *block = quick_alloc_supers;
    quick_alloc_supers = block->subs[0];

    UtilFree(block);
  }
}

//
// FreeSuper
//
void FreeSuper(superblock_t *block)
{
  int num;

  if (block->segs)
#if 0  // this can happen, but only under abnormal circumstances, in
       // particular when the node-building was cancelled by the GUI.
    InternalError("FreeSuper: block contains segs");
#else
    block->segs = NULL;
#endif

  // recursively handle sub-blocks
  for (num=0; num < 2; num++)
  {
    if (block->subs[num])
      FreeSuper(block->subs[num]);
  } 

  // add block to quick-alloc list.  Note that subs[0] is used for
  // linking the blocks together.

  block->subs[0] = quick_alloc_supers;
  quick_alloc_supers = block;
}

#if 0 // DEBUGGING CODE
static void TestSuperWorker(superblock_t *block, int *real, int *mini)
{
  seg_t *cur;
  int num;

  for (cur=block->segs; cur; cur=cur->next)
  {
    if (cur->linedef)
      (*real) += 1;
    else
      (*mini) += 1;
  }

  for (num=0; num < 2; num++)
  {
    if (block->subs[num])
      TestSuperWorker(block->subs[num], real, mini);
  }
}

//
// TestSuper
//
void TestSuper(superblock_t *block)
{
  int real_num = 0;
  int mini_num = 0;

  TestSuperWorker(block, &real_num, &mini_num);

  if (real_num != block->real_num || mini_num != block->mini_num)
    InternalError("TestSuper FAILED: block=%p %d/%d != %d/%d",
      block, block->real_num, block->mini_num, real_num, mini_num);
}
#endif

//
// AddSegToSuper
//
void AddSegToSuper(superblock_t *block, seg_t *seg)
{
  for (;;)
  {
    int p1, p2;
    int child;

    int x_mid = (block->x1 + block->x2) / 2;
    int y_mid = (block->y1 + block->y2) / 2;

    superblock_t *sub;

    // update seg counts
    if (seg->linedef)
      block->real_num++;
    else
      block->mini_num++;
   
    if (SUPER_IS_LEAF(block))
    {
      // block is a leaf -- no subdivision possible

      seg->next = block->segs;
      seg->block = block;

      block->segs = seg;
      return;
    }

    if (block->x2 - block->x1 >= block->y2 - block->y1)
    {
      // block is wider than it is high, or square

      p1 = seg->start->x >= x_mid;
      p2 = seg->end->x   >= x_mid;
    }
    else
    {
      // block is higher than it is wide

      p1 = seg->start->y >= y_mid;
      p2 = seg->end->y   >= y_mid;
    }

    if (p1 && p2)
      child = 1;
    else if (!p1 && !p2)
      child = 0;
    else
    {
      // line crosses midpoint -- link it in and return

      seg->next = block->segs;
      seg->block = block;

      block->segs = seg;
      return;
    }

    // OK, the seg lies in one half of this block.  Create the block
    // if it doesn't already exist, and loop back to add the seg.

    if (! block->subs[child])
    {
      block->subs[child] = sub = NewSuperBlock();
      sub->parent = block;

      if (block->x2 - block->x1 >= block->y2 - block->y1)
      {
        sub->x1 = child ? x_mid : block->x1;
        sub->y1 = block->y1;

        sub->x2 = child ? block->x2 : x_mid;
        sub->y2 = block->y2;
      }
      else
      {
        sub->x1 = block->x1;
        sub->y1 = child ? y_mid : block->y1;

        sub->x2 = block->x2;
        sub->y2 = child ? block->y2 : y_mid;
      }
    }

    block = block->subs[child];
  }
}

//
// SplitSegInSuper
//
void SplitSegInSuper(superblock_t *block, seg_t *seg)
{
  do
  {
    // update seg counts
    if (seg->linedef)
      block->real_num++;
    else
      block->mini_num++;
 
    block = block->parent;
  }
  while (block != NULL);
}

static seg_t *CreateOneSeg(linedef_t *line, vertex_t *start, vertex_t *end,
    sidedef_t *side, int side_num)
{
  seg_t *seg = NewSeg();

  // check for bad sidedef
  if (! side->sector)
  {
    PrintWarn("Bad sidedef on linedef #%d (Z_CheckHeap error)\n",
        line->index);

    MarkSoftFailure(LIMIT_BAD_SIDE);
  }
 
  seg->start   = start;
  seg->end     = end;
  seg->linedef = line;
  seg->side    = side_num;
  seg->sector  = side->sector;
  seg->partner = NULL;

  seg->source_line = seg->linedef;
  seg->index = -1;

  RecomputeSeg(seg);

  return seg;
}

//
// CreateSegs
//
// Initially create all segs, one for each linedef.  Must be called
// _after_ InitBlockmap().
//
superblock_t *CreateSegs(void)
{
  int i;
  int bw, bh;

  seg_t *left, *right;
  superblock_t *block;

  PrintVerbose("Creating Segs...\n");

  block = NewSuperBlock();
 
  GetBlockmapBounds(&block->x1, &block->y1, &bw, &bh);

  block->x2 = block->x1 + 128 * UtilRoundPOW2(bw);
  block->y2 = block->y1 + 128 * UtilRoundPOW2(bh);

  // step through linedefs and get side numbers

  DisplayTicker();

  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *line = LookupLinedef(i);

    right = NULL;

    // No BSP lines are collision/action geometry only.
    if (EnhancedNoBsp(line->source_index))
      continue;

    // ignore zero-length lines
    if (line->zero_len)
      continue;

    // ignore overlapping lines
    if (line->overlap)
      continue;

    // ignore self-referencing lines (only when explicitly disabled)
    if (line->self_ref && cur_info->skip_self_ref)
      continue;

    // check for Humungously long lines
    if (fabs(line->start->x - line->end->x) >= 10000 ||
        fabs(line->start->y - line->end->y) >= 10000)
    {
      if (UtilComputeDist(line->start->x - line->end->x,
          line->start->y - line->end->y) >= 30000)
      {
        PrintWarn("Linedef #%d is VERY long, it may cause problems\n",
            line->index);
      }
    }
    
    if (line->right)
    {
      right = CreateOneSeg(line, line->start, line->end, line->right, 0);
      AddSegToSuper(block, right);
    }
    else
      PrintWarn("Linedef #%d has no right sidedef!\n", line->index);

    if (line->left)
    {
      left = CreateOneSeg(line, line->end, line->start, line->left, 1);
      AddSegToSuper(block, left);
      
      if (right)
      {
        // -AJA- Partner segs.  These always maintain a one-to-one
        //       correspondence, so if one of the gets split, the
        //       other one must be split too.

        left->partner = right;
        right->partner = left;
      }
    }
    else
    {
      if (line->two_sided)
      {
        PrintWarn("Linedef #%d is 2s but has no left sidedef\n",
            line->index);
        line->two_sided = 0;
      }
    }
  }

  return block;
}

//
// DetermineMiddle
//
static void DetermineMiddle(subsec_t *sub)
{
  seg_t *cur;

  float_g mid_x=0, mid_y=0;
  int total=0;

  // compute middle coordinates
  for (cur=sub->seg_list; cur; cur=cur->next)
  {
    mid_x += cur->start->x + cur->end->x;
    mid_y += cur->start->y + cur->end->y;

    total += 2;
  }

  sub->mid_x = mid_x / total;
  sub->mid_y = mid_y / total;
}

//
// ClockwiseOrder
//
// -AJA- Put the list of segs into clockwise order.
//       Uses the now famous "double bubble" sorter :).
//
static void ClockwiseOrder(subsec_t *sub)
{
  seg_t *cur;
  seg_t ** array;
  seg_t *seg_buffer[32];

  int i;
  int total = 0;

  int first = 0;
  int score = -1;

# if DEBUG_SUBSEC
  PrintDebug("Subsec: Clockwising %d\n", sub->index);
# endif

  // count segs and create an array to manipulate them
  for (cur=sub->seg_list; cur; cur=cur->next)
    total++;

  // use local array if small enough
  if (total <= 32)
    array = seg_buffer;
  else
    array = UtilCalloc(total * sizeof(seg_t *));

  for (cur=sub->seg_list, i=0; cur; cur=cur->next, i++)
    array[i] = cur;

  if (i != total)
    InternalError("ClockwiseOrder miscounted.");

  // sort segs by angle (from the middle point to the start vertex).
  // The desired order (clockwise) means descending angles.

  i = 0;

  while (i+1 < total)
  {
    seg_t *A = array[i];
    seg_t *B = array[i+1];

    angle_g angle1, angle2;

    angle1 = UtilComputeAngle(A->start->x - sub->mid_x, A->start->y - sub->mid_y);
    angle2 = UtilComputeAngle(B->start->x - sub->mid_x, B->start->y - sub->mid_y);

    if (angle1 + ANG_EPSILON < angle2)
    {
      // swap 'em
      array[i] = B;
      array[i+1] = A;

      // bubble down
      if (i > 0)
        i--;
    }
    else
    {
      // bubble up
      i++;
    }
  }

  // choose the seg that will be first (the game engine will typically use
  // that to determine the sector).  In particular, we don't like self
  // referencing linedefs (they are often used for deep-water effects).
  for (i=0; i < total; i++)
  {
    int cur_score = 3;

    if (! array[i]->linedef)
      cur_score = 0;
    else if (array[i]->linedef->self_ref)
      cur_score = 2;

    if (cur_score > score)
    {
      first = i;
      score = cur_score;
    }
  }

  // transfer sorted array back into sub
  sub->seg_list = NULL;

  for (i=total-1; i >= 0; i--)
  {
    int j = (i + first) % total;

    array[j]->next = sub->seg_list;
    sub->seg_list  = array[j];
  }
 
  if (total > 32)
    UtilFree(array);

# if DEBUG_SORTER
  PrintDebug("Sorted SEGS around (%1.1f,%1.1f)\n", sub->mid_x, sub->mid_y);

  for (cur=sub->seg_list; cur; cur=cur->next)
  {
    angle_g angle = UtilComputeAngle(cur->start->x - sub->mid_x,
        cur->start->y - sub->mid_y);
    
    PrintDebug("  Seg %p: Angle %1.6f  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
      cur, angle, cur->start->x, cur->start->y, cur->end->x, cur->end->y);
  }
# endif
}

//
// SanityCheckClosed
//
static void SanityCheckClosed(subsec_t *sub)
{
  seg_t *cur, *next;
  int total=0, gaps=0;

  for (cur=sub->seg_list; cur; cur=cur->next)
  {
    next = cur->next ? cur->next : sub->seg_list;

    if (cur->end->x != next->start->x || cur->end->y != next->start->y)
      gaps++;

    total++;
  }

  if (gaps > 0)
  {
    PrintMiniWarn("Subsector #%d near (%1.1f,%1.1f) is not closed "
        "(%d gaps, %d segs)\n", sub->index, 
        sub->mid_x, sub->mid_y, gaps, total);

#   if DEBUG_SUBSEC
    for (cur=sub->seg_list; cur; cur=cur->next)
    {
      PrintDebug("  SEG %p  (%1.1f,%1.1f) --> (%1.1f,%1.1f)\n", cur,
          cur->start->x, cur->start->y, cur->end->x, cur->end->y);
    }
#   endif
  }
}

//
// SanityCheckSameSector
//
static void SanityCheckSameSector(subsec_t *sub)
{
  seg_t *cur;
  seg_t *compare;

  // find a suitable seg for comparison
  for (compare=sub->seg_list; compare; compare=compare->next)
  {
    if (! compare->sector)
      continue;
    
    if (compare->sector->coalesce)
      continue;
    
    break;
  }

  if (! compare)
    return;

  for (cur=compare->next; cur; cur=cur->next)
  {
    if (! cur->sector)
      continue;

    if (cur->sector == compare->sector)
      continue;
 
    // All subsectors must come from same sector unless it's marked
    // "special" with sector tag >= 900. Original idea, Lee Killough
    if (cur->sector->coalesce)
      continue;

    // prevent excessive number of warnings
    if (compare->sector->warned_facing == cur->sector->index)
      continue;

    compare->sector->warned_facing = cur->sector->index;

    if (cur->linedef)
      PrintMiniWarn("Sector #%d has sidedef facing #%d (line #%d) "
          "near (%1.0f,%1.0f).\n", compare->sector->index,
          cur->sector->index, cur->linedef->index,
          sub->mid_x, sub->mid_y);
    else
      PrintMiniWarn("Sector #%d has sidedef facing #%d "
          "near (%1.0f,%1.0f).\n", compare->sector->index,
          cur->sector->index, sub->mid_x, sub->mid_y);
  }
}

//
// SanityCheckHasRealSeg
//
static void SanityCheckHasRealSeg(subsec_t *sub)
{
  seg_t *cur;

  for (cur=sub->seg_list; cur; cur=cur->next)
  {
    if (cur->linedef)
      return;
  }

  InternalError("Subsector #%d near (%1.1f,%1.1f) has no real seg !",
      sub->index, sub->mid_x, sub->mid_y);
}

//
// RenumberSubsecSegs
//
static void RenumberSubsecSegs(subsec_t *sub)
{
  seg_t *cur;

# if DEBUG_SUBSEC
  PrintDebug("Subsec: Renumbering %d\n", sub->index);
# endif

  sub->seg_count = 0;

  for (cur=sub->seg_list; cur; cur=cur->next)
  {
    cur->index = num_complete_seg;
    num_complete_seg++;

    sub->seg_count++;

#   if DEBUG_SUBSEC
    PrintDebug("Subsec:   %d: Seg %p  Index %d\n", sub->seg_count,
        cur, cur->index);
#   endif
  }
}


static void CreateSubsecWorker(subsec_t *sub, superblock_t *block)
{
  int num;

  while (block->segs)
  {
    // unlink first seg from block
    seg_t *cur = block->segs;
    block->segs = cur->next;
    
    // link it into head of the subsector's list
    cur->next = sub->seg_list;
    cur->block = NULL;

    sub->seg_list = cur;
  }

  // recursively handle sub-blocks

  for (num=0; num < 2; num++)
  {
    superblock_t *A = block->subs[num];

    if (A)
    {
      CreateSubsecWorker(sub, A);

      if (A->real_num + A->mini_num > 0)
        InternalError("CreateSubsec: child %d not empty !", num);

      FreeSuper(A);
      block->subs[num] = NULL;
    }
  }

  block->real_num = block->mini_num = 0;
}

//
// CreateSubsec
//
// Create a subsector from a list of segs.
//
static subsec_t *CreateSubsec(superblock_t *seg_list)
{
  subsec_t *sub = NewSubsec();

  // compute subsector's index
  sub->index = num_subsecs - 1;

  // copy segs into subsector
  CreateSubsecWorker(sub, seg_list);

  DetermineMiddle(sub);

# if DEBUG_SUBSEC
  PrintDebug("Subsec: Creating %d\n", sub->index);
# endif

  return sub;
}

//
// ComputeBspHeight
//
int ComputeBspHeight(node_t *node)
{
  if (node)
  {
    int left, right;
    
    right = ComputeBspHeight(node->r.node);
    left  = ComputeBspHeight(node->l.node);

    return MAX(left, right) + 1;
  }

  return 1;
}


#if DEBUG_BUILDER

static void DebugShowSegs(superblock_t *seg_list)
{
  seg_t *cur;
  int num;

  for (cur=seg_list->segs; cur; cur=cur->next)
  {
    PrintDebug("Build:   %sSEG %p  sector=%d  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n",
        cur->linedef ? "" : "MINI", cur, cur->sector->index,
        cur->start->x, cur->start->y, cur->end->x, cur->end->y);
  }

  for (num=0; num < 2; num++)
  {
    if (seg_list->subs[num])
      DebugShowSegs(seg_list->subs[num]);
  }
}
#endif

/*
 * Doom 64 stores flat texture coordinates in signed 16-bit values with
 * five fractional bits.  The engine chooses the flat's origin from the
 * first vertex in the clockwise LEAFS polygon, rounded down to 64 map
 * units.  Keep this calculation in step with VertexFixed() in level.c,
 * since those are the coordinates which are actually written to WAD.
 */
static double N64FixedWorld(double value)
{
  return floor(value * 65536.0 + 0.5) / 65536.0;
}

static void N64CountSegs(superblock_t *block, int *count)
{
  int i;
  seg_t *cur;

  for (cur=block->segs; cur; cur=cur->next)
    (*count)++;

  for (i=0; i < 2; i++)
    if (block->subs[i])
      N64CountSegs(block->subs[i], count);
}

static void N64FillSegs(superblock_t *block, seg_t **array, int *pos)
{
  seg_t *cur;
  seg_t **local;
  int i, count = 0;

  /* CreateSubsecWorker prepends each block's segs, then processes child
     zero followed by child one.  Reproduce its final list order exactly. */
  if (block->subs[1])
    N64FillSegs(block->subs[1], array, pos);
  if (block->subs[0])
    N64FillSegs(block->subs[0], array, pos);

  for (cur=block->segs; cur; cur=cur->next)
    count++;

  if (count == 0)
    return;

  local = (seg_t **) UtilCalloc(count * sizeof(seg_t *));
  for (cur=block->segs, i=0; cur; cur=cur->next)
    local[i++] = cur;

  for (i=count-1; i >= 0; i--)
    array[(*pos)++] = local[i];

  UtilFree(local);
}

static int N64SegFirstScore(seg_t *seg)
{
  if (!seg->linedef)
    return 0;

  return seg->linedef->self_ref ? 2 : 3;
}

static int N64CanCompactMerge(seg_t *a, seg_t *b)
{
  double dx, dy, len, dist, dot;

  if (a->end != b->start)
    return FALSE;

  if (a->linedef || b->linedef)
    return (a->linedef == b->linedef && a->side == b->side);

  dx = b->end->x - a->start->x;
  dy = b->end->y - a->start->y;
  len = sqrt(dx*dx + dy*dy);
  if (len < (1.0 / 128.0))
    return FALSE;

  dist = ((a->end->x - a->start->x) * dy -
          (a->end->y - a->start->y) * dx) / len;
  if (fabs(dist) > (1.0 / 128.0))
    return FALSE;

  dot = (a->end->x - a->start->x) * dx +
        (a->end->y - a->start->y) * dy;
  if (dot <= 0)
    return FALSE;

  dot = (b->end->x - b->start->x) * dx +
        (b->end->y - b->start->y) * dy;
  return (dot > 0);
}

/* narrowest width of the polygon: the smallest distance between two parallel
   lines, one along an edge, that holds all the vertices */
#ifndef N64_THIN_WIDTH
#define N64_THIN_WIDTH 32.0
#endif
static double N64MinWidth(seg_t **compact, int m)
{
  double best = 1e30;
  int i, j;

  for (i=0; i < m; i++)
  {
    vertex_t *a = compact[i]->start;
    vertex_t *b = compact[(i + 1) % m]->start;
    double dx = b->x - a->x, dy = b->y - a->y;
    double len = sqrt(dx*dx + dy*dy), w = 0.0;

    if (len < 1.0 / 128.0)
      continue;

    for (j=0; j < m; j++)
    {
      vertex_t *q = compact[j]->start;
      double d = fabs(dx * (q->y - a->y) - dy * (q->x - a->x)) / len;
      if (d > w)
        w = d;
    }
    if (w < best)
      best = w;
  }
  return best;
}


static boolean_g N64SubsecFits(superblock_t *block, boolean_g *bad_x,
    boolean_g *bad_y, double *over_x, double *over_y)
{
  seg_t **array;
  seg_t *first = NULL;
  seg_t *work;
  seg_t **compact;
  int count = 0, pos = 0, i, m = 0;
  int first_score = -1, first_index = 0;
  double mid_x = 0.0, mid_y = 0.0;
  double base_x, base_y;

  N64CountSegs(block, &count);
  if (count <= 0)
    return TRUE;

  array = (seg_t **) UtilCalloc(count * sizeof(seg_t *));
  N64FillSegs(block, array, &pos);

  for (i=0; i < count; i++)
  {
    mid_x += array[i]->start->x + array[i]->end->x;
    mid_y += array[i]->start->y + array[i]->end->y;
  }

  mid_x /= (double)(count * 2);
  mid_y /= (double)(count * 2);

  /* Reproduce ClockwiseOrder()'s stable double-bubble angle sort exactly. */
  i = 0;
  while (i + 1 < count)
  {
    angle_g angle1 = UtilComputeAngle(array[i]->start->x - mid_x,
                                      array[i]->start->y - mid_y);
    angle_g angle2 = UtilComputeAngle(array[i+1]->start->x - mid_x,
                                      array[i+1]->start->y - mid_y);

    if (angle1 + ANG_EPSILON < angle2)
    {
      seg_t *swap = array[i];
      array[i] = array[i+1];
      array[i+1] = swap;
      if (i > 0) i--;
    }
    else
      i++;
  }

  /* ClockwiseOrder() rotates the sorted array to the first preferred seg. */
  for (i=0; i < count; i++)
  {
    int score = N64SegFirstScore(array[i]);
    if (score > first_score)
    {
      first = array[i];
      first_score = score;
      first_index = i;
    }
  }

  if (!first)
  {
    UtilFree(array);
    return TRUE;
  }

  if (first_index > 0)
  {
    seg_t **rotated = (seg_t **) UtilCalloc(count * sizeof(seg_t *));
    for (i=0; i < count; i++)
      rotated[i] = array[(i + first_index) % count];
    UtilFree(array);
    array = rotated;
  }

  /* CompactBspTree() can merge the last and first seg, rotating the first
     LEAFS vertex.  Simulate its merge pass so the tested origin is exact. */
  work = (seg_t *) UtilCalloc(count * sizeof(seg_t));
  compact = (seg_t **) UtilCalloc(count * sizeof(seg_t *));
  for (i=0; i < count; i++)
  {
    work[i] = *array[i];
    work[i].next = NULL;
  }

  /* CompactSubsector() intentionally leaves polygons with fewer than
     four segs untouched. */
  if (count < 4)
  {
    for (i=0; i < count; i++)
      compact[m++] = &work[i];
  }
  else
  {
    for (i=0; i < count; i++)
    {
      if (m > 0 && N64CanCompactMerge(compact[m-1], &work[i]))
      {
        compact[m-1]->end = work[i].end;
        continue;
      }
      compact[m++] = &work[i];
    }

    if (m > 3 && N64CanCompactMerge(compact[m-1], compact[0]))
    {
      compact[m-1]->end = compact[0]->end;
      for (i=1; i < m; i++)
        compact[i-1] = compact[i];
      m--;
    }
  }

  first = (m > 0) ? compact[0] : array[0];
  base_x = floor(N64FixedWorld(first->start->x) / 64.0) * 64.0;
  base_y = floor(N64FixedWorld(first->start->y) / 64.0) * 64.0;
  *bad_x = *bad_y = FALSE;
  *over_x = *over_y = 0.0;

  /* Validate the actual compacted polygon.  The N64 renderer triangulates
     a leaf as a fan, so a concave polygon is not a safe leaf. */
  {
    int sign = 0;
    boolean_g concave = FALSE;
    for (i=0; i < m; i++)
    {
      vertex_t *a = compact[i]->start;
      vertex_t *b = compact[(i + 1) % m]->start;
      vertex_t *c = compact[(i + 2) % m]->start;
      double cross = (b->x - a->x) * (c->y - b->y) -
                     (b->y - a->y) * (c->x - b->x);
      /* A vertex that bends the outline by less than DIST_EPSILON is on the
         line of its neighbours as far as the tool is concerned (fractional
         vertices can leave such a bend after a split), not a concave corner. */
      double span = sqrt((c->x - a->x) * (c->x - a->x) +
                         (c->y - a->y) * (c->y - a->y));
      double tol = MAX(1.0 / 65536.0, span * DIST_EPSILON);
      int this_sign = (cross > tol) ? 1 :
                      (cross < -tol) ? -1 : 0;
      if (this_sign != 0)
      {
        if (sign != 0 && sign != this_sign)
          concave = TRUE;
        sign = this_sign;
      }
    }

    if (concave)
    {
      bbox_t poly_bounds;
      int width, height;
      FindLimits(block, &poly_bounds);
      width = poly_bounds.maxx - poly_bounds.minx;
      height = poly_bounds.maxy - poly_bounds.miny;
      if (width >= height)
      {
        *bad_x = TRUE;
        *over_x = (double) MAX(width, 1);
      }
      else
      {
        *bad_y = TRUE;
        *over_y = (double) MAX(height, 1);
      }
    }
  }

  /* Keep long, THIN leaves from reaching enormous projected coordinates near the
     camera (a sliver a few units wide and many hundreds long can draw as a
     diagonal line across the view).  Wide leaves are fine, however long: the
     original maps have leaves over 1500 units across.  A leaf under N64_THIN_WIDTH
     units wide is cut when it is longer than 512 units.  (8 let 15-unit-wide
     leaves of 1100 units through, and a streak came back on MAP00; 32 adds only a
     few more cuts on the original maps.) */
  {
    bbox_t poly_bounds;
    int width, height;
    FindLimits(block, &poly_bounds);
    width = poly_bounds.maxx - poly_bounds.minx;
    height = poly_bounds.maxy - poly_bounds.miny;
    if (m >= 3 && (width > 512 || height > 512) && N64MinWidth(compact, m) < N64_THIN_WIDTH)
    {
      if (width >= height)
      {
        *bad_x = TRUE;
        if ((double)(width - 512) > *over_x)
          *over_x = (double)(width - 512);
      }
      else
      {
        *bad_y = TRUE;
        if ((double)(height - 512) > *over_y)
          *over_y = (double)(height - 512);
      }
    }
  }

  /* Removed collinear vertices cannot be used by LEAFS.  Check the
     compacted starts, which are the exact vertices that will be written. */
  for (i=0; i < m; i++)
  {
    double x = N64FixedWorld(compact[i]->start->x);
    double y = N64FixedWorld(compact[i]->start->y);
    double s = (x - base_x) * 32.0;
    double t = (y - base_y) * 32.0;
    double sx = (s < -32768.0) ? (-32768.0 - s) :
                (s > 32767.0) ? (s - 32767.0) : 0.0;
    double ty = (t < -32768.0) ? (-32768.0 - t) :
                (t > 32767.0) ? (t - 32767.0) : 0.0;

    if (sx > 0.0)
    {
      *bad_x = TRUE;
      if (sx > *over_x) *over_x = sx;
    }
    if (ty > 0.0)
    {
      *bad_y = TRUE;
      if (ty > *over_y) *over_y = ty;
    }
  }

  UtilFree(compact);
  UtilFree(work);
  UtilFree(array);
  return !(*bad_x || *bad_y);
}

/*
 * Make a temporary, axis-aligned BSP divider through a real boundary seg
 * along the overflowing coordinate.  It is deliberately not a linedef:
 * the normal seg splitter creates the required paired minisegs at its cuts.
 */
static void N64FindLongestRealSeg(superblock_t *block, int axis,
    seg_t **best)
{
  int i;
  seg_t *cur;

  for (cur=block->segs; cur; cur=cur->next)
  {
    double extent;

    if (!cur->linedef)
      continue;

    extent = (axis == 0) ? fabs(cur->end->x - cur->start->x) :
                           fabs(cur->end->y - cur->start->y);

    if (extent > 1.0 && (!*best || extent >
        ((axis == 0) ? fabs((*best)->end->x - (*best)->start->x) :
                       fabs((*best)->end->y - (*best)->start->y))))
      *best = cur;
  }

  for (i=0; i < 2; i++)
    if (block->subs[i])
      N64FindLongestRealSeg(block->subs[i], axis, best);
}

//
// N64PickMid
//
// Whole-number cut position inside (lo, hi), as close to the middle as
// possible.  Segs with fractional vertices can sit with an end exactly on a
// whole number, so the position must be strictly inside the range (by more
// than DIST_EPSILON) or the cut would leave every seg on one side.  When no
// whole number fits, the exact middle is used.
//
static float_g N64PickMid(float_g lo, float_g hi)
{
  float_g mid = (lo + hi) / 2.0;
  float_g best = floor(mid);
  float_g cand[2];
  int i;

  cand[0] = floor(mid);
  cand[1] = ceil(mid);

  for (i=0; i < 2; i++)
    if (cand[i] > lo + DIST_EPSILON && cand[i] < hi - DIST_EPSILON &&
        (i == 0 || fabs(cand[1] - mid) < fabs(cand[0] - mid) ||
         !(cand[0] > lo + DIST_EPSILON && cand[0] < hi - DIST_EPSILON)))
      best = cand[i];

  if (best > lo + DIST_EPSILON && best < hi - DIST_EPSILON)
    return best;

  return mid;
}

static boolean_g N64MakePartition(superblock_t *block, seg_t *part,
    vertex_t *start, vertex_t *end, boolean_g bad_x, boolean_g bad_y,
    double over_x, double over_y)
{
  bbox_t bounds;
  seg_t *longest = NULL;
  int axis;
  int mid;
  float_g midf;

  FindLimits(block, &bounds);

  /* A vertical divider reduces X extent; a horizontal divider reduces Y.
     Prefer the coordinate with the larger actual overflow. */
  axis = (bad_x && (!bad_y || over_x >= over_y)) ? 0 : 1;
  N64FindLongestRealSeg(block, axis, &longest);

  /* A degenerate boundary arrangement may not have a real seg spanning
     the preferred axis.  Try the other overflowing coordinate once. */
  if (!longest && bad_x && bad_y)
  {
    axis = 1 - axis;
    N64FindLongestRealSeg(block, axis, &longest);
  }

  if (!longest)
  {
    /* No real linedef spans the axis.  The divider is only a BSP cut (a helper
       linedef is added later when a side needs a real seg), so cut through the
       middle of the leaf's own bounding box. */
    axis = (bad_x && (!bad_y || over_x >= over_y)) ? 0 : 1;
    if (axis == 0 && bounds.maxx - bounds.minx >= 2 && bounds.maxy > bounds.miny)
    {
      mid = (int) floor((bounds.minx + bounds.maxx) / 2.0);
      start->x = end->x = (float_g) mid;
      start->y = (float_g) bounds.miny;
      end->y = (float_g) bounds.maxy;
    }
    else if (axis == 1 && bounds.maxy - bounds.miny >= 2 && bounds.maxx > bounds.minx)
    {
      mid = (int) floor((bounds.miny + bounds.maxy) / 2.0);
      start->y = end->y = (float_g) mid;
      start->x = (float_g) bounds.minx;
      end->x = (float_g) bounds.maxx;
    }
    else
      return FALSE;
  }
  else if (axis == 0 && bounds.maxy > bounds.miny)
  {
    midf = N64PickMid(MIN(longest->start->x, longest->end->x),
                      MAX(longest->start->x, longest->end->x));

    start->x = end->x = midf;
    start->y = (float_g) bounds.miny;
    end->y = (float_g) bounds.maxy;
  }
  else if (axis == 1 && bounds.maxx > bounds.minx)
  {
    midf = N64PickMid(MIN(longest->start->y, longest->end->y),
                      MAX(longest->start->y, longest->end->y));

    start->y = end->y = midf;
    start->x = (float_g) bounds.minx;
    end->x = (float_g) bounds.maxx;
  }
  else
    return FALSE;

  memset(part, 0, sizeof(*part));
  part->start = start;
  part->end = end;
  /* A unique non-NULL source prevents the NULL miniseg source from
     making DivideOneSeg think every boundary seg lies on this divider. */
  part->source_line = (linedef_t *) part;
  RecomputeSeg(part);

  return TRUE;
}

//
// PartitionError
//
// How far the segs of a list go over to the wrong side of a partition
// line.  'side' is +1 for the list on the right, -1 for the one on the
// left.
//
static float_g PartitionError(superblock_t *block, int x, int y,
    int dx, int dy, int side)
{
  seg_t *cur;
  int num;

  float_g len = UtilComputeDist(dx, dy);
  float_g worst = 0;

  // a short line can lose all its length when its fractions are cut off
  if (len == 0)
    return 1e9;

  for (cur=block->segs; cur; cur=cur->next)
  {
    float_g a = ((cur->psx - x) * dy - (cur->psy - y) * dx) * side / len;
    float_g b = ((cur->pex - x) * dy - (cur->pey - y) * dx) * side / len;

    if (-a > worst) worst = -a;
    if (-b > worst) worst = -b;
  }

  for (num=0; num < 2; num++)
  {
    if (block->subs[num])
    {
      float_g sub = PartitionError(block->subs[num], x, y, dx, dy, side);

      if (sub > worst)
        worst = sub;
    }
  }

  return worst;
}

//
// FitPartition
//
// The NODES lump only holds whole numbers.  Cutting the fractions off
// the ends of a line turns it, and far from the line the segs end up on
// the wrong side.  So for such a line, take whole points close to the
// true line inside the node, and keep the two that leave the segs of
// both children the least on the wrong side.
//
#define FIT_BUCKETS   16
#define FIT_MAX_SPAN  16384

static void FitPartition(node_t *node, seg_t *best,
    superblock_t *lefts, superblock_t *rights)
{
  linedef_t *L = best->linedef;

  float_g sx = best->side ? L->end->x : L->start->x;
  float_g sy = best->side ? L->end->y : L->start->y;
  float_g ex = best->side ? L->start->x : L->end->x;
  float_g ey = best->side ? L->start->y : L->end->y;

  float_g lx = ex - sx;
  float_g ly = ey - sy;

  int steep = (fabs(ly) > fabs(lx));

  int cand_a[FIT_BUCKETS];
  int cand_b[FIT_BUCKETS];
  float_g cand_err[FIT_BUCKETS];

  float_g best_err;

  int lo, hi, mid;
  int i, j, t;

  if (sx == floor(sx) && sy == floor(sy) && ex == floor(ex) && ey == floor(ey))
    return;

  best_err = MAX(PartitionError(rights, node->x, node->y, node->dx, node->dy, +1),
                 PartitionError(lefts,  node->x, node->y, node->dx, node->dy, -1));

  if (steep)
  {
    lo = MIN(node->l.bounds.miny, node->r.bounds.miny);
    hi = MAX(node->l.bounds.maxy, node->r.bounds.maxy);
    mid = (int) floor((sy + ey) / 2);
  }
  else
  {
    lo = MIN(node->l.bounds.minx, node->r.bounds.minx);
    hi = MAX(node->l.bounds.maxx, node->r.bounds.maxx);
    mid = (int) floor((sx + ex) / 2);
  }

  lo = MAX(lo, mid - FIT_MAX_SPAN / 2);
  hi = MIN(hi, mid + FIT_MAX_SPAN / 2);

  for (i=0; i < FIT_BUCKETS; i++)
    cand_err[i] = -1;

  // the best whole point of each part of the line
  for (t=lo; t <= hi; t++)
  {
    float_g other = steep ? sx + (t - sy) * lx / ly : sy + (t - sx) * ly / lx;
    float_g b = floor(other + 0.5);
    float_g err = fabs(b - other);

    i = (t - lo) * FIT_BUCKETS / (hi - lo + 1);

    if (cand_err[i] < 0 || err < cand_err[i])
    {
      cand_err[i] = err;
      cand_a[i] = t;
      cand_b[i] = (int) b;
    }
  }

  // the two that work best
  for (i=0; i < FIT_BUCKETS; i++)
  for (j=i+1; j < FIT_BUCKETS; j++)
  {
    int x1, y1, dx, dy;
    float_g err;

    if (cand_err[i] < 0 || cand_err[j] < 0)
      continue;

    x1 = steep ? cand_b[i] : cand_a[i];
    y1 = steep ? cand_a[i] : cand_b[i];
    dx = (steep ? cand_b[j] : cand_a[j]) - x1;
    dy = (steep ? cand_a[j] : cand_b[j]) - y1;

    // keep the direction of the line, or the children would swap
    if (dx * lx + dy * ly < 0)
    {
      x1 += dx;
      y1 += dy;
      dx = -dx;
      dy = -dy;
    }

    err = MAX(PartitionError(rights, x1, y1, dx, dy, +1),
              PartitionError(lefts,  x1, y1, dx, dy, -1));

    if (err < best_err)
    {
      best_err = err;

      node->x = x1;
      node->y = y1;
      node->dx = dx;
      node->dy = dy;
      node->too_long = 0;
    }
  }
}

//
// BuildNodes
//
glbsp_ret_e BuildNodes(superblock_t *seg_list, 
    node_t ** N, subsec_t ** S, int depth, const bbox_t *bbox)
{
  node_t *node;
  seg_t *best;
  seg_t n64_part;
  vertex_t n64_start, n64_end;
  boolean_g artificial = FALSE;
  boolean_g n64_bad_x = FALSE, n64_bad_y = FALSE;
  double n64_over_x = 0.0, n64_over_y = 0.0;

  superblock_t *rights;
  superblock_t *lefts;

  intersection_t *cut_list;

  glbsp_ret_e ret;

  *N = NULL;
  *S = NULL;

  if (cur_comms->cancelled)
    return GLBSP_E_Cancelled;

# if DEBUG_BUILDER
  PrintDebug("Build: BEGUN @ %d\n", depth);
  DebugShowSegs(seg_list);
# endif

  /* pick best node to use.  None indicates convexicity */
  best = PickNode(seg_list, depth, bbox);

  if (best == NULL)
  {
    if (cur_comms->cancelled)
      return GLBSP_E_Cancelled;

    if (!cur_info || !cur_info->n64 ||
        N64SubsecFits(seg_list, &n64_bad_x, &n64_bad_y,
                      &n64_over_x, &n64_over_y))
    {
#     if DEBUG_BUILDER
      PrintDebug("Build: CONVEX\n");
#     endif

      *S = CreateSubsec(seg_list);
      return GLBSP_E_OK;
    }

    if (!N64MakePartition(seg_list, &n64_part, &n64_start, &n64_end,
                          n64_bad_x, n64_bad_y, n64_over_x, n64_over_y))
    {
      SetErrorMsg("-n64 cannot subdivide an oversized subsector near (%1.0f,%1.0f).\n"
          "The subsector is too small to cut on the axis that overflows.",
          (bbox->minx + bbox->maxx) / 2.0,
          (bbox->miny + bbox->maxy) / 2.0);
      return GLBSP_E_Unknown;
    }

    best = &n64_part;
    artificial = TRUE;
    PrintVerbose("N64: Adding an artificial BSP partition to keep flat texture coordinates in range.\n");
  }

# if DEBUG_BUILDER
  PrintDebug("Build: PARTITION %p (%1.0f,%1.0f) -> (%1.0f,%1.0f)\n",
      best, best->start->x, best->start->y, best->end->x, best->end->y);
# endif

  /* create left and right super blocks */
  lefts  = (superblock_t *) NewSuperBlock();
  rights = (superblock_t *) NewSuperBlock();

  lefts->x1 = rights->x1 = seg_list->x1;
  lefts->y1 = rights->y1 = seg_list->y1;
  lefts->x2 = rights->x2 = seg_list->x2;
  lefts->y2 = rights->y2 = seg_list->y2;

  /* divide the segs into two lists: left & right */
  cut_list = NULL;

  SeparateSegs(seg_list, best, lefts, rights, &cut_list);

  /* sanity checks... */
  if (rights->real_num + rights->mini_num == 0)
    InternalError("Separated seg-list has no RIGHT side");

  if (lefts->real_num + lefts->mini_num == 0)
    InternalError("Separated seg-list has no LEFT side");

  DisplayTicker();

  /* -n64: every subsector needs a real seg (the engine reads its sector from
     one).  If this artificial cut would leave one side with only minisegs, the
     new cut is made of a real helper linedef instead (see MakeHelperLine). */
  n64_helper_lines = (artificial && (rights->real_num == 0 || lefts->real_num == 0));

  AddMinisegs(best, lefts, rights, cut_list);

  n64_helper_lines = FALSE;

  *N = node = NewNode();

  if (artificial || !best->linedef)
  {
    node->x  = (int)best->start->x;
    node->y  = (int)best->start->y;
    node->dx = (int)best->end->x - node->x;
    node->dy = (int)best->end->y - node->y;
  }
  else if (best->side == 0)
  {
    //villsa - added type casting to shut up the compiler
    node->x  = (int)best->linedef->start->x;
    node->y  = (int)best->linedef->start->y;
    node->dx = (int)best->linedef->end->x - node->x;
    node->dy = (int)best->linedef->end->y - node->y;
  }
  else  /* left side */
  {
    node->x  = (int)best->linedef->end->x;
    node->y  = (int)best->linedef->end->y;
    node->dx = (int)best->linedef->start->x - node->x;
    node->dy = (int)best->linedef->start->y - node->y;
  }

  /* check for really long partition (overflows dx,dy in NODES) */
  if (best->p_length >= 30000)
  {
    if (node->dx && node->dy && ((node->dx & 1) || (node->dy & 1)))
    {
      PrintMiniWarn("Loss of accuracy on VERY long node: "
          "(%d,%d) -> (%d,%d)\n", node->x, node->y, 
          node->x + node->dx, node->y + node->dy);
    }

    node->too_long = 1;
  }

  /* find limits of vertices */
  FindLimits(lefts,  &node->l.bounds);
  FindLimits(rights, &node->r.bounds);

  /* the NODES lump only holds whole numbers: pick the whole-number line which
     keeps the segs of both sides closest to their own side (see FitPartition) */
  if (!artificial && best->linedef)
    FitPartition(node, best, lefts, rights);

# if DEBUG_BUILDER
  PrintDebug("Build: Going LEFT\n");
# endif

  ret = BuildNodes(lefts,  &node->l.node, &node->l.subsec, depth+1,
      &node->l.bounds);
  FreeSuper(lefts);

  if (ret != GLBSP_E_OK)
  {
    FreeSuper(rights);
    return ret;
  }

# if DEBUG_BUILDER
  PrintDebug("Build: Going RIGHT\n");
# endif

  ret = BuildNodes(rights, &node->r.node, &node->r.subsec, depth+1,
      &node->r.bounds);
  FreeSuper(rights);

# if DEBUG_BUILDER
  PrintDebug("Build: DONE\n");
# endif

  return ret;
}

//
// ClockwiseBspTree
//
void ClockwiseBspTree(node_t *root)
{
  int i;

  (void) root;

  DisplayTicker();

  for (i=0; i < num_subsecs; i++)
  {
    subsec_t *sub = LookupSubsec(i);

    ClockwiseOrder(sub);
    RenumberSubsecSegs(sub);

    // do some sanity checks
    SanityCheckClosed(sub);
    SanityCheckSameSector(sub);
    SanityCheckHasRealSeg(sub);
  }
}

static void NormaliseSubsector(subsec_t *sub)
{
  seg_t *new_head = NULL;
  seg_t *new_tail = NULL;

# if DEBUG_SUBSEC
  PrintDebug("Subsec: Normalising %d\n", sub->index);
# endif

  while (sub->seg_list)
  {
    // remove head
    seg_t *cur = sub->seg_list;
    sub->seg_list = cur->next;

    // only add non-minisegs to new list
    if (cur->linedef)
    {
      cur->next = NULL;

      if (new_tail)
        new_tail->next = cur;
      else
        new_head = cur;

      new_tail = cur;

      // this updated later
      cur->index = -1;
    }
    else
    {
#     if DEBUG_SUBSEC
      PrintDebug("Subsec: Removing miniseg %p\n", cur);
#     endif

      // set index to a really high value, so that SortSegs() will
      // move all the minisegs to the top of the seg array.
      cur->index = 1<<24;
    }
  }

  if (new_head == NULL)
    InternalError("Subsector %d normalised to being EMPTY", sub->index);

  sub->seg_list = new_head;
}

//
// NormaliseBspTree
//
void NormaliseBspTree(node_t *root)
{
  int i;

  (void) root;

  DisplayTicker();

  // unlink all minisegs from each subsector:

  num_complete_seg = 0;

  for (i=0; i < num_subsecs; i++)
  {
    subsec_t *sub = LookupSubsec(i);

    NormaliseSubsector(sub);
    RenumberSubsecSegs(sub);
  }
}


//
// N64FixLeafOrigins  (-n64)
//
// The engine takes the texture origin of a floor or ceiling from the FIRST
// vertex of its leaf, and the coordinates from it must stay inside signed
// 16 bits (+-1024 units, 5 fractional bits).  The split test predicts which
// vertex will be first, but a leaf is a ring, so after the tree is final any
// vertex can be made first.  If the first vertex does not work and another
// does, rotate the ring (the seg numbers stay in order, so SEGS and LEAFS
// stay in step).  A leaf where no vertex works is reported.
//
void N64FixLeafOrigins(void)
{
  int i, j, k, fixed = 0, hopeless = 0;

  for (i=0; i < num_subsecs; i++)
  {
    subsec_t *sub = LookupSubsec(i);
    int count = sub->seg_count, best = -1;
    seg_t **array;
    int *indices;
    seg_t *cur;

    if (count < 3)
      continue;

    array = (seg_t **) UtilCalloc(count * sizeof(seg_t *));
    indices = (int *) UtilCalloc(count * sizeof(int));

    for (cur=sub->seg_list, j=0; cur && j < count; cur=cur->next, j++)
    {
      array[j] = cur;
      indices[j] = cur->index;
    }

    if (j == count)
    {
      for (k=0; k < count && best < 0; k++)
      {
        double bx, by;
        boolean_g good = TRUE;

        /* the first entry stays a real seg when it is one now */
        if (array[0]->linedef && !array[k]->linedef)
          continue;

        bx = floor(N64FixedWorld(array[k]->start->x) / 64.0) * 64.0;
        by = floor(N64FixedWorld(array[k]->start->y) / 64.0) * 64.0;

        for (j=0; j < count && good; j++)
        {
          double s = (N64FixedWorld(array[j]->start->x) - bx) * 32.0;
          double t = (N64FixedWorld(array[j]->start->y) - by) * 32.0;
          if (s < -32767.0 || s > 32767.0 || t < -32767.0 || t > 32767.0)
            good = FALSE;
        }

        if (good)
          best = k;
      }

      if (best > 0)
      {
        /* rotate so that array[best] is first, keep the old numbering order */
        for (j=0; j < count; j++)
        {
          cur = array[(best + j) % count];
          cur->next = (j + 1 < count) ? array[(best + j + 1) % count] : NULL;
          cur->index = indices[j];
        }
        sub->seg_list = array[best];
        fixed++;
      }
      else if (best < 0)
        hopeless++;
    }

    UtilFree(array);
    UtilFree(indices);
  }

  if (fixed > 0)
    PrintVerbose("N64: Rotated the vertex order of %d leaves to keep flat texture coordinates in range.\n", fixed);
  if (hopeless > 0)
    PrintMiniWarn("N64: %d leaves still have flat texture coordinates out of range.\n", hopeless);
}

//
// CompactBspTree
//
// Doom 64's own node builder never splits the back seg of a two-sided
// linedef just because the *front* seg was split by a partition line
// that lives in a different branch of the tree.  glBSP does (the
// "partner" split is required for watertight GL subsectors), and this
// leaves many segs of one linedef sitting side by side in the very same
// subsector, joined by a vertex that no longer serves any purpose.  The
// same thing happens to the minisegs along a partition line.
//
// Here every run of consecutive segs inside a subsector that continue
// one another in a straight line is merged back into a single seg
// (for real segs: same linedef and same side; for minisegs: collinear).
// Vertices that become unreferenced are afterwards left out of the
// VERTEXES lump (see PutVertices).
//

int compact_stat_segs  = 0;
int compact_stat_minis = 0;

#define COMPACT_EPS  (1.0 / 128.0)

static int CompactCanMerge(seg_t *a, seg_t *b)
{
  double dx, dy, len, dist, dot;

  // they must be joined end to start
  if (a->end != b->start)
    return FALSE;

  if (a->linedef || b->linedef)
  {
    // real segs: must be pieces of the very same side of a linedef
    return (a->linedef == b->linedef && a->side == b->side);
  }

  // two minisegs: merge when the middle vertex lies on the straight
  // line from a's start to b's end (and we do not double back).
  dx  = b->end->x - a->start->x;
  dy  = b->end->y - a->start->y;
  len = sqrt(dx*dx + dy*dy);

  if (len < COMPACT_EPS)
    return FALSE;

  dist = ((a->end->x - a->start->x) * dy - (a->end->y - a->start->y) * dx) / len;

  if (fabs(dist) > COMPACT_EPS)
    return FALSE;

  dot = (a->end->x - a->start->x) * dx + (a->end->y - a->start->y) * dy;

  if (dot <= 0)
    return FALSE;

  dot = (b->end->x - b->start->x) * dx + (b->end->y - b->start->y) * dy;

  return (dot > 0);
}

static void CompactDrop(seg_t *seg)
{
  // never written: PutSegs() skips minisegs and degenerates, and the
  // huge index sorts it behind every real seg.
  seg->degenerate = 1;
  seg->index = 1 << 24;
  seg->next = NULL;
}

static void CompactSubsector(subsec_t *sub)
{
  seg_t **in, **out;
  seg_t *cur;
  int n = 0, m = 0, i;

  for (cur=sub->seg_list; cur; cur=cur->next)
    n++;

  if (n < 4)
    return;

  in  = (seg_t **) UtilCalloc(2 * n * sizeof(seg_t *));
  out = in + n;

  for (cur=sub->seg_list, i=0; cur; cur=cur->next)
    in[i++] = cur;

  for (i=0; i < n; i++)
  {
    seg_t *a = in[i];

    if (m > 0 && CompactCanMerge(out[m-1], a))
    {
      if (a->linedef) compact_stat_segs++; else compact_stat_minis++;

      out[m-1]->end = a->end;
      RecomputeSeg(out[m-1]);
      CompactDrop(a);
      continue;
    }

    out[m++] = a;
  }

  // the list is a closed loop: the last piece may continue the first
  if (m > 3 && CompactCanMerge(out[m-1], out[0]))
  {
    if (out[0]->linedef) compact_stat_segs++; else compact_stat_minis++;

    out[m-1]->end = out[0]->end;
    RecomputeSeg(out[m-1]);
    CompactDrop(out[0]);

    for (i=1; i < m; i++)
      out[i-1] = out[i];

    m--;
  }

  if (m < n)
  {
    for (i=0; i < m-1; i++)
      out[i]->next = out[i+1];

    out[m-1]->next = NULL;
    sub->seg_list = out[0];
    sub->seg_count = m;
  }

  UtilFree(in);
}

//
// ComputeTreeScore
//
// Estimate (in bytes) the size of the lumps that depend on the shape of
// the BSP tree: VERTEXES (new vertices only), SEGS (weighted double),
// SSECTORS, NODES and LEAFS.  Used to compare trial builds.  Call after CompactBspTree().
//
long ComputeTreeScore(void)
{
  long score = 0;
  int i;

  for (i=0; i < num_vertices; i++)
  {
    vertex_t *v = LookupVertex(i);

    if ((v->index & IS_GL_VERTEX) && v->used)
      score += sizeof(raw_vertex_t);
  }

  for (i=0; i < num_subsecs; i++)
  {
    subsec_t *sub = LookupSubsec(i);
    seg_t *seg;

    score += sizeof(raw_subsec_t) + 2;

    for (seg=sub->seg_list; seg; seg=seg->next)
    {
      score += 4;   // LEAFS entry

      // segs are counted double: besides their bytes, every seg costs
      // time when the level is rendered and collided against
      if (seg->linedef && !seg->degenerate)
        score += 2 * sizeof(raw_seg_t);
    }
  }

  score += (long) num_nodes * 28;

  return score;
}

void CompactBspTree(node_t *root)
{
  int i;
  seg_t *seg;

  (void) root;

  DisplayTicker();

  for (i=0; i < num_vertices; i++)
    LookupVertex(i)->used = 0;

  for (i=0; i < num_subsecs; i++)
    CompactSubsector(LookupSubsec(i));

  for (i=0; i < num_vertices; i++)
    LookupVertex(i)->used = 0;

  // (new vertices are not in lev_vertices as a flat list in every
  // configuration, so mark through the subsectors rather than counting)
  for (i=0; i < num_subsecs; i++)
  {
    subsec_t *sub = LookupSubsec(i);

    for (seg=sub->seg_list; seg; seg=seg->next)
    {
      seg->start->used = 1;
      seg->end->used = 1;
    }
  }
}

//---------------------------------------------------------------------------
//
//    This message has been taken, complete, from OBJECTS.C in DEU5beta
//    source.  It outlines the method used here to pick the nodelines.
//
// IF YOU ARE WRITING A DOOM EDITOR, PLEASE READ THIS:
//
// I spent a lot of time writing the Nodes builder.  There are some bugs in
// it, but most of the code is OK.  If you steal any ideas from this program,
// put a prominent message in your own editor to make it CLEAR that some
// original ideas were taken from DEU.  Thanks.
//
// While everyone was talking about LineDefs, I had the idea of taking only
// the Segs into account, and creating the Segs directly from the SideDefs.
// Also, dividing the list of Segs in two after each call to CreateNodes makes
// the algorithm faster.  I use several other tricks, such as looking at the
// two ends of a Seg to see on which side of the nodeline it lies or if it
// should be split in two.  I took me a lot of time and efforts to do this.
//
// I give this algorithm to whoever wants to use it, but with this condition:
// if your program uses some of the ideas from DEU or the whole algorithm, you
// MUST tell it to the user.  And if you post a message with all or parts of
// this algorithm in it, please post this notice also.  I don't want to speak
// legalese; I hope that you understand me...  I kindly give the sources of my
// program to you: please be kind with me...
//
// If you need more information about this, here is my E-mail address:
// Raphael.Quinet@eed.ericsson.se (Raphael Quinet).
//
// Short description of the algorithm:
//   1 - Create one Seg for each SideDef: pick each LineDef in turn.  If it
//       has a "first" SideDef, then create a normal Seg.  If it has a
//       "second" SideDef, then create a flipped Seg.
//   2 - Call CreateNodes with the current list of Segs.  The list of Segs is
//       the only argument to CreateNodes.
//   3 - Save the Nodes, Segs and SSectors to disk.  Start with the leaves of
//       the Nodes tree and continue up to the root (last Node).
//
// CreateNodes does the following:
//   1 - Pick a nodeline amongst the Segs (minimize the number of splits and
//       keep the tree as balanced as possible).
//   2 - Move all Segs on the right of the nodeline in a list (segs1) and do
//       the same for all Segs on the left of the nodeline (in segs2).
//   3 - If the first list (segs1) contains references to more than one
//       Sector or if the angle between two adjacent Segs is greater than
//       180 degrees, then call CreateNodes with this (smaller) list.
//       Else, create a SubSector with all these Segs.
//   4 - Do the same for the second list (segs2).
//   5 - Return the new node (its two children are already OK).
//
// Each time CreateSSector is called, the Segs are put in a global list.
// When there is no more Seg in CreateNodes' list, then they are all in the
// global list and ready to be saved to disk.
//
