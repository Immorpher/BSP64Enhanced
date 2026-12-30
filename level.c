//------------------------------------------------------------------------
// LEVEL : Level structure read/write functions.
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
//  Portions based on ZDBSP code (C) 2002,2003 Randy Heit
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
#include <stdint.h>

#include "analyze.h"
#include "blockmap.h"
#include "level.h"
#include "false_surface.h"
#include "node.h"
#include "reject.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"


#define DEBUG_LOAD      0
#define DEBUG_BSP       0

#define ALLOC_BLKNUM  1024


// per-level variables




#define LEVELARRAY(TYPE, BASEVAR, NUMVAR)  \
    TYPE ** BASEVAR = NULL;  \
    int NUMVAR = 0;


LEVELARRAY(vertex_t,  lev_vertices,   num_vertices)
LEVELARRAY(linedef_t, lev_linedefs,   num_linedefs)
LEVELARRAY(sidedef_t, lev_sidedefs,   num_sidedefs)
LEVELARRAY(sector_t,  lev_sectors,    num_sectors)
static const raw_thing_t *level_things;
int num_things = 0;

static LEVELARRAY(seg_t,     segs,       num_segs)
static LEVELARRAY(subsec_t,  subsecs,    num_subsecs)
int num_nodes;
static int num_wall_tips;

int num_complete_seg = 0;


/* ----- allocation routines ---------------------------- */

// Source geometry may be pruned individually. BSP records, on the other
// hand, are only released together at the end of a build (including trials).
// Use typed blocks for the latter so every record has a stable, aligned
// address and starts zeroed, without a heap allocation for each object.
#define POOL_BLKNUM 256

#define DEFINE_LEVEL_POOL(TYPE, NAME, NUMVAR) \
  typedef struct NAME##Block_s { \
    struct NAME##Block_s *next; \
    TYPE records[POOL_BLKNUM]; \
  } NAME##Block; \
  static NAME##Block *NAME##Blocks; \
  static TYPE *Alloc##NAME(void) \
  { \
    int slot = NUMVAR % POOL_BLKNUM; \
    if (slot == 0) \
    { \
      NAME##Block *block = UtilCalloc(sizeof(*block)); \
      block->next = NAME##Blocks; \
      NAME##Blocks = block; \
    } \
    NUMVAR++; \
    return &NAME##Blocks->records[slot]; \
  } \
  static void Free##NAME##Blocks(void) \
  { \
    while (NAME##Blocks) \
    { \
      NAME##Block *block = NAME##Blocks; \
      NAME##Blocks = block->next; \
      UtilFree(block); \
    } \
    NUMVAR = 0; \
  }

DEFINE_LEVEL_POOL(seg_t, Seg, num_segs)
DEFINE_LEVEL_POOL(subsec_t, Subsec, num_subsecs)
DEFINE_LEVEL_POOL(node_t, Node, num_nodes)
DEFINE_LEVEL_POOL(wall_tip_t, WallTip, num_wall_tips)

// Indexed records retain their original pointer arrays and indexing order.
// Nodes and wall tips only need their linked/tree references and count.
#define GROW_INDEX(TYPE, BASEVAR, NUMVAR) \
  if ((NUMVAR % ALLOC_BLKNUM) == 0) \
    BASEVAR = UtilRealloc(BASEVAR, (NUMVAR + ALLOC_BLKNUM) * sizeof(TYPE *))

#define ALLOC_INDEXED(TYPE, BASEVAR, NUMVAR) \
{ \
  GROW_INDEX(TYPE, BASEVAR, NUMVAR); \
  BASEVAR[NUMVAR] = UtilCalloc(sizeof(TYPE)); \
  return BASEVAR[NUMVAR++]; \
}

vertex_t *NewVertex(void)
  ALLOC_INDEXED(vertex_t, lev_vertices, num_vertices)

linedef_t *NewLinedef(void)
  ALLOC_INDEXED(linedef_t, lev_linedefs, num_linedefs)

sidedef_t *NewSidedef(void)
  ALLOC_INDEXED(sidedef_t, lev_sidedefs, num_sidedefs)

sector_t *NewSector(void)
  ALLOC_INDEXED(sector_t, lev_sectors, num_sectors)

seg_t *NewSeg(void)
{
  int index = num_segs;
  GROW_INDEX(seg_t, segs, index);
  return segs[index] = AllocSeg();
}

subsec_t *NewSubsec(void)
{
  int index = num_subsecs;
  GROW_INDEX(subsec_t, subsecs, index);
  return subsecs[index] = AllocSubsec();
}

node_t *NewNode(void)
{
  return AllocNode();
}

wall_tip_t *NewWallTip(void)
{
  return AllocWallTip();
}


/* ----- free routines ---------------------------- */

#define FREE_INDEXED(BASEVAR, NUMVAR) \
{ \
  int i; \
  for (i=0; i < NUMVAR; i++) \
    UtilFree(BASEVAR[i]); \
  free(BASEVAR); \
  BASEVAR = NULL; NUMVAR = 0; \
}

static void FreeVertices(void)
  FREE_INDEXED(lev_vertices, num_vertices)

static void FreeLinedefs(void)
  FREE_INDEXED(lev_linedefs, num_linedefs)

static void FreeSidedefs(void)
  FREE_INDEXED(lev_sidedefs, num_sidedefs)

static void FreeSectors(void)
  FREE_INDEXED(lev_sectors, num_sectors)

static void FreeSegs(void)
{
  free(segs);
  segs = NULL;
  FreeSegBlocks();
}

static void FreeSubsecs(void)
{
  free(subsecs);
  subsecs = NULL;
  FreeSubsecBlocks();
}

/* ----- lookup routines ------------------------------ */

#define LOOKERUPPER(BASEVAR, NUMVAR, NAMESTR)  \
{  \
  if (index < 0 || index >= NUMVAR)  \
    FatalError("No such %s number #%d", NAMESTR, index);  \
    \
  return BASEVAR[index];  \
}

vertex_t *LookupVertex(int index)
  LOOKERUPPER(lev_vertices, num_vertices, "vertex")

linedef_t *LookupLinedef(int index)
  LOOKERUPPER(lev_linedefs, num_linedefs, "linedef")
  
sidedef_t *LookupSidedef(int index)
  LOOKERUPPER(lev_sidedefs, num_sidedefs, "sidedef")
  
sector_t *LookupSector(int index)
  LOOKERUPPER(lev_sectors, num_sectors, "sector")
  
void GetThingPosition(int index, int *x, int *y)
{
  if (index < 0 || index >= num_things)
    FatalError("No such thing number #%d", index);

  *x = SINT16(level_things[index].x);
  *y = SINT16(level_things[index].y);
}

subsec_t *LookupSubsec(int index)
  LOOKERUPPER(subsecs, num_subsecs, "subsector")
  

/* ----- reading routines ------------------------------ */


static const void *ReadLevelRecords(const char *name,const char *description,
    size_t record_size,int *count,int optional,const char *caller)
{
  lump_t *lump = FindLevelLump(name);
  *count = lump ? (int)(lump->length / record_size) : -1;

  if (!lump || *count == 0)
  {
    if (optional)
    {
      PrintWarn("Couldn't find any %s!\n", description);
      return NULL;
    }
    FatalError("Couldn't find any %s", description);
  }


# if DEBUG_LOAD
  PrintDebug("%s: num = %d\n", caller, *count);
# else
  (void)caller;
# endif
  return lump->data;
}

//
// GetVertices
//
static void GetVertices(void)
{
  int i, count;
  const raw_vertex_t *raw = ReadLevelRecords("VERTEXES","Vertices",
      sizeof(raw_vertex_t),&count,FALSE,__func__);

  for (i=0; i < count; i++, raw++)
  {
    vertex_t *vert = NewVertex();

    vert->x = (float_g) SINT32(raw->x) / D64_FIXED_SCALE;
    vert->y = (float_g) SINT32(raw->y) / D64_FIXED_SCALE;

    vert->index = i;
  }

  num_complete_seg = 0;
}

//
// GetSectors
//
static void GetSectors(void)
{
  int i, count;
  const raw_sector_t *raw = ReadLevelRecords("SECTORS","Sectors",
      sizeof(raw_sector_t),&count,FALSE,__func__);

  for (i=0; i < count; i++, raw++)
  {
    sector_t *sector = NewSector();

    sector->floor_h = SINT16(raw->floor_h);
    sector->ceil_h  = SINT16(raw->ceil_h);

	sector->floor_index = UINT16(raw->floor_index);
	sector->ceil_index = UINT16(raw->ceiling_index);

	sector->colors[0] = UINT16(raw->clr_ceiling);
	sector->colors[1] = UINT16(raw->clr_floor);
	sector->colors[2] = UINT16(raw->clr_thing);
	sector->colors[3] = UINT16(raw->clr_upper);
	sector->colors[4] = UINT16(raw->clr_lower);

    sector->special = UINT16(raw->special);
    sector->tag = UINT16(raw->tag);
	sector->flag = UINT16(raw->flag);

    /* sector indices never change */
    sector->index = i;

    sector->warned_facing = -1;
  }
}

//
// GetThings
//
static void GetThings(void)
{
  int count;
  level_things = ReadLevelRecords("THINGS","Things",
      sizeof(raw_thing_t),&count,TRUE,__func__);

  // THINGS is never rewritten by the native compiler. Borrow the loaded
  // bytes instead of allocating and decoding every thing on every trial.
  num_things = level_things ? count : 0;
}

//
// GetSidedefs
//
static void GetSidedefs(void)
{
  int i, count;
  const raw_sidedef_t *raw = ReadLevelRecords("SIDEDEFS","Sidedefs",
      sizeof(raw_sidedef_t),&count,FALSE,__func__);

  for (i=0; i < count; i++, raw++)
  {
    sidedef_t *side = NewSidedef();

    side->sector = (UINT16(raw->sector) == D64_NO_INDEX) ? NULL :
        LookupSector(UINT16(raw->sector));

    side->x_offset = SINT16(raw->x_offset);
    side->y_offset = SINT16(raw->y_offset);

	side->upper_index = UINT16(raw->upper_index);
	side->lower_index = UINT16(raw->lower_index);
	side->mid_index = UINT16(raw->mid_index);

    /* sidedef indices never change */
    side->index = i;
  }
}

// Lines with switches, scrolling textures or tags must not be
// automatically merged. An action/macro with decal flags can also
// change a sidedef's texture at runtime.
static int LineProtectsSidedef(const linedef_t *line)
{
  int changes_texture = (line->action_type != 0 || (line->use_type & LINEUSE_MACRO)) &&
      (line->flags & (LINEFLAG_DECAL_UPPER | LINEFLAG_DECAL_LOWER));

  return changes_texture || line->tag != 0 ||
      (line->render_flags & (LINEFLAG_SCROLL_MASK | LINEFLAG_DISPLAY_LOWER)) ||
      (line->flags & LINEFLAG_DISPLAY_UPPER);
}

// Collect merge policy across all references to a sidedef. The first
// explicit reference supplies its tag, overriding any automatic protection.
static void SetSidedefMergeInfo(sidedef_t *side, const linedef_t *line)
{
  if (side->merge_policy == SIDE_MERGE_FORCED)
    return;

  if ((line->texture_flags & LINEFLAG_COMB_SIDEDEF) ||
      EnhancedMergeSides(line->source_index))
  {
    side->merge_policy = SIDE_MERGE_FORCED;
    side->merge_tag = line->tag;
  }
  else if (LineProtectsSidedef(line))
  {
    side->merge_policy = SIDE_MERGE_PROTECTED;
  }
}

static sidedef_t *ReadLineSidedef(uint16_g num, const linedef_t *line)
{
  sidedef_t *side;

  if (num == D64_NO_INDEX)
    return NULL;

  if ((int)num >= num_sidedefs && (sint16_g)(num) < 0)
    return NULL;

  side = LookupSidedef(num);
  if (side)
  {
    side->ref_count++;
    SetSidedefMergeInfo(side, line);
  }

  return side;
}

//
// GetLinedefs
//
static void GetLinedefs(void)
{
  int i, count;
  const raw_linedef_t *raw = ReadLevelRecords("LINEDEFS","Linedefs",
      sizeof(raw_linedef_t),&count,FALSE,__func__);

  for (i=0; i < count; i++, raw++)
  {
    linedef_t *line;

    vertex_t *start = LookupVertex(UINT16(raw->start));
    vertex_t *end   = LookupVertex(UINT16(raw->end));

    start->ref_count++;
    end->ref_count++;

    line = NewLinedef();
    line->source_index = i;

    line->start = start;
    line->end   = end;

    /* check for zero-length line */
    line->zero_len = (fabs(start->x - end->x) < DIST_EPSILON) && 
        (fabs(start->y - end->y) < DIST_EPSILON);

    line->flags = UINT16(raw->flags);
	line->render_flags = UINT8(raw->renderflags);
	line->texture_flags = UINT8(raw->textureflags);
	line->action_type = UINT8(raw->type);
	line->use_type = UINT8(raw->usetype);

    line->tag  = UINT16(raw->tag);

    line->two_sided = (line->flags & LINEFLAG_TWO_SIDED) ? TRUE : FALSE;

    line->right = ReadLineSidedef(UINT16(raw->sidedef1), line);
    line->left  = ReadLineSidedef(UINT16(raw->sidedef2), line);

    line->self_ref = (line->left && line->right &&
        (line->left->sector == line->right->sector));

    line->index = i;
  }
}

static INLINE_G int TransformSegDist(const seg_t *seg)
{
  float_g sx = seg->side ? seg->linedef->end->x : seg->linedef->start->x;
  float_g sy = seg->side ? seg->linedef->end->y : seg->linedef->start->y;

  // nearest whole number: smallest texture misalignment between the
  // pieces of a split wall (error of at most half a unit, no bias)
  return (int) floor(UtilComputeDist(seg->start->x - sx, seg->start->y - sy) + 0.5);
}

static INLINE_G int TransformAngle(angle_g angle)
{
  int result;
  
  result = (int)(angle * D64_ANGLE_TURN / 360.0);
  
  if (result < 0)
    result += D64_ANGLE_TURN;

  return (result & D64_ANGLE_MASK);
}

static int SegCompare(const void *p1, const void *p2)
{
  const seg_t *A = ((const seg_t **) p1)[0];
  const seg_t *B = ((const seg_t **) p2)[0];

  if (A->index < 0)
    InternalError("Seg %p never reached a subsector !", A);

  if (B->index < 0)
    InternalError("Seg %p never reached a subsector !", B);

  return (A->index - B->index);
}


/* ----- writing routines ------------------------------ */


// 16.16 fixed point, rounded to nearest.  Truncating made a computed
// coordinate like 37.9999999 come out as 37.99998 (whole part 37), and the
// engine only looks at the whole part when it decides which side of a
// partition a point is on.
static INLINE_G int VertexFixed(double v)
{
  return (int) floor(v * D64_FIXED_SCALE + 0.5);
}

// number of vertices that the Doom 64 engine can index
#ifndef VERTEX_SOFT_LIMIT
#define VERTEX_SOFT_LIMIT  D64_SIGNED_INDEX_CAPACITY   // signed 16-bit index (original engine)
#endif
#ifndef VERTEX_HARD_LIMIT
#define VERTEX_HARD_LIMIT  D64_UNSIGNED_INDEX_CAPACITY   // unsigned 16-bit index (file format)
#endif

//
// Vertices made by splitting a seg that land within 1/256 of a whole number are
// written on the whole number.  The engine draws a vertex as (x >> 16), so
// 1103.996 would be drawn at 1103 next to a neighbour at 1104.  This is done
// when the vertices are written, after the tree is finished, so it cannot change
// how the tree is built; 1/256 is inside the 1/128 DIST_EPSILON, so a seg still
// lies on its line as far as the tool is concerned.
//
#define SNAP_EPSILON  (1.0 / 256.0)

static float_g SnapNearWhole(float_g value)
{
  float_g whole = floor(value + 0.5);

  return (fabs(value - whole) <= SNAP_EPSILON) ? whole : value;
}

// Inspired by ZDBSP vertex reuse; hash encoded coordinates, not the working
// floating point positions.
static unsigned VertexOutputSlot(lump_t *lump, const raw_vertex_t *raw,
    const int *table, unsigned mask)
{
  unsigned h = UtilVertexHash(raw->x, raw->y) & mask;

  while (table[h])
  {
    const raw_vertex_t *old = (const raw_vertex_t *)lump->data + table[h] - 1;
    if (old->x == raw->x && old->y == raw->y)
      break;
    h = (h + 1) & mask;
  }
  return h;
}

static void CheckOutputLimit(int count,int soft_limit,int hard_limit,int flag)
{
  if (count > hard_limit)
    MarkHardFailure(flag);
  else if (count > soft_limit)
    MarkSoftFailure(flag);
}

static void CheckRecordLimit(int count,int flag)
{
  CheckOutputLimit(count,D64_SIGNED_RECORD_LIMIT,D64_UNSIGNED_RECORD_LIMIT,flag);
}

static void PutVertices(void)
{
  int count, i, real_vert_num, reused = 0;
  lump_t *lump;
  unsigned capacity = 16;
  int *table;


  lump = CreateLevelLump("VERTEXES");
  while (capacity / 2 < (unsigned)num_vertices)
    capacity *= 2;
  table = UtilCalloc((size_t)capacity * sizeof(*table));

  for (i=0, count=0; i < num_vertices; i++)
  {
    raw_vertex_t raw;
    vertex_t *vert = lev_vertices[i];

    if (vert->generated)
      continue;

    raw.x = SINT32(VertexFixed(vert->x));
    raw.y = SINT32(VertexFixed(vert->y));

    // Keep every authored vertex and its index, even if it coincides with
    // another. Only generated vertices are eligible for output deduplication.
    unsigned slot = VertexOutputSlot(lump, &raw, table, capacity - 1);
    if (!table[slot])
      table[slot] = count + 1;
    AppendLevelLump(lump, &raw, sizeof(raw));

    count++;
  }

  real_vert_num = count;

  {
    int generated_count = 0;

    for (i=0; i < num_vertices; i++)
    {
      raw_vertex_t raw;
      vertex_t *vert = lev_vertices[i];

      if (!vert->generated)
        continue;

      // vertices left over after CompactBspTree() are dropped
      if (! vert->used)
      {
        vert->index = 0;   // never referenced by anything written
        continue;
      }

      raw.x = SINT32(VertexFixed(SnapNearWhole(vert->x)));
      raw.y = SINT32(VertexFixed(SnapNearWhole(vert->y)));
      // Share exact encoded coordinates only after the tree is finished.
      // Wall tips, sector ownership and BSP construction stay independent.
      unsigned slot = VertexOutputSlot(lump, &raw, table, capacity - 1);
      if (table[slot])
      {
        vert->index = table[slot] - 1;
        reused++;
        continue;
      }

      vert->index = real_vert_num + generated_count;
      table[slot] = vert->index + 1;
      generated_count++;

      AppendLevelLump(lump, &raw, sizeof(raw));
    }
    count = real_vert_num + generated_count;
  }

  UtilFree(table);
  if (reused)
    PrintVerbose("Reused %d identical generated vertices (saved %d bytes)\n",
        reused, reused * (int)sizeof(raw_vertex_t));

  // Vertex numbers are int16 in the Doom 64 engine (the original reads
  // them as signed shorts), so only indices 0..32767 are valid there.
  // The file format itself has 16 bits for the number.
  CheckOutputLimit(count,VERTEX_SOFT_LIMIT,VERTEX_HARD_LIMIT,LIMIT_VERTEXES);
}

static void PutLeafs(void)
{
	lump_t *lump;
	int i = 0;
	int j = 0;
	int idx = 0;


	lump = CreateLevelLump("LEAFS");

	for(i = 0; i < num_subsecs; i++)
	{
		subsec_t *sub = subsecs[i];
		seg_t *seg;
		AppendLevelLump(lump, &sub->seg_count, 2);

		seg = sub->seg_list;

		for(j = 0; j < sub->seg_count; j++)
		{
			vertex_t *vert;
			static const uint16_g miniseg = D64_NO_INDEX;
			int v;

			vert = seg->start;
			v = vert->index;

			//printf("%i : %i %i\n", seg->index, seg->start->index, seg->end->index);

			AppendLevelLump(lump, &v, 2);
			if(seg->linedef)
			{
				AppendLevelLump(lump, &idx, 2);
				idx++;
			}
			else
				AppendLevelLump(lump, &miniseg, 2);

			seg = seg->next;
		}
	}
}

static void PutSectors(void)
{
  int i;
  lump_t *lump = CreateLevelLump("SECTORS");


  for (i=0; i < num_sectors; i++)
  {
    raw_sector_t raw;
    sector_t *sector = lev_sectors[i];

    raw.floor_h = SINT16(sector->floor_h);
    raw.ceil_h  = SINT16(sector->ceil_h);

	raw.floor_index = UINT16(sector->floor_index);
	raw.ceiling_index = UINT16(sector->ceil_index);

	raw.clr_ceiling = UINT16(sector->colors[0]);
	raw.clr_floor = UINT16(sector->colors[1]);
	raw.clr_thing = UINT16(sector->colors[2]);
	raw.clr_upper = UINT16(sector->colors[3]);
	raw.clr_lower = UINT16(sector->colors[4]);

    raw.special = UINT16(sector->special);
    raw.tag = UINT16(sector->tag);
	raw.flag = UINT16(sector->flag);

    AppendLevelLump(lump, &raw, sizeof(raw));
  }

  CheckRecordLimit(num_sectors,LIMIT_SECTORS);
}

static void PutSidedefs(void)
{
  int i;
  lump_t *lump = CreateLevelLump("SIDEDEFS");


  for (i=0; i < num_sidedefs; i++)
  {
    raw_sidedef_t raw;
    sidedef_t *side = lev_sidedefs[i];

    raw.sector = (side->sector == NULL) ? UINT16(D64_NO_INDEX) :
        UINT16(side->sector->index);

    raw.x_offset = SINT16(side->x_offset);
    raw.y_offset = SINT16(side->y_offset);

	raw.upper_index = UINT16(side->upper_index);
	raw.lower_index = UINT16(side->lower_index);
	raw.mid_index = UINT16(side->mid_index);
 
    AppendLevelLump(lump, &raw, sizeof(raw));
  }

  CheckRecordLimit(num_sidedefs,LIMIT_SIDEDEFS);
}

static void PutLinedefs(void)
{
  int i;
  lump_t *lump = CreateLevelLump("LINEDEFS");


  for (i=0; i < num_linedefs; i++)
  {
    raw_linedef_t raw;
    linedef_t *line = lev_linedefs[i];

    raw.start = UINT16(line->start->index);
    raw.end   = UINT16(line->end->index);

    raw.flags = UINT16(line->flags);

	raw.renderflags = UINT8(line->render_flags);
	raw.textureflags = UINT8(line->texture_flags);
	raw.type = UINT8(line->action_type);
	raw.usetype = UINT8(line->use_type);

    raw.tag   = UINT16(line->tag);

    raw.sidedef1 = line->right ? UINT16(line->right->index) : D64_NO_INDEX;
    raw.sidedef2 = line->left  ? UINT16(line->left->index)  : D64_NO_INDEX;

    AppendLevelLump(lump, &raw, sizeof(raw));
  }

  CheckRecordLimit(num_linedefs,LIMIT_LINEDEFS);
}

static raw_seg_t EncodeSeg(const vertex_t *start,const vertex_t *end,
    int line,int side,angle_g angle,int dist)
{
  raw_seg_t raw;
  raw.start = UINT16(start->index);
  raw.end = UINT16(end->index);
  raw.angle = UINT16(TransformAngle(angle));
  raw.linedef = UINT16(line);
  raw.flip = UINT16(side);
  raw.dist = UINT16(dist);
  return raw;
}

static void PutSegs(void)
{
  int i, count;
  lump_t *lump = CreateLevelLump("SEGS");


  // sort segs into ascending index
  qsort(segs, num_segs, sizeof(seg_t *), SegCompare);

  for (i=0, count=0; i < num_segs; i++)
  {
    raw_seg_t raw;
    seg_t *seg = segs[i];

    // ignore minisegs and degenerate segs
    if (! seg->linedef || seg->degenerate)
      continue;

    raw = EncodeSeg(seg->start,seg->end,seg->linedef->index,seg->side,
                    seg->p_angle,TransformSegDist(seg));

    AppendLevelLump(lump, &raw, sizeof(raw));

    count++;

#   if DEBUG_BSP
    PrintDebug("PUT SEG: %04X  Vert %04X->%04X  Line %04X %s  "
        "Angle %04X  (%1.1f,%1.1f) -> (%1.1f,%1.1f)\n", seg->index,
        UINT16(raw.start), UINT16(raw.end), UINT16(raw.linedef), 
        seg->side ? "L" : "R", UINT16(raw.angle), 
        seg->start->x, seg->start->y, seg->end->x, seg->end->y);
#   endif
  }

  if (count != num_complete_seg)
    InternalError("PutSegs miscounted (%d != %d)", count,
      num_complete_seg);

  // The engine initializes a linedef's sliding angle from SEGS. Append
  // a full-length initializer after all drawable subsector ranges.
  for (i=0; i < num_linedefs; i++)
  {
    linedef_t *line = LookupLinedef(i);
    raw_seg_t raw;
    vertex_t *a = line->start, *b = line->end;
    if (!EnhancedNoBsp(line->source_index) || line->zero_len ||
        (!line->right && !line->left))
      continue;
    if (count >= D64_UNSIGNED_RECORD_LIMIT) { MarkHardFailure(LIMIT_SEGS); break; }
    if (!line->right) { a = line->end; b = line->start; }
    raw = EncodeSeg(a,b,line->index,line->right ? 0 : 1,
                    UtilComputeAngle(b->x-a->x,b->y-a->y),0);
    AppendLevelLump(lump, &raw, sizeof(raw));
    count++;
  }

  CheckRecordLimit(count,LIMIT_SEGS);
}

static void PutSubsecs(void)
{
  int i;
  lump_t *lump;


  lump = CreateLevelLump("SSECTORS");

  for (i=0; i < num_subsecs; i++)
  {
    raw_subsec_t raw;
    subsec_t *sub = subsecs[i];

    raw.first = UINT16(sub->seg_list->index);
    raw.num   = UINT16(sub->seg_count);

    AppendLevelLump(lump, &raw, sizeof(raw));

#   if DEBUG_BSP
    PrintDebug("PUT SUBSEC %04X  First %04X  Num %04X\n",
      sub->index, UINT16(raw.first), UINT16(raw.num));
#   endif
  }

  if (num_subsecs > D64_SIGNED_RECORD_LIMIT)
    MarkHardFailure(LIMIT_SSECTORS);
}

static int node_cur_index;

static raw_bbox_t EncodeBounds(const bbox_t *bounds)
{
  raw_bbox_t raw;
  raw.minx = SINT16(bounds->minx);
  raw.miny = SINT16(bounds->miny);
  raw.maxx = SINT16(bounds->maxx);
  raw.maxy = SINT16(bounds->maxy);
  return raw;
}

static uint16_g EncodeChild(const child_t *child,const char *side,int index)
{
  if (child->node)
    return UINT16(child->node->index);
  if (child->subsec)
    return UINT16(child->subsec->index | D64_NODE_SUBSECTOR_FLAG);
  InternalError("Bad %s child in node %d", side, index);
  return 0; // InternalError does not return.
}

static void PutOneNode(node_t *node, lump_t *lump)
{
  raw_node_t raw;

  if (node->r.node)
    PutOneNode(node->r.node, lump);

  if (node->l.node)
    PutOneNode(node->l.node, lump);

  node->index = node_cur_index++;

  raw.x  = SINT16(node->x);
  raw.y  = SINT16(node->y);
  raw.dx = SINT16(node->dx / (node->too_long ? 2 : 1));
  raw.dy = SINT16(node->dy / (node->too_long ? 2 : 1));

  raw.b1 = EncodeBounds(&node->r.bounds);
  raw.b2 = EncodeBounds(&node->l.bounds);
  raw.right = EncodeChild(&node->r,"right",node->index);
  raw.left = EncodeChild(&node->l,"left",node->index);

  AppendLevelLump(lump, &raw, sizeof(raw));

# if DEBUG_BSP
  PrintDebug("PUT NODE %04X  Left %04X  Right %04X  "
    "(%d,%d) -> (%d,%d)\n", node->index, UINT16(raw.left),
    UINT16(raw.right), node->x, node->y,
    node->x + node->dx, node->y + node->dy);
# endif
}

static void PutNodes(char *name, node_t *root)
{
  lump_t *lump;


  lump = CreateLevelLump(name);

  node_cur_index = 0;

  if (root)
  {
    PutOneNode(root, lump);
  }

  if (node_cur_index != num_nodes)
    InternalError("PutNodes miscounted (%d != %d)",
      node_cur_index, num_nodes);

  if (node_cur_index > D64_SIGNED_RECORD_LIMIT)
    MarkHardFailure(LIMIT_NODES);
}

/* ----- whole-level routines --------------------------- */

//
// LoadLevel
//
void LoadLevel(void)
{
  PrintVerbose("\n\n");
  PrintMsg("Building nodes on %s\n", GetLevelName());
  PrintVerbose("\n");

  GetVertices();
  GetSectors();
  GetSidedefs();

  GetLinedefs();
  GetThings();

  PrintVerbose("Loaded %d vertices, %d sectors, %d sides, %d lines, %d things\n", 
      num_vertices, num_sectors, num_sidedefs, num_linedefs, num_things);

  // NOTE: order here is critical

  if (!cur_info->no_prune) // disable packing of sidedefs with no prune
  {
    MergeLegacyFlaggedLineSidedefs();
    DetectDuplicateSidedefs();
  }

  if (cur_info->merge_vert)
    DetectDuplicateVertices();

  if (!cur_info->no_prune)
    PruneLinedefs();

  // always prune vertices (ignore -noprune), otherwise all the
  // unused vertices from seg splits would keep accumulating.
  PruneVertices();

  if (!cur_info->no_prune)
    PruneSidedefs();

  CalculateWallTips();

  DetectOverlappingLines();
}

//
// FreeLevel
//
void FreeLevel(void)
{
  FreeVertices();
  FreeSidedefs();
  FreeLinedefs();
  FreeSectors();
  level_things = NULL;
  num_things = 0;
  FreeSegs();
  FreeSubsecs();
  FreeNodeBlocks();
  FreeWallTipBlocks();
  num_complete_seg = 0;
}

// A trial owns every array and pool in its level. Move ownership as a
// unit: segs, tips, nodes and source records contain pointers into one
// another, so none of the pointed-to records can be copied or relocated.
// Only a completed trial can be retained (temporary cuts/superblocks
// have already been released). The THINGS pointer borrows the immutable
// input lump, whose lifetime covers all trials.
#define LEVEL_SNAPSHOT_FIELDS(X) \
  X(vertex_t **, lev_vertices) \
  X(linedef_t **, lev_linedefs) \
  X(sidedef_t **, lev_sidedefs) \
  X(sector_t **, lev_sectors) \
  X(const raw_thing_t *, level_things) \
  X(seg_t **, segs) \
  X(subsec_t **, subsecs) \
  X(SegBlock *, SegBlocks) \
  X(SubsecBlock *, SubsecBlocks) \
  X(NodeBlock *, NodeBlocks) \
  X(WallTipBlock *, WallTipBlocks) \
  X(int, num_vertices) \
  X(int, num_linedefs) \
  X(int, num_sidedefs) \
  X(int, num_sectors) \
  X(int, num_things) \
  X(int, num_segs) \
  X(int, num_subsecs) \
  X(int, num_nodes) \
  X(int, num_wall_tips) \
  X(int, num_complete_seg)

struct level_snapshot_s
{
#define FIELD(type, name) type name;
  LEVEL_SNAPSHOT_FIELDS(FIELD)
#undef FIELD
};

static void SwapLevel(level_snapshot_t *snapshot)
{
#define SWAP(type, name) { type old = name; name = snapshot->name; snapshot->name = old; }
  LEVEL_SNAPSHOT_FIELDS(SWAP)
#undef SWAP
}
#undef LEVEL_SNAPSHOT_FIELDS

// Retain the active trial, replacing and freeing the previous winner.
// The active level is empty on return, ready for another LoadLevel().
void RetainLevel(level_snapshot_t **snapshot)
{
  if (!*snapshot)
    *snapshot = UtilCalloc(sizeof(**snapshot));

  SwapLevel(*snapshot);
  FreeLevel();
}

// Restore the winner into an empty active level and release the holder.
void RestoreLevel(level_snapshot_t **snapshot)
{
  assert(*snapshot && !lev_vertices && !lev_linedefs && !lev_sidedefs &&
      !lev_sectors && !segs && !subsecs && !NodeBlocks && !WallTipBlocks &&
      !SegBlocks && !SubsecBlocks);
  SwapLevel(*snapshot);
  UtilFree(*snapshot);
  *snapshot = NULL;
}

//
// SaveLevel
//
void SaveLevel(node_t *root_node)
{
  PutVertices();
  PutLeafs();

  NormaliseBspTree(root_node);

  PutSectors();
  PutSidedefs();
  PutLinedefs();
  PutSegs();
  PutSubsecs();
  PutNodes("NODES", root_node);

  PutBlockmap();

  PutReject();
}
