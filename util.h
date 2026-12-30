//------------------------------------------------------------------------
// UTILITY : general purpose functions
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

#ifndef BSP64_UTIL_H
#define BSP64_UTIL_H

/* ----- useful macros ---------------------------- */

#ifndef M_PI
#define M_PI  3.14159265358979323846
#endif

#ifndef MAX
#define MAX(x,y)  ((x) > (y) ? (x) : (y))
#endif

#ifndef MIN
#define MIN(x,y)  ((x) < (y) ? (x) : (y))
#endif

#ifndef I_ROUND
#define I_ROUND(x)  ((int) round(x))
#endif

// Find a component representative, shortening the path as we go.
static inline int UtilComponentRoot(int *parent, int i)
{
  while (parent[i] != i)
  {
    parent[i] = parent[parent[i]];
    i = parent[i];
  }
  return i;
}

// Join components while retaining the second component's representative.
static inline void UtilConnectComponentsToSecond(int *parent, int a, int b)
{
  a = UtilComponentRoot(parent, a);
  b = UtilComponentRoot(parent, b);
  if (a != b) parent[a] = b;
}

// Join components using a stable, lowest-index representative.
static inline void UtilConnectComponentsLowest(int *parent,int a,int b)
{
  a = UtilComponentRoot(parent, a);
  b = UtilComponentRoot(parent, b);
  if (a < b) parent[b] = a;
  else if (b < a) parent[a] = b;
}

// Hash encoded vertex coordinates for both native and ENHANCED vertex
// deduplication. Mix the high bits because whole coordinates have zero
// fractional bits; callers own their table size and collision probing.
static inline unsigned UtilVertexHash(sint32_g x, sint32_g y)
{
  unsigned h = (uint32_g)x * 2654435761u ^ (uint32_g)y * 2246822519u;
  h ^= h >> 16;
  h *= 0x7feb352du;
  h ^= h >> 15;
  return h;
}

/* ----- function prototypes ---------------------------- */

// allocate and clear some memory.  guaranteed not to fail.
void *UtilCalloc(int size);

// re-allocate some memory.  guaranteed not to fail.
void *UtilRealloc(void *old, int size);

// duplicate a string.
char *UtilStrDup(const char *str);
char *UtilStrNDup(const char *str, int size);

// free some memory or a string.
void UtilFree(void *data);

// compare two strings case insensitively.
int UtilStrCaseCmp(const char *A, const char *B);

// round a positive value up to the nearest power of two.
int UtilRoundPOW2(int x);

// compute angle & distance from (0,0) to (dx,dy)
angle_g UtilComputeAngle(float_g dx, float_g dy);
#define UtilComputeDist(dx,dy)  sqrt((dx) * (dx) + (dy) * (dy))

// compute the parallel and perpendicular distances from a partition
// line to a point.
//
#define UtilParallelDist(part,x,y)  \
    (((x) * (part)->pdx + (y) * (part)->pdy + (part)->p_para)  \
     / (part)->p_length)

#define UtilPerpDist(part,x,y)  \
    (((x) * (part)->pdy - (y) * (part)->pdx + (part)->p_perp)  \
     / (part)->p_length)

#endif /* BSP64_UTIL_H */
