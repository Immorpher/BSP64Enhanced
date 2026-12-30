/* Internal false-surface bake state and cross-module operations.
 * The public nodebuilder interface stays in false_surface.h. Each bake owns
 * its working context and releases all temporary geometry on failure.
 */
#ifndef BSP64_FALSE_SURFACE_INTERNAL_H
#define BSP64_FALSE_SURFACE_INTERNAL_H

#include "false_surface.h"
#include "structs.h"
#include "wad.h"
#include <stdint.h>
#include <setjmp.h>

#define VERTEX_HASH_CAPACITY 65536u

typedef struct { void *p; int n, cap, size, limit; } Vec;
typedef struct { int h, top, bottom, light; } Plane;
typedef struct {
    int np, mins, maxs, template, independent;
    Plane *p;
    int *surfaces, *extra_ceilings, *walls, bottomwall, *order, no;
} Group;
typedef struct { double x,y; } Point;
typedef struct { int line, owner, source, side, standalone, covered; double covered_length; } Wall;
typedef struct { int donor, ceiling; } SurfaceRef;
typedef struct { int n, capacity; SurfaceRef *ref; } SurfaceSet;
/* A closed visual slab uses the donor floor as its lower bound and ceiling
 * as its upper bound. Caps face outwards, not into the slab. */
typedef struct { int donor, lo, hi, top, bottom; } Volume;
typedef struct { int n, capacity; Volume *v; } VolumeSet;
typedef struct { int receiver, donor, next, used; unsigned handled; } WallRef;
/* One entry in the sorted clip plan for an original BSP leaf. */
typedef struct { int owner, rank, density; } GridCap;
typedef struct {
    Vec vert, line, side, sec, seg, ss, leaf, node, walls, wallrefs;
    SurfaceSet *refs;
    VolumeSet *volumes;
    unsigned char *volume_edge, *mixed_band;
    int nvolumes;
    int *physical_alias; /* original line -> blank physical BSP-only helper */
    int *slide_angles; /* temporary loader-angle bookkeeping */
    int *blank_helper_side; /* generated inert blank side per sector (+1) */
    int reused_helper_sides;
    void *compact_work; /* late bake consolidation and automap scratch */
    int *anchor_seg; /* owner -> shared, non-rendering ownership SEG + 1 */
    int reused_anchor_segs;
    int *borrowed_grid_seg; /* old SEG index -> private non-wall ownership copy + 1 */
    int reused_borrowed_grid_segs;
    int *paired_cap_owner; /* top owner -> paired render sector + 1 */
    int paired_cap_cells;
    unsigned char *paired_cap_sector;
    int *source_to_line, *wallhead, *parent, *bandhead, *bandnext;
    int origlines, origsides, origsecs;
    const raw_linedef_t *author_lines;
    const raw_sidedef_t *author_sides;
    const raw_sector_t *author_secs;
    const raw_seg_t *oldseg;
    const raw_subsec_t *oldss;
    const raw_node_t *oldnode;
    const unsigned char *oldleaf;
    int oldsegs, oldsubs, oldnodes, oldsecs, oldlines, oldverts, oldleafbytes;
    int *leafpos, *membership, *anchor, *localowner, *solidback, *vertexhash, *backing, *sector_source, *density;
    int *sorted_backing_floor, *sorted_backing_ceiling;
    int sorted_backing_faces;
    unsigned char *visited;
    Group *groups; int ng;
    GridCap *grid_caps; /* current region's temporary plan, owned for failure cleanup */
    int ax, split;
    int anchor_v1, anchor_v2;
    char *meta;
    unsigned char *reject;
    jmp_buf fail;
} FS;

#define AT(v,T,i) (((T *)(v).p)[i])
static inline int maxheight(int a,int b){return a>b?a:b;}

/* Only the native automap-hide flag is allowed on compactable static
 * helper sectors, in addition to the caller's ownership checks. */
static inline int FSStaticHelperSector(const raw_sector_t *s) {
    return !s->tag&&!s->special&&!(s->flag&~SECTORFLAG_HIDE_AUTOMAP);
}
static inline int FSHasVisibleFlat(const raw_sector_t *s) {
    return D64TextureVisible(s->floor_index)||D64TextureVisible(s->ceiling_index);
}

/* Shared state operations and error path (false_surface.c). */
void FSFail(FS *ctx,const char *s) GCCATTR((noreturn));
void *FSAlloc(FS *ctx,size_t n);
void FSVecInit(Vec *v,int size,int lim);
int FSVecAppend(FS *ctx,Vec *v,const void *p);
const void *FSInput(FS *ctx,const char *name,int size,int *n);
int FSSideOwner(FS *ctx,raw_linedef_t l,int flip);

/* FS2 relationships and editor recovery (false_surface_metadata.c). */
void FSParseMetadata(FS *ctx,lump_t *meta);
void FSValidateGroups(FS *ctx);
int FSHasVolume(FS *ctx,int sector,int donor);
int FSIsReceptor(FS *ctx,int sector);
int FSClipSourceValid(int source);
int FSClipDensity(int source,int ceiling);
void FSWriteRecovery(FS *ctx,lump_t *meta,const uint32_t counts[4]);

/* Donor geometry and shared vertex/sector operations (false_surface_geometry.c). */
int FSVertex(FS *ctx,Point p);
int FSCreateSector(FS *ctx,int templ,int f,int c,int ft,int ct);
int FSAnchor(FS *ctx,int owner);
void FSBuildDonors(FS *ctx);

/* Clip grids and ordered BSP construction (false_surface_bsp.c). */
void FSPrepareBacking(FS *ctx);
void FSBuildTree(FS *ctx);

/* Final native output cleanup (false_surface_compact.c). */
void FSSuppressFlats(FS *ctx);
void FSCompactHelpers(FS *ctx);
void FSPrepareAutomap(FS *ctx);

/* Hot path: keep coordinate decoding inline when walking polygon edges. */
static inline Point FSPoint(FS *ctx,int i) {
    raw_vertex_t v;
    if(i>=ctx->vert.n)FSFail(ctx,"invalid vertex");
    v=AT(ctx->vert,raw_vertex_t,i);return (Point){v.x/D64_FIXED_SCALE,v.y/D64_FIXED_SCALE};
}

#endif
