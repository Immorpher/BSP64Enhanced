//------------------------------------------------------------------------
// STRUCT : Doom structures, raw on-disk layout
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

#ifndef BSP64_STRUCTS_H
#define BSP64_STRUCTS_H

#include "system.h"
#include <stddef.h>

/* ----- Native Doom 64 format constants ------------------- */

// The two non-drawn texture hashes used by the compiler.
#define D64_TEXHASH_MISSING  111    // "?"
#define D64_TEXHASH_BLANK    58801  // "BLANK"

static inline int D64TextureVisible(int texture)
{
  return texture != D64_TEXHASH_BLANK && texture != D64_TEXHASH_MISSING;
}

// Vertex coordinates are signed 16.16 fixed point. SEG angles have a
// separate 16-bit circular representation: 65536 units per full turn.
#define D64_FIXED_SCALE  65536.0
#define D64_ANGLE_TURN   65536
#define D64_ANGLE_MASK   (D64_ANGLE_TURN - 1)

// Full index ranges, and the builder's existing conservative record
// count limits. Vertices may use the full index range; the other
// record checks retain their existing signed/unsigned thresholds.
#define D64_SIGNED_INDEX_CAPACITY    32768
#define D64_UNSIGNED_INDEX_CAPACITY  65536
#define D64_SIGNED_RECORD_LIMIT     (D64_SIGNED_INDEX_CAPACITY - 1)
#define D64_UNSIGNED_RECORD_LIMIT   (D64_UNSIGNED_INDEX_CAPACITY - 2)

// No sidedef/sector reference, or a LEAFS entry without a real SEG.
#define D64_NO_INDEX  0xFFFF

// The NODES child field reserves its high bit to identify a subsector.
#define D64_NODE_SUBSECTOR_FLAG  0x8000
#define D64_NODE_INDEX_MASK      (D64_NODE_SUBSECTOR_FLAG - 1)

// Native BLOCKMAP cells and the terminating word of each linedef list.
#define D64_BLOCK_SIZE     128
#define D64_BLOCKMAP_END   0xFFFF

// One bit per ordered sector pair, rounded up to whole bytes.
static inline size_t D64RejectBytes(size_t sectors)
{
  return (sectors * sectors + 7) / 8;
}

// REJECT is row-major, least-significant bit first within each byte.
static inline size_t D64RejectBitIndex(size_t sectors, int view, int target)
{
  return (size_t)view * sectors + target;
}

static inline int D64RejectBitSet(const unsigned char *matrix, size_t bit)
{
  return (matrix[bit >> 3] & (1 << (bit & 7))) != 0;
}

static inline void D64SetRejectBit(unsigned char *matrix, size_t bit)
{
  matrix[bit >> 3] |= 1 << (bit & 7);
}

static inline void D64SetRejectPair(unsigned char *matrix, size_t sectors, int a, int b)
{
  D64SetRejectBit(matrix, D64RejectBitIndex(sectors, a, b));
  D64SetRejectBit(matrix, D64RejectBitIndex(sectors, b, a));
}

/* ------ Sector flags and legacy builder specials -------- */

#define SECTORFLAG_LIQUID       0x0004u
#define SECTORFLAG_HIDE_AUTOMAP 0x0200u
#define SECTORSPECIAL_BLIND     999  // legacy BSP64 Enhanced compatibility

/* ------ Linedef activation flags ------------------------ */

#define LINEUSE_MACRO  0x01

/* ------ Linedef Flags ------------------------------------ */
// First 16 bit flags in normal flags spot
#define LINEFLAG_IMPASSABLE		0x1
#define LINEFLAG_BLOCK_MONSTERS	0x2
#define LINEFLAG_TWO_SIDED		0x4
#define LINEFLAG_UPPER_UNPEGGED	0x8
#define LINEFLAG_LOWER_UNPEGGED	0x10
#define LINEFLAG_SHOW_ONE_SIDED	0x20
#define LINEFLAG_BLOCK_SOUND	0x40
#define LINEFLAG_HIDE_AUTOMAP	0x80
#define LINEFLAG_SHOW_AUTOMAP	0x100
#define LINEFLAG_RENDER_MIDDLE	0x200
#define LINEFLAG_NO_OCCLUSION	0x400
#define LINEFLAG_BLOCK_PROJ		0x800
#define LINEFLAG_DEAD_TRIGGER	0x1000
#define LINEFLAG_DECAL_UPPER	0x2000
#define LINEFLAG_DECAL_LOWER	0x4000
#define LINEFLAG_DISPLAY_UPPER	0x8000
// Next 8 bit flags in renderflags
#define LINEFLAG_DISPLAY_LOWER	0x1
#define LINEFLAG_SCROLL_LEFT	0x2
#define LINEFLAG_SCROLL_RIGHT	0x4
#define LINEFLAG_SCROLL_UP		0x8
#define LINEFLAG_SCROLL_DOWN	0x10
#define LINEFLAG_SCROLL_MASK (LINEFLAG_SCROLL_LEFT | LINEFLAG_SCROLL_RIGHT | \
                              LINEFLAG_SCROLL_UP | LINEFLAG_SCROLL_DOWN)
#define LINEFLAG_PEG_UP_COLOR	0x20
#define LINEFLAG_PEG_LOW_COLOR	0x40
#define LINEFLAG_COLOR_BLENDING	0x80
// Last 8 bit flags in textureflags
#define LINEFLAG_TRIGGER_FRONT	0x1
#define LINEFLAG_HIDE_SPECIAL	0x2
#define LINEFLAG_FLIP_UP_COLOR	0x4
#define LINEFLAG_BLOCK_PLAYER	0x8	// EX+ only
#define LINEFLAG_NO_BLOCKMAP	0x10 // BSP64 Enhanced only
#define LINEFLAG_COMB_SIDEDEF	0x20 // BSP64 Enhanced only
#define LINEFLAG_MIRROR_HORIZ	0x40
#define LINEFLAG_MIRROR_VERT	0x80

/* ----- The wad structures ---------------------- */

// wad header

typedef struct raw_wad_header_s
{
  char type[4];

  uint32_g num_entries;
  uint32_g dir_start;
}
raw_wad_header_t;


// directory entry

typedef struct raw_wad_entry_s
{
  uint32_g start;
  uint32_g length;

  char name[8];
}
raw_wad_entry_t;


// blockmap

typedef struct raw_blockmap_header_s
{
  sint16_g x_origin, y_origin;
  sint16_g x_blocks, y_blocks;
}
raw_blockmap_header_t;


/* ----- The level structures ---------------------- */

typedef struct raw_vertex_s
{
  sint32_g x, y;
}
raw_vertex_t;


typedef struct raw_linedef_s
{
  uint16_g start;     // from this vertex...
  uint16_g end;       // ... to this vertex
  uint16_g flags;     // linedef flags (impassible, etc)
  uint8_g renderflags;
  uint8_g textureflags;
  uint8_g type;      // linedef type (0 for none, 97 for teleporter, etc)
  uint8_g usetype;
  uint16_g tag;       // this linedef activates the sector with same tag
  uint16_g sidedef1;  // right sidedef
  uint16_g sidedef2;  // left sidedef (only if this line adjoins 2 sectors)
}
raw_linedef_t;

typedef struct raw_sidedef_s
{
  sint16_g x_offset;  // X offset for texture
  sint16_g y_offset;  // Y offset for texture


  uint16_g upper_index;
  uint16_g lower_index;
  uint16_g mid_index;

  uint16_g sector;    // adjacent sector
}
raw_sidedef_t;


typedef struct raw_sector_s
{
  sint16_g floor_h;   // floor height
  sint16_g ceil_h;    // ceiling height


  uint16_g floor_index;
  uint16_g ceiling_index;

  uint16_g clr_ceiling;
  uint16_g clr_floor;
  uint16_g clr_thing;
  uint16_g clr_upper;
  uint16_g clr_lower;

  uint16_g special;   // special behaviour (0 = normal, 9 = secret, ...)
  uint16_g tag;       // sector activated by a linedef with same tag
  uint16_g flag;
}
raw_sector_t;


typedef struct raw_thing_s
{
  sint16_g x, y, z;   // position of thing (Doom 64)
  sint16_g angle;     // angle thing faces (degrees)
  uint16_g type;      // type of thing
  uint16_g options;   // when appears, deaf, etc..
  uint16_g tid;
}
raw_thing_t;

// Doom 64 THINGS records must always occupy 14 bytes on disk.
typedef char raw_thing_size_must_be_14[(sizeof(raw_thing_t) == 14) ? 1 : -1];


/* ----- The BSP tree structures ----------------------- */

typedef struct raw_seg_s
{
  uint16_g start;     // from this vertex...
  uint16_g end;       // ... to this vertex
  uint16_g angle;     // angle (0 = east, 16384 = north, ...)
  uint16_g linedef;   // linedef that this seg goes along
  uint16_g flip;      // true if not the same direction as linedef
  uint16_g dist;      // distance from starting point
}
raw_seg_t;


typedef struct raw_bbox_s
{
  sint16_g maxy, miny;
  sint16_g minx, maxx;
}
raw_bbox_t;


typedef struct raw_node_s
{
  sint16_g x, y;         // starting point
  sint16_g dx, dy;       // offset to ending point
  raw_bbox_t b1, b2;     // bounding rectangles
  uint16_g right, left;  // children: Node or SSector (if high bit is set)
}
raw_node_t;


typedef struct raw_subsec_s
{
  uint16_g num;     // number of Segs in this Sub-Sector
  uint16_g first;   // first Seg
}
raw_subsec_t;


// Verify the native Doom 64 binary layout at compile time.
typedef char raw_wad_header_size_must_be_12[(sizeof(raw_wad_header_t) == 12) ? 1 : -1];
typedef char raw_wad_entry_size_must_be_16[(sizeof(raw_wad_entry_t) == 16) ? 1 : -1];
typedef char raw_blockmap_header_size_must_be_8[(sizeof(raw_blockmap_header_t) == 8) ? 1 : -1];
typedef char raw_vertex_size_must_be_8[(sizeof(raw_vertex_t) == 8) ? 1 : -1];
typedef char raw_linedef_size_must_be_16[(sizeof(raw_linedef_t) == 16) ? 1 : -1];
typedef char raw_sidedef_size_must_be_12[(sizeof(raw_sidedef_t) == 12) ? 1 : -1];
typedef char raw_sector_size_must_be_24[(sizeof(raw_sector_t) == 24) ? 1 : -1];
typedef char raw_seg_size_must_be_12[(sizeof(raw_seg_t) == 12) ? 1 : -1];
typedef char raw_bbox_size_must_be_8[(sizeof(raw_bbox_t) == 8) ? 1 : -1];
typedef char raw_node_size_must_be_28[(sizeof(raw_node_t) == 28) ? 1 : -1];
typedef char raw_subsec_size_must_be_4[(sizeof(raw_subsec_t) == 4) ? 1 : -1];

#endif /* BSP64_STRUCTS_H */
