/* Experimental Doom 64 false-surface compiler.
 * The normal BSP is built first. Only marked leaves are subdivided; their
 * coincident render-only leaves hang on off-map partitions whose gameplay
 * branch points to the real leaf. Original BLOCKMAP is never rebuilt here.
 */
#include "system.h"
#include "util.h"
#include "structs.h"
#include "wad.h"
#include "level.h"
#include <ctype.h>
#include <errno.h>
#include "false_surface.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <limits.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#define MAX_POLY 256
#define VERTEX_HASH_CAPACITY 65536u
/* Legacy FS2 maps which lack a clip record keep the original 8-unit grid. */
#define LEGACY_DENSITY 5
static unsigned char *clip_top, *clip_bottom, *blind_sector, *noflats_sector, *line_options;
static int metadata_sectors, metadata_lines;
static unsigned char *donor_only_sector;
#define ENH_NO_BLOCKMAP 1
#define ENH_MERGE_SIDES 2
#define ENH_NO_BSP 4

int EnhancedDonorOnly(int sector) {
    return donor_only_sector && sector>=0 && sector<metadata_sectors && donor_only_sector[sector];
}
int EnhancedBlind(int sector) {
    return sector>=0 && sector<metadata_sectors && blind_sector[sector];
}
int EnhancedNoBlockmap(int line) {
    return line>=0 && line<metadata_lines && (line_options[line]&ENH_NO_BLOCKMAP);
}
int EnhancedMergeSides(int line) {
    return line>=0 && line<metadata_lines && (line_options[line]&ENH_MERGE_SIDES);
}
int EnhancedNoBsp(int line) {
    return line>=0 && line<metadata_lines && (line_options[line]&ENH_NO_BSP);
}
int EnhancedNoFlats(int sector) {
    return sector>=0 && sector<metadata_sectors && noflats_sector[sector];
}


/* Carry the entire authored linedef property record, not a rendering
 * whitelist. Pack flags in their original native bit positions and keep
 * the action, activation type and tag in the upper half. */
typedef uint64_t WallMaterial;
static WallMaterial donor_wall_material(raw_linedef_t l) {
    return (WallMaterial)l.flags |
        ((WallMaterial)l.renderflags<<16) |
        ((WallMaterial)l.textureflags<<24) |
        ((WallMaterial)l.type<<32) |
        ((WallMaterial)l.usetype<<40) |
        ((WallMaterial)l.tag<<48);
}
/* Lower-wall geometry normally anchors V at its top. Lower unpegged
 * already anchors to the render owner's ceiling, even for a clipped band.
 * Do not also advance V by the amount clipped from the donor top. */
static int donated_wall_y(int offset,int authored_top,int clipped_top,WallMaterial material) {
    return offset+((material&LINEFLAG_LOWER_UNPEGGED)?0:authored_top-clipped_top);
}

/* Native middle textures are ceiling-pegged by default, floor-pegged
 * with Lower Unpegged, and world-Z pegged with Upper Unpegged.
 * Lower takes precedence when both flags are set. Translate the authored
 * anchor into the lower-wall slot used by the baked geometry. The omitted
 * full texture repeat in bottom pegging does not affect normal tiling. */
static int middle_wall_y(int offset,int authored_bottom,int authored_top,
                         int clipped_top,int room_ceiling,WallMaterial material) {
    int anchor=(material&LINEFLAG_LOWER_UNPEGGED)?authored_bottom:
               (material&LINEFLAG_UPPER_UNPEGGED)?0:authored_top;
    int baked=(material&LINEFLAG_LOWER_UNPEGGED)?room_ceiling:clipped_top;
    return offset+anchor-baked;
}
/* The same conversion for native middle, lower and upper wall fragments. */
static int native_wall_y(int offset,int slot,int bottom,int top,int clipped_top,
                         int room_ceiling,WallMaterial material) {
    int anchor,baked;
    if(slot==0)return middle_wall_y(offset,bottom,top,clipped_top,room_ceiling,material);
    anchor=slot==1?((material&LINEFLAG_LOWER_UNPEGGED)?room_ceiling:top):
                   ((material&LINEFLAG_UPPER_UNPEGGED)?top:bottom);
    baked=(material&LINEFLAG_LOWER_UNPEGGED)?room_ceiling:clipped_top;
    return offset+anchor-baked;
}

typedef struct { void *p; int n, cap, size, limit; } Vec;
typedef struct { int h, top, bottom, light; } Plane;
typedef struct {
    int np, mins, maxs, template, independent;
    Plane *p;
    int *surfaces, *extra_ceilings, *walls, bottomwall, *order, no;
} Group;
typedef struct { double x,y; } Point;
typedef struct { Point p[MAX_POLY]; int n; } Poly;
typedef struct { int line, owner, source, side, standalone, covered; double covered_length; } Wall;
typedef struct { int donor, ceiling; } SurfaceRef;
typedef struct { int n, capacity; SurfaceRef *ref; } SurfaceSet;
/* A closed visual slab uses the donor floor as its lower bound and ceiling
 * as its upper bound. Caps face outwards, not into the slab. */
typedef struct { int donor, lo, hi, top, bottom; } Volume;
typedef struct { int n, capacity; Volume *v; } VolumeSet;
typedef struct { int receiver, donor, next, used; unsigned handled; } WallRef;
/* One sorted list of render owners per original BSP leaf.  The physical
 * cells use max_density; each cap may finish at an earlier grid tier. */
typedef struct { int owner, rank, density; } GridCap;
typedef struct {
    int n, max_density, active[8];
    GridCap *caps;
} GridPlan;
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
    void *compact_work; /* late generated-sector consolidation scratch */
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
static FS *ctx;
#define AT(v,T,i) (((T *)(v).p)[i])
static void fail(const char *s) { SetErrorMsg("ENHANCED: %s",s); longjmp(ctx->fail,1); }
static void *checked(size_t n) { void *p=calloc(n?n:1,1); if(!p) fail("out of memory"); return p; }
/* Relationship arrays are bounded by the eventual native output format,
 * not by an arbitrary eight-layer limit. Keep allocations owned by ctx
 * so the longjmp error path can release partially built maps. */
static void *grow_refs(void *p,int *capacity,int n,size_t item) {
    if(n>=D64_UNSIGNED_RECORD_LIMIT)fail("too many relationships for native map format");
    if(n<*capacity)return p;
    int next=*capacity?*capacity*2:4;
    void *q;
    if(next>D64_UNSIGNED_RECORD_LIMIT)next=D64_UNSIGNED_RECORD_LIMIT;
    q=realloc(p,(size_t)next*item);
    if(!q)fail("out of memory growing surface relationships");
    *capacity=next;
    return q;
}
static void init(Vec *v,int size,int lim) { v->size=size;v->limit=lim; }
static int append(Vec *v,const void *p) {
    int i=v->n;
    if(i>=v->limit) fail("map exceeds baked WAD index/size limit (reduce area or layers)");
    if(i==v->cap) {
        int cap=v->cap?v->cap*2:64; void *q;
        if(cap>v->limit) cap=v->limit;
        q=realloc(v->p,(size_t)cap*v->size);
        if(!q) fail("out of memory");
        v->p=q;v->cap=cap;
    }
    memcpy((char *)v->p+(size_t)i*v->size,p,v->size);v->n++;
    return i;
}
static const void *input(const char *name,int size,int *n) {
    lump_t *l=FindLevelLump(name);
    if(!l||l->length<0||l->length%size) fail("missing or malformed input geometry lump");
    *n=l->length/size;return l->data;
}
static void load(Vec *v,const char *name,int size,int limit) {
    int n; const char *p=input(name,size,&n); init(v,size,limit);
    if(n>limit) fail("original geometry exceeds index limits");
    if(n){v->p=checked((size_t)n*size);memcpy(v->p,p,(size_t)n*size);v->n=v->cap=n;}
}
static void put(const char *name,Vec *v) {
    AppendLevelLump(CreateLevelLump(name),v->p,v->n*v->size);
}
static int plane_cmp(const void *a,const void *b) {
    return ((const Plane *)b)->h-((const Plane *)a)->h;
}
static int sideowner(raw_linedef_t l,int flip) {
    int s=flip?l.sidedef2:l.sidedef1;
    if(s==D64_NO_INDEX)return -1;
    if(s>=ctx->side.n)fail("invalid sidedef index");
    if(AT(ctx->side,raw_sidedef_t,s).sector>=ctx->sec.n)fail("invalid sidedef sector index");
    return AT(ctx->side,raw_sidedef_t,s).sector;
}
static int segowner(raw_seg_t s) {
    if(s.linedef>=ctx->oldlines||s.flip>1)fail("invalid physical seg");
    return sideowner(AT(ctx->line,raw_linedef_t,s.linedef),s.flip);
}
#define REC_COUNT 10
#define CHECK_COUNT 11
#define ABSENT UINT32_MAX
#define REC_PREFIX "BAKED 2\n"
#define REC_FIXED (8+4+4+4+4*4+CHECK_COUNT*8+REC_COUNT*4)
static const char *const recovery_names[CHECK_COUNT] = {
    "VERTEXES","LINEDEFS","SIDEDEFS","SECTORS","SEGS","SSECTORS",
    "LEAFS","NODES","BLOCKMAP","REJECT","LIGHTS"
};
typedef struct { uint32_t len; unsigned char *data; } SavedLump;
static SavedLump original[REC_COUNT];
static int recovery_captured;

static void validate_groups(void) {
    int i,j;Group *g;
    for(i=0;i<ctx->ng;i++){
        g=&ctx->groups[i];qsort(g->p,g->np,sizeof(Plane),plane_cmp);
        /* Coincident/out-of-range surfaces cannot be stacked into the
         * old adjoining vertical intervals. Give each plane its own
         * independent pair of cap sectors instead; do not alter heights. */
        for(j=0;j<g->np;j++)
            if(g->p[j].h<=g->mins||g->p[j].h>=g->maxs||(j&&g->p[j].h==g->p[j-1].h))
                g->independent=1;
    }
}
/* FS2 authoring uses direct source-lump indices. No gameplay tags, group IDs,
   donor XY shape assumptions, or post-prune sidedef indices are involved. */
static int source_number(const char *word,int limit) {
    char *end; long n;
    errno=0;n=strtol(word,&end,10);
    if(errno||end==word||*end||n<0||n>=limit)fail("invalid source index in FS2");
    return (int)n;
}
static int refcmp(const void *a,const void *b) {
    const SurfaceRef *x=a,*y=b;
    if(x->donor!=y->donor)return x->donor-y->donor;
    return x->ceiling-y->ceiling;
}
static int same_refs(const SurfaceSet *a,const SurfaceSet *b) {
    int j;
    if(a->n!=b->n)return 0;
    for(j=0;j<a->n;j++)if(refcmp(&a->ref[j],&b->ref[j]))return 0;
    return 1;
}
static int component(int x) {
    int r=x;
    while(ctx->parent[r]!=r)r=ctx->parent[r];
    while(x!=r){int y=ctx->parent[x];ctx->parent[x]=r;x=y;}
    return r;
}
static void fs_connect_components(int a,int b) {
    a=component(a);b=component(b);
    if(a<b)ctx->parent[b]=a;
    else ctx->parent[a]=b;
}
static void init_fs2(void) {
    int i;
    if(!recovery_captured)fail("FS2 requires original source geometry");
    if(original[1].len==ABSENT||original[1].len%sizeof(raw_linedef_t)||
       original[2].len==ABSENT||original[2].len%sizeof(raw_sidedef_t)||
       original[3].len==ABSENT||original[3].len%sizeof(raw_sector_t))
        fail("malformed original source geometry");
    ctx->origlines=original[1].len/sizeof(raw_linedef_t);
    ctx->origsides=original[2].len/sizeof(raw_sidedef_t);
    ctx->origsecs=original[3].len/sizeof(raw_sector_t);
    if(ctx->origsecs!=ctx->oldsecs)fail("normal BSP changed source sector indices");
    ctx->author_lines=(const raw_linedef_t *)original[1].data;
    ctx->author_sides=(const raw_sidedef_t *)original[2].data;
    ctx->author_secs=(const raw_sector_t *)original[3].data;
    ctx->refs=checked((size_t)ctx->oldsecs*sizeof(SurfaceSet));
    ctx->volumes=checked((size_t)ctx->oldsecs*sizeof(VolumeSet));
    ctx->volume_edge=checked((size_t)ctx->oldlines);
    ctx->mixed_band=checked((size_t)ctx->oldlines);
    ctx->groups=checked((size_t)ctx->oldsecs*sizeof(Group));
    ctx->parent=checked((size_t)ctx->oldsecs*sizeof(int));
    ctx->source_to_line=checked((size_t)ctx->origlines*sizeof(int));
    ctx->wallhead=checked((size_t)ctx->oldlines*sizeof(int));
    init(&ctx->wallrefs,sizeof(WallRef),D64_UNSIGNED_RECORD_LIMIT);
    for(i=0;i<ctx->oldsecs;i++)ctx->parent[i]=i;
    for(i=0;i<ctx->origlines;i++)ctx->source_to_line[i]=-1;
    for(i=0;i<ctx->oldlines;i++){
        int src=LookupLinedef(i)->source_index;
        if(src<0||src>=ctx->origlines||ctx->source_to_line[src]>=0)
            fail("invalid source-to-compiled linedef mapping");
        ctx->source_to_line[src]=i;
        ctx->wallhead[i]=-1;
    }
}
static int tokenize(char *s,char **out,int max) {
    int n=0;
    while(*s){
        while(isspace((unsigned char)*s))s++;
        if(!*s)break;
        if(n==max)return -1;
        out[n++]=s;
        while(*s&&!isspace((unsigned char)*s))s++;
        if(*s)*s++=0;
    }
    return n;
}
static int volume_cmp(const void *a,const void *b) {
    const Volume *x=a,*y=b;
    if(x->lo!=y->lo)return x->lo-y->lo;
    return x->donor-y->donor;
}
static int has_volume(int sector,int donor) {
    int i;
    if(sector<0)return 0;
    if(sector>=ctx->oldsecs)fail("invalid physical sector reference");
    for(i=0;i<ctx->volumes[sector].n;i++)
        if(ctx->volumes[sector].v[i].donor==donor)return 1;
    return 0;
}
static int is_receptor(int sector) {
    return ctx->refs[sector].n||ctx->volumes[sector].n;
}
static void parse_fs2(lump_t *meta) {
    char *line,*next,*comment,*w[5];
    int header=0,n,i,j,a,b,which,rc;
    if(meta->length<=0||!meta->data)fail("empty metadata");
    init_fs2();
    ctx->meta=checked((size_t)meta->length+1);
    memcpy(ctx->meta,meta->data,meta->length);
    if(memchr(ctx->meta,0,meta->length))fail("embedded NUL in metadata");
    for(line=ctx->meta;line;line=next){
        next=strchr(line,'\n');if(next)*next++=0;
        comment=strchr(line,'#');if(comment)*comment=0;
        n=tokenize(line,w,5);if(n<0)fail("too many FS2 directive fields");if(!n)continue;
        if(!header){if(n!=1||strcmp(w[0],"FS2"))fail("expected FS2 header");header=1;continue;}
        if(!strcmp(w[0],"surface")){
            SurfaceSet *r;SurfaceRef ref;
            if(n!=3&&n!=4)fail("surface requires receptor, donor, optional floor/ceiling");
            a=source_number(w[1],ctx->origsecs);b=source_number(w[2],ctx->origsecs);
            if(a==b)fail("a sector cannot receive its own surface");
            which=0;
            if(n==4){
                if(!strcmp(w[3],"ceiling"))which=1;
                else if(strcmp(w[3],"floor"))fail("expected floor or ceiling");
            }
            ref=(SurfaceRef){b,which};r=&ctx->refs[a];
            for(j=0;j<r->n;j++)if(!refcmp(&r->ref[j],&ref))fail("duplicate surface relationship");
            r->ref=grow_refs(r->ref,&r->capacity,r->n,sizeof(*r->ref));
            r->ref[r->n++]=ref;
        }else if(!strcmp(w[0],"volume")){
            VolumeSet *r;raw_sector_t source;
            if(n!=3)fail("volume requires receptor and donor sector indices");
            a=source_number(w[1],ctx->origsecs);b=source_number(w[2],ctx->origsecs);
            if(a==b)fail("a sector cannot receive its own volume");
            r=&ctx->volumes[a];
            if(has_volume(a,b))fail("duplicate volume relationship");
            r->v=grow_refs(r->v,&r->capacity,r->n,sizeof(*r->v));
            source=ctx->author_secs[b];
            r->v[r->n++]=(Volume){b,source.floor_h,source.ceil_h,-1,-1};
            ctx->nvolumes++;
        }else if(!strcmp(w[0],"wall")){
            WallRef ref;int k;
            if(n!=3)fail("wall requires receptor and donor linedef indices");
            a=source_number(w[1],ctx->origlines);b=source_number(w[2],ctx->origlines);
            if(a==b)fail("a linedef cannot receive its own wall");
            rc=ctx->source_to_line[a];
            if(rc<0||ctx->source_to_line[b]<0)fail("referenced linedef was pruned (zero length)");
            if(EnhancedNoBsp(a)){
                PrintWarn("ENHANCED: No BSP receptor %d has no drawable wall edge\n",a);
                continue;
            }
            for(k=ctx->wallhead[rc];k>=0;k=AT(ctx->wallrefs,WallRef,k).next)
                if(AT(ctx->wallrefs,WallRef,k).donor==b)fail("duplicate wall relationship");
            ref=(WallRef){rc,b,ctx->wallhead[rc],0,0};
            ctx->wallhead[rc]=append(&ctx->wallrefs,&ref);
        }else if(!strcmp(w[0],"clip")||!strcmp(w[0],"blind")||
                 !strcmp(w[0],"noblockmap")||!strcmp(w[0],"mergesides")||
                 !strcmp(w[0],"noflats")||!strcmp(w[0],"nobsp")||!strcmp(w[0],"label")) {
            /* Validated and indexed by read_metadata_options before normal BSP. */
        }else fail("unknown FS2 directive");
    }
    if(!header)fail("missing FS2 header");
    for(i=0;i<ctx->oldsecs;i++)if(ctx->refs[i].n){
        SurfaceSet *r=&ctx->refs[i];
        qsort(r->ref,r->n,sizeof(SurfaceRef),refcmp);
        for(j=0;j<r->n;j++)if(is_receptor(r->ref[j].donor))
            fail("surface donor must not also be a receptor (chained surfaces unsupported)");
    }
    for(i=0;i<ctx->oldsecs;i++)if(ctx->volumes[i].n){
        VolumeSet *r=&ctx->volumes[i];
        qsort(r->v,r->n,sizeof(Volume),volume_cmp);
        for(j=0;j<r->n;j++){
            Volume v=r->v[j];
            if(is_receptor(v.donor))
                fail("volume donor must not also be a receptor");
        }
    }
    /* Connect neighboring receptors which request the identical donor set.
       Disjoint pools stay independent even if they use the same donors. */
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        a=sideowner(l,0);b=sideowner(l,1);
        if(a<0||b<0)continue;
        if(a>=ctx->oldsecs||b>=ctx->oldsecs)fail("invalid physical sector reference");
        if(ctx->refs[a].n&&ctx->refs[b].n&&same_refs(&ctx->refs[a],&ctx->refs[b]))
            fs_connect_components(a,b);
    }
    for(i=0;i<ctx->oldsecs;i++)if(ctx->refs[i].n){
        Group *g;raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        a=component(i);
        if(ctx->membership[a]<0){
            SurfaceSet *r=&ctx->refs[a];
            ctx->membership[a]=ctx->ng++;
            g=&ctx->groups[ctx->membership[a]];
            g->mins=32767;g->maxs=-32768;g->template=-1;g->np=r->n;
            g->p=checked((size_t)g->np*sizeof(*g->p));
            g->surfaces=checked((size_t)(g->np+1)*sizeof(*g->surfaces));
            g->walls=checked((size_t)g->np*sizeof(*g->walls));
            g->extra_ceilings=checked((size_t)g->np*sizeof(*g->extra_ceilings));
            g->order=checked((size_t)(3*g->np+1)*sizeof(*g->order));
            for(j=0;j<r->n;j++){
                SurfaceRef ref=r->ref[j];
                raw_sector_t donor=ctx->author_secs[ref.donor];
                g->p[j]=(Plane){ref.ceiling?donor.ceil_h:donor.floor_h,donor.floor_index,donor.ceiling_index,ref.donor};
            }
        }
        ctx->membership[i]=ctx->membership[a];
        g=&ctx->groups[ctx->membership[i]];
        if(g->template<0||s.floor_h<g->mins){g->mins=s.floor_h;g->template=i;}
        if(s.ceil_h>g->maxs)g->maxs=s.ceil_h;
    }

}
static int minheight(int a,int b){return a<b?a:b;}
static int maxheight(int a,int b){return a>b?a:b;}
/* Decide whether a side's source sector actually supplies an adjacent
 * volume, or is a legacy equal-range companion control. Prefer identity
 * over heights, so intersecting volumes do not steal each other's walls. */
static int volume_material(int li,int donor) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    return has_volume(sideowner(l,0),donor)||has_volume(sideowner(l,1),donor);
}
static int donor_side(int k,int flip,raw_sidedef_t *style) {
    WallRef r=AT(ctx->wallrefs,WallRef,k);
    raw_linedef_t l=ctx->author_lines[r.donor];
    int si=flip?l.sidedef2:l.sidedef1;
    if(si==D64_NO_INDEX)return 0;
    if(si>=ctx->origsides)fail("invalid wall donor sidedef");
    *style=ctx->author_sides[si];
    if(style->sector>=ctx->origsecs)fail("invalid wall donor sector");
    return 1;
}
/* New DB64 Classic standalone bands use the middle slot. Legacy donated
 * wall styles use upper/lower slots. A real cap-owned control can use both.
 * Do not let standalone middle-only bands replace an entire native span. */
static int explicit_band(int li,raw_sidedef_t s) {
    return !volume_material(li,s.sector)&&D64TextureVisible(s.mid_index)&&
        !D64TextureVisible(s.lower_index)&&!D64TextureVisible(s.upper_index);
}
static void find_mixed_bands(void) {
    int i,flip,k;
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int a=sideowner(l,0),b=sideowner(l,1);
        if(a>=ctx->oldsecs||b>=ctx->oldsecs)fail("invalid physical sector reference");
        int mixed=(a>=0&&(ctx->membership[a]>=0||ctx->volumes[a].n))||
                  (b>=0&&(ctx->membership[b]>=0||ctx->volumes[b].n));
        if(!mixed)continue;
        for(flip=0;flip<2;flip++){
            int own=flip?b:a;
            if(own<0)continue;
            for(k=ctx->wallhead[i];k>=0;k=AT(ctx->wallrefs,WallRef,k).next){
                raw_sidedef_t sd;raw_sector_t room,range;
                if(!donor_side(k,flip,&sd)||!explicit_band(i,sd))continue;
                /* A companion paired donor can have the same range as an
                 * adjacent volume but a distinct control sector identity:
                 * preserve the legacy path in that ambiguous case. */
                int q,match=0;
                range=ctx->author_secs[sd.sector];
                for(q=0;q<2;q++){
                    int o=q?b:a,j;
                    if(o<0)continue;
                    for(j=0;j<ctx->volumes[o].n;j++){
                        Volume v=ctx->volumes[o].v[j];
                        if(v.lo==range.floor_h&&v.hi==range.ceil_h)match=1;
                    }
                }
                room=AT(ctx->sec,raw_sector_t,own);
                if(!match&&maxheight(range.floor_h,room.floor_h)<minheight(range.ceil_h,room.ceil_h))
                    ctx->mixed_band[i]=1;
            }
        }
    }
}
/* Front matches front; back matches back. Source-sector vertical extent
   selects the existing render wall band. Do not stretch a partial interval
   or select between competing donors silently. Absent sides are skipped. */
static unsigned native_wall_scroll(int line,int flip) {
    return flip?0:AT(ctx->line,raw_linedef_t,line).renderflags&LINEFLAG_SCROLL_MASK;
}
/* Reconstructed native walls must keep the original material flags,
 * not force interpolation on walls explicitly authored without gradients.
 * Scrolling still belongs only to the source front sidedef. */
static WallMaterial native_wall_material(int line,int flip) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,line);
    if(flip)l.renderflags&=~LINEFLAG_SCROLL_MASK;
    return donor_wall_material(l);
}
static raw_sidedef_t wall_style(int line,int flip,int lo,int hi,raw_sidedef_t fallback,WallMaterial *material) {
    int i,chosen=-1;raw_sidedef_t style=fallback;
    *material=native_wall_material(line,flip);
    if(!ctx->wallhead||hi<=lo)return fallback;
    for(i=ctx->wallhead[line];i>=0;i=AT(ctx->wallrefs,WallRef,i).next){
        WallRef *r=&AT(ctx->wallrefs,WallRef,i);
        raw_linedef_t l=ctx->author_lines[r->donor];
        int side=flip?l.sidedef2:l.sidedef1;
        raw_sidedef_t s;raw_sector_t range;
        if(side==D64_NO_INDEX)continue;
        if(side>=ctx->origsides)fail("wall donor has invalid sidedef");
        s=ctx->author_sides[side];
        if(s.sector>=ctx->origsecs)fail("wall donor has invalid sector");
        range=ctx->author_secs[s.sector];
        if(volume_material(line,s.sector)||explicit_band(line,s))continue;
        if(range.floor_h>=range.ceil_h||range.floor_h>=hi||range.ceil_h<=lo)continue;
        /* Partial and additional donors can become independent bands;
         * the most recently authored full-span donation sets the base. */
        if(range.floor_h>lo||range.ceil_h<hi||chosen>=0)continue;
        chosen=i;
        *material=donor_wall_material(l);
        style.x_offset=s.x_offset;style.y_offset=s.y_offset;
        style.upper_index=s.upper_index;style.lower_index=s.lower_index;
        r->used=1;r->handled|=1u<<flip;
    }
    return style;
}

static unsigned vertex_slot(raw_vertex_t v) {
    unsigned slot=UtilVertexHash(v.x,v.y)&(VERTEX_HASH_CAPACITY-1);
    while(ctx->vertexhash[slot]){
        raw_vertex_t old=AT(ctx->vert,raw_vertex_t,ctx->vertexhash[slot]-1);
        if(old.x==v.x&&old.y==v.y)break;
        slot=(slot+1)&(VERTEX_HASH_CAPACITY-1);
    }
    return slot;
}
static int vertex(Point p) {
    raw_vertex_t v; int i; unsigned slot; double xx=p.x*D64_FIXED_SCALE,yy=p.y*D64_FIXED_SCALE;
    if(xx<INT32_MIN||xx>INT32_MAX||yy<INT32_MIN||yy>INT32_MAX)fail("vertex outside fixed-point range");
    v.x=(int32_t)llround(xx);v.y=(int32_t)llround(yy);
    slot=vertex_slot(v);
    if(ctx->vertexhash[slot])return ctx->vertexhash[slot]-1;
    i=append(&ctx->vert,&v);ctx->vertexhash[slot]=i+1;return i;
}
static Point point(int i) {
    raw_vertex_t v;
    if(i>=ctx->vert.n)fail("invalid vertex");
    v=AT(ctx->vert,raw_vertex_t,i);return (Point){v.x/D64_FIXED_SCALE,v.y/D64_FIXED_SCALE};
}
static int sector(int templ,int f,int c,int ft,int ct) {
    raw_sector_t s=AT(ctx->sec,raw_sector_t,templ);
    s.floor_h=f;s.ceil_h=c;s.floor_index=ft;s.ceiling_index=ct;
    /* Preserve native properties, except the liquid effect on a deliberately
       blank helper floor. The engine draws floorpic+1 before floorpic for
       liquids: BLANK+1 is a real unrelated texture, not a blank surface.
       Do not let underside or wall-only leaves introduce that extra plane. */
    if(!D64TextureVisible(ft))s.flag &= ~SECTORFLAG_LIQUID;
    ctx->sector_source[ctx->sec.n]=ctx->sector_source[templ];
    return append(&ctx->sec,&s);
}
static int surface_floor_sector(int donor,int f,int c,int ft,int ct) {
    return sector(donor,f,c,ft,ct);
}
static int surface_ceiling_sector(int donor,int f,int c,int ft,int ct) {
    return sector(donor,f,c,ft,ct);
}
/* A shared interval can hold only one native tag, special and flag word.
 * Give incompatible visible ceiling properties their own leaf rather
 * than masking or merging either donor's authored properties. */
/* Keep the faces in distinct sectors for initial-height sorting, even
 * when native tags and properties happen to match. */
static int shared_surface_sector(int donor,int f,int c,int ft,int ct,
                                 int ceiling_donor,int *extra) {
    *extra=-1;
    if(D64TextureVisible(ct)) {
        *extra=sector(ceiling_donor,f,c,D64_TEXHASH_BLANK,ct);
        ct=D64_TEXHASH_BLANK;
    }
    return sector(donor,f,c,ft,ct);
}
/* Only generated, inert blank sides may use this pool. Sector ownership is
 * part of the key; never merge authored sides or drawable material. */
static int blank_helper_side(raw_sidedef_t s) {
    int *entry=&ctx->blank_helper_side[s.sector];
    if(*entry){ctx->reused_helper_sides++;return *entry-1;}
    *entry=append(&ctx->side,&s)+1;
    return *entry-1;
}
static int newline(int a,int b,int front,int back,raw_sidedef_t s,int noocc,WallMaterial material) {
    raw_sidedef_t t={0,0,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK,D64_TEXHASH_MISSING,0};
    raw_linedef_t l={0};s.sector=front;t.sector=back;
    l.start=a;l.end=b;
    /* These generated lines really have two sidedefs, and must remain
       outside the physical BLOCKMAP. Preserve every other authored bit. */
    l.flags=(uint16_t)material|LINEFLAG_TWO_SIDED|(noocc?LINEFLAG_NO_OCCLUSION:0);
    l.renderflags=(uint8_t)(material>>16);
    l.textureflags=(uint8_t)(material>>24)|LINEFLAG_NO_BLOCKMAP;
    l.type=(uint8_t)(material>>32);
    l.usetype=(uint8_t)(material>>40);
    l.tag=(uint16_t)(material>>48);
    /* The generated reverse side has no visible material. Don't share
       sides of lines with native actions, tags or render/scroll flags.
       Keep the front unique, except for the entirely inert ownership
       anchor (identified by its reserved endpoints and identical sides). */
    if(!l.type&&!l.usetype&&!l.tag&&!l.renderflags) {
        if(!material && a==ctx->anchor_v1 && b==ctx->anchor_v2 &&
           front==back && !memcmp(&s,&t,sizeof(s)))
            l.sidedef1=blank_helper_side(s);
        else l.sidedef1=append(&ctx->side,&s);
        l.sidedef2=blank_helper_side(t);
    } else {
        l.sidedef1=append(&ctx->side,&s);
        l.sidedef2=append(&ctx->side,&t);
    }
    return append(&ctx->line,&l);
}
static int anchor(int owner) {
    raw_sidedef_t s={0,0,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK,D64_TEXHASH_MISSING,0};
    if(ctx->anchor[owner]<0)
        ctx->anchor[owner]=newline(ctx->anchor_v1,ctx->anchor_v2,owner,owner,s,
            ctx->paired_cap_sector[owner],0);
    return ctx->anchor[owner];
}
static void addwall(int li,int side,int owner,int back,raw_sidedef_t s,int noocc,WallMaterial material) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);Wall w;
    s.mid_index=D64_TEXHASH_MISSING;
    w.line=newline(side?l.end:l.start,side?l.start:l.end,owner,back,s,noocc,material);
    w.owner=owner;w.source=li;w.side=side;w.standalone=0;w.covered=0;w.covered_length=0;
    append(&ctx->walls,&w);
}
/* A render-only lower wall piece. The receiving room is physical; the
 * vertical limits and style are donated. */
static void add_band(int li,int flip,int lo,int hi,int ceiling,raw_sidedef_t style,WallMaterial material) {
    int lower,upper;
    if(lo>=hi)return;
    lower=sector(style.sector,lo,ceiling,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
    upper=sector(style.sector,hi,ceiling,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
    style.upper_index=D64_TEXHASH_BLANK;
    addwall(li,flip,lower,upper,style,1,material);
    AT(ctx->walls,Wall,ctx->walls.n-1).standalone=1;
}
/* A standalone middle-slot band uses one render-only front sector. Its
 * floor and ceiling remain independent native action targets. Only the
 * generated line's sidedness is adjusted to match its actual sidedefs. */
static void native_middle_band(int li,int flip,int lo,int hi,raw_sidedef_t style,WallMaterial material) {
    raw_linedef_t src=AT(ctx->line,raw_linedef_t,li),l={0};
    Wall w={0};
    int local=sector(style.sector,lo,hi,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
    l.start=flip?src.end:src.start;l.end=flip?src.start:src.end;
    l.flags=((uint16_t)material&~LINEFLAG_TWO_SIDED)|LINEFLAG_NO_OCCLUSION;
    l.renderflags=(uint8_t)(material>>16);
    l.textureflags=(uint8_t)(material>>24)|LINEFLAG_NO_BLOCKMAP;
    l.type=(uint8_t)(material>>32);l.usetype=(uint8_t)(material>>40);l.tag=(uint16_t)(material>>48);
    style.sector=local;style.upper_index=D64_TEXHASH_BLANK;style.lower_index=D64_TEXHASH_BLANK;
    l.sidedef1=append(&ctx->side,&style);l.sidedef2=D64_NO_INDEX;
    w.line=append(&ctx->line,&l);w.owner=local;w.source=li;w.side=flip;w.standalone=1;
    append(&ctx->walls,&w);
}
/* Do not rewrite the physical line used by collision or map actions.
 * Its rendering alias preserves sector ownership, but a replaced texture
 * is blanked and the alias does not prematurely occlude the render bands. */
static void blank_physical_slot(int li,int flip,int slot) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    int alias=ctx->physical_alias[li],si;
    raw_sidedef_t sd;
    if(alias>=0)l=AT(ctx->line,raw_linedef_t,alias);
    si=flip?l.sidedef2:l.sidedef1;
    if(si==D64_NO_INDEX)return;
    sd=AT(ctx->side,raw_sidedef_t,si);
    if(slot==0)sd.mid_index=D64_TEXHASH_BLANK;
    else if(slot==1)sd.lower_index=D64_TEXHASH_BLANK;
    else sd.upper_index=D64_TEXHASH_BLANK;
    si=append(&ctx->side,&sd);
    if(flip)l.sidedef2=si;else l.sidedef1=si;
    l.flags|=LINEFLAG_NO_OCCLUSION;
    l.textureflags|=LINEFLAG_NO_BLOCKMAP;
    /* If the alias shares the original front side, let only the physical
       line advance its offsets. If the front was cloned, animate it too. */
    l.renderflags&=~LINEFLAG_SCROLL_MASK;
    if(l.sidedef1!=AT(ctx->line,raw_linedef_t,li).sidedef1)
        l.renderflags|=native_wall_scroll(li,0);
    if(alias>=0)AT(ctx->line,raw_linedef_t,alias)=l;
    else ctx->physical_alias[li]=append(&ctx->line,&l);
}
/* Native backing for independent middle bands. Keep the
 * complete real native wall, with its own floor and ceiling and offsets.
 * Two-sided walls reference the actual adjacent physical sector, so the
 * step/soffit still follows that sector's native movement. This line is
 * itself a render-only alias; the physical original remains intact. */
static void native_band_backing(int li,int flip,int own,int opp,raw_sidedef_t style) {
    raw_linedef_t src=AT(ctx->line,raw_linedef_t,li);
    raw_sector_t room=AT(ctx->sec,raw_sector_t,own);
    WallMaterial material=native_wall_material(li,flip);
    if(opp<0) {
        if(!D64TextureVisible(style.mid_index))return;
        native_middle_band(li,flip,room.floor_h,room.ceil_h,style,material);
        blank_physical_slot(li,flip,0);
        return;
    }
    if(!D64TextureVisible(style.upper_index)&&!D64TextureVisible(style.lower_index)&&
       !(D64TextureVisible(style.mid_index)&&(material&LINEFLAG_RENDER_MIDDLE)))return;
    {
        int local=sector(own,room.floor_h,room.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
        Wall w={0};
        w.line=newline(flip?src.end:src.start,flip?src.start:src.end,local,opp,style,1,material);
        w.owner=local;w.source=li;w.side=flip;w.standalone=1;
        append(&ctx->walls,&w);
        /* Render the native side once, in the backing leaf. Retain all
         * original sidedefs, flags, action and tag in the physical map. */
        if(D64TextureVisible(style.lower_index))blank_physical_slot(li,flip,1);
        if(D64TextureVisible(style.upper_index))blank_physical_slot(li,flip,2);
        if(D64TextureVisible(style.mid_index)&&(material&LINEFLAG_RENDER_MIDDLE))
            blank_physical_slot(li,flip,0);
    }
}
/* Keep each affected native solid span continuously textured behind the
 * donated bands. Cutting out the initial band interval leaves a permanent
 * hole when its native tagged action moves it. Emit the backing after the
 * bands in the existing render order, retaining the receiver's own sector
 * properties and linedef material (never the donor's tag or flags).
 * The physical line remains unchanged. */
static void native_span(int li,int flip,int lo,int hi,int ceiling,int slot,
                        raw_sidedef_t source_side,int first,int last,int force) {
    int j,overlap=force,tex,source_lo=lo,source_hi=hi;
    WallMaterial material=native_wall_material(li,flip);
    int other=sideowner(AT(ctx->line,raw_linedef_t,li),1-flip);
    if(other>=0){
        raw_sector_t adjacent=AT(ctx->sec,raw_sector_t,other);
        if(slot==1)source_hi=adjacent.floor_h;
        if(slot==2)source_lo=adjacent.ceil_h;
    }
    if(lo>=hi)return;
    tex=slot==0?source_side.mid_index:slot==1?source_side.lower_index:source_side.upper_index;
    if(!D64TextureVisible(tex))return;
    for(j=first;j<last;j++){
        Wall w=AT(ctx->walls,Wall,j);
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,w.line);
        int bot=sideowner(l,0),top=sideowner(l,1);
        if(AT(ctx->sec,raw_sector_t,bot).floor_h<hi&&
           (top<0?AT(ctx->sec,raw_sector_t,bot).ceil_h:AT(ctx->sec,raw_sector_t,top).floor_h)>lo){overlap=1;break;}
    }
    if(!overlap)return;
    blank_physical_slot(li,flip,slot);
    {
        raw_sidedef_t style=source_side;
        style.lower_index=tex;
        style.y_offset=(uint16_t)native_wall_y(source_side.y_offset,slot,source_lo,source_hi,
                                               hi,ceiling,material);
        add_band(li,flip,lo,hi,ceiling,style,material);
    }
}
/* A volume cap touching a solid boundary needs the same independent wall
 * rendering order that fixed false planes on single-sided room walls. */
static void volume_solid_wall(int li,int flip,int owner) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    int si=flip?l.sidedef2:l.sidedef1,local;
    raw_sidedef_t side=AT(ctx->side,raw_sidedef_t,si);
    raw_sector_t room=AT(ctx->sec,raw_sector_t,owner);
    Wall w={0};
    if(ctx->physical_alias[li]>=0||!D64TextureVisible(side.mid_index))return;
    local=sector(owner,room.floor_h,room.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
    l.start=flip?l.end:l.start;
    l.end=flip?AT(ctx->line,raw_linedef_t,li).start:l.end;
    l.flags&=~LINEFLAG_TWO_SIDED;
    /* This independently drawn, one-sided wall alias must not close the
     * occlusion columns before the physical floor/ceiling backing leaf
     * is visited. Keep the authored wall and its flags unchanged. */
    l.flags|=LINEFLAG_NO_OCCLUSION;
    l.textureflags|=LINEFLAG_NO_BLOCKMAP;
    if(flip)l.renderflags&=~LINEFLAG_SCROLL_MASK;
    side.sector=local;l.sidedef1=append(&ctx->side,&side);l.sidedef2=D64_NO_INDEX;
    w.line=append(&ctx->line,&l);w.owner=local;w.source=li;w.side=flip;w.standalone=1;
    append(&ctx->walls,&w);
    blank_physical_slot(li,flip,0);
}
/* A volume can have independently styled inside/exterior faces. Blank
 * or absent donor sides are valid. An unrelated overlapping donor is
 * a separate band, not a reason to invalidate this volume. */
static int volume_style(int li,int flip,Volume v,raw_sidedef_t *style,WallMaterial *material,int *middle) {
    int k,pass;
    /* First match the actual cap donor. On older two-control outlines,
     * the other side can have a different sector at the same heights. */
    for(pass=0;pass<2;pass++){
        int found=0,chosen=-1;
        for(k=ctx->wallhead[li];k>=0;k=AT(ctx->wallrefs,WallRef,k).next){
            WallRef *r=&AT(ctx->wallrefs,WallRef,k);
            raw_sidedef_t sd;raw_sector_t range;
            if(!donor_side(k,flip,&sd))continue;
            range=ctx->author_secs[sd.sector];
            if(pass==0){if(sd.sector!=v.donor)continue;}
            else {
                if(volume_material(li,sd.sector)||range.floor_h!=v.lo||range.ceil_h!=v.hi)continue;
                /* A companion side can only be consumed once. */
                if(r->handled&(1u<<flip))continue;
            }
            if(v.lo>=v.hi){r->used=1;r->handled|=1u<<flip;continue;}
            found=1;
            int uses_middle=!D64TextureVisible(sd.lower_index);
            if(uses_middle)sd.lower_index=sd.mid_index;
            if(!D64TextureVisible(sd.lower_index)){
                r->used=1;r->handled|=1u<<flip;
                continue;
            }
            if(chosen>=0)continue; /* most recent matching cap-side style wins */
            sd.upper_index=D64_TEXHASH_BLANK;*style=sd;*middle=uses_middle;chosen=k;
        }
        if(chosen>=0){
            WallRef *r=&AT(ctx->wallrefs,WallRef,chosen);
            *material=donor_wall_material(ctx->author_lines[r->donor]);
            r->used=1;r->handled|=1u<<flip;
            return 1;
        }
        if(found)return 0;
    }
    return 0;
}
static void make_volumes(void) {
    int i,j,flip;
    if(!ctx->nvolumes)return;
    /* All cap sectors are allocated first so the outside wall can use the
       actual top cap sector as its back owner, just like the tested cube. */
    for(i=0;i<ctx->oldsecs;i++){
        VolumeSet *r=&ctx->volumes[i];
        raw_sector_t room=AT(ctx->sec,raw_sector_t,i);
        for(j=0;j<r->n;j++){
            Volume *v=&r->v[j];
            raw_sector_t donor=ctx->author_secs[v->donor];
            /* Even a blank top is needed as the height reference of wall
               bands, but a blank cap does not need a visible BSP leaf. */
            v->top=surface_floor_sector(v->donor,v->hi,maxheight(room.ceil_h,v->hi),
                donor.floor_index==D64_TEXHASH_MISSING?D64_TEXHASH_BLANK:donor.floor_index,D64_TEXHASH_BLANK);
            v->bottom=surface_ceiling_sector(v->donor,minheight(room.floor_h,v->lo),v->lo,D64_TEXHASH_BLANK,
                donor.ceiling_index==D64_TEXHASH_MISSING?D64_TEXHASH_BLANK:donor.ceiling_index);
        }
    }
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int owners[2]={sideowner(l,0),sideowner(l,1)};
        for(flip=0;flip<2;flip++){
            int inside=owners[flip],outside=owners[1-flip];
            VolumeSet *r;
            raw_sector_t room,other;
            if(inside<0)continue;
            if(inside>=ctx->oldsecs||outside>=ctx->oldsecs)fail("invalid volume boundary sector");
            r=&ctx->volumes[inside];
            if(!r->n)continue;
            room=AT(ctx->sec,raw_sector_t,inside);
            for(j=0;j<r->n;j++){
                Volume v=r->v[j];
                raw_sidedef_t sd;
                int low,middle=0;WallMaterial material=0;
                if(has_volume(outside,v.donor))continue; /* no shared internal wall */
                if(outside<0){
                    /* Nothing on the void side to render. Keep the real
                       wall and the volume caps, without an exterior band. */
                    if(!ctx->mixed_band[i])volume_solid_wall(i,flip,inside);
                    continue;
                }
                if(!(l.flags&LINEFLAG_TWO_SIDED))
                    fail("volume receptor has two sidedefs but lacks the two-sided flag");
                other=AT(ctx->sec,raw_sector_t,outside);
                ctx->volume_edge[i]=1;
                if(volume_style(i,1-flip,v,&sd,&material,&middle)){
                    /* Do not bake physical clipping into movable endpoints.
                     * Keep the native top cap's floor as the upper wall edge,
                     * and a complete donor-owned floor as its lower edge.
                     * Ordinary physical surfaces must hide off-room portions. */
                    if(v.lo<v.hi){
                        int ceiling=maxheight(other.ceil_h,v.hi);
                        low=sector(sd.sector,v.lo,ceiling,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                        sd.y_offset=(uint16_t)(middle?middle_wall_y(sd.y_offset,v.lo,v.hi,v.hi,ceiling,material):
                                                       donated_wall_y(sd.y_offset,v.hi,v.hi,material));
                        addwall(i,1-flip,low,v.top,sd,1,material);
                        AT(ctx->walls,Wall,ctx->walls.n-1).standalone=1;
                    }
                }
                /* Respect an explicitly linked interior side; a one-sided
                   donor instead leaves the inside faces invisible. */
                if(volume_style(i,flip,v,&sd,&material,&middle)){
                    if(v.lo<v.hi){
                        int ceiling=maxheight(room.ceil_h,v.hi);
                        low=sector(sd.sector,v.lo,ceiling,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                        sd.y_offset=(uint16_t)(middle?middle_wall_y(sd.y_offset,v.lo,v.hi,v.hi,ceiling,material):
                                                       donated_wall_y(sd.y_offset,v.hi,v.hi,material));
                        addwall(i,flip,low,v.top,sd,1,material);
                        AT(ctx->walls,Wall,ctx->walls.n-1).standalone=1;
                    }
                }
            }
        }
    }
}
/* A wall not consumed by a cap or legacy wall-style donation can be a
 * standalone trimmed wall, also along an enhanced receptor boundary.
 * Both boundary flats are blank. Use the native middle slot for
 * middle-slot donors, preserving both authored vertical edges. Legacy
 * lower-slot donors retain the previous clipped lower-wall construction.
 * Emit these render owners only in cells touching the receptor edge. */
static void make_bands(void) {
    int i,flip,k;
    if(!ctx->wallhead)return;
    for(i=0;i<ctx->oldlines;i++)if(ctx->wallhead[i]>=0){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int f=sideowner(l,0),b=sideowner(l,1);
        if(f>=ctx->oldsecs||b>=ctx->oldsecs)fail("invalid receptor sector");
        if(f>=0&&b>=0&&!(l.flags&LINEFLAG_TWO_SIDED))fail("receptor has two sidedefs but lacks the two-sided flag");
        for(flip=0;flip<2;flip++){
            int own=flip?b:f,opp=flip?f:b,first=ctx->walls.n,last,native_middle=0;
            raw_sidedef_t receiver;
            raw_sector_t room;
            if(own<0)continue;
            room=AT(ctx->sec,raw_sector_t,own);
            receiver=AT(ctx->side,raw_sidedef_t,flip?l.sidedef2:l.sidedef1);
            for(k=ctx->wallhead[i];k>=0;k=AT(ctx->wallrefs,WallRef,k).next){
                WallRef *r=&AT(ctx->wallrefs,WallRef,k);
                raw_linedef_t source=ctx->author_lines[r->donor];
                int si=flip?source.sidedef2:source.sidedef1,lo,hi;
                raw_sidedef_t style;raw_sector_t range;WallMaterial material;
                if(si==D64_NO_INDEX)continue;
                if(r->handled&(1u<<flip))continue;
                if(si>=ctx->origsides)fail("invalid standalone wall donor sidedef");
                style=ctx->author_sides[si];
                if(style.sector>=ctx->origsecs)fail("invalid standalone wall donor sector");
                range=ctx->author_secs[style.sector];
                if(volume_material(i,style.sector))continue;
                /* Clip to the visible room on this side, not to the
                   shared opening. A band can decorate a solid wall, too. */
                lo=range.floor_h>room.floor_h?range.floor_h:room.floor_h;
                hi=range.ceil_h<room.ceil_h?range.ceil_h:room.ceil_h;
                int middle=!D64TextureVisible(style.lower_index);
                if(middle)style.lower_index=style.mid_index;
                r->used=1;
                material=donor_wall_material(source);
                /* Keep the authored interval even when partly or completely
                 * hidden. A later native action may reveal it. The receiver's
                 * physical geometry, not a compile-time clamp, hides it. */
                if(middle && D64TextureVisible(style.mid_index)) {
                    if(range.floor_h<range.ceil_h) {
                        native_middle_band(i,flip,range.floor_h,range.ceil_h,style,material);
                        native_middle=1;
                    }
                    continue;
                }
                if(lo>=hi||!D64TextureVisible(style.lower_index))continue;
                style.y_offset=(uint16_t)(middle?middle_wall_y(style.y_offset,range.floor_h,range.ceil_h,
                                                               hi,room.ceil_h,material):
                                                   donated_wall_y(style.y_offset,range.ceil_h,hi,material));
                add_band(i,flip,lo,hi,room.ceil_h,style,material);
            }
            last=ctx->walls.n;
            if(first==last&&!ctx->mixed_band[i]){
                /* A boundary with wall donors used entirely by volumes
                 * has no standalone band, but its real step/soffit still
                 * needs the same independent backing as an unlinked
                 * volume boundary. Otherwise the physical leaf paints
                 * that wall on top of the volume's horizontal caps. */
                if(opp>=0&&ctx->volumes[own].n&&ctx->membership[own]<0)
                    native_band_backing(i,flip,own,opp,receiver);
                continue;
            }
            if(native_middle) {
                native_band_backing(i,flip,own,opp,receiver);
                continue;
            }
            if(opp<0)native_span(i,flip,room.floor_h,room.ceil_h,room.ceil_h,0,receiver,first,last,ctx->mixed_band[i]);
            else {
                raw_sector_t other=AT(ctx->sec,raw_sector_t,opp);
                int low=other.floor_h<room.ceil_h?other.floor_h:room.ceil_h;
                int high=other.ceil_h>room.floor_h?other.ceil_h:room.floor_h;
                native_span(i,flip,room.floor_h,low,room.ceil_h,1,receiver,first,last,ctx->mixed_band[i]);
                native_span(i,flip,high,room.ceil_h,room.ceil_h,2,receiver,first,last,ctx->mixed_band[i]);
            }
        }
    }
    /* Build an adjacency list by physical line for quick edge lookup.
       Preserve insertion order for stable traversal across rebuilds. */
    ctx->bandhead=checked((size_t)ctx->oldlines*sizeof(int));
    ctx->bandnext=checked((size_t)ctx->walls.n*sizeof(int));
    for(i=0;i<ctx->oldlines;i++)ctx->bandhead[i]=-1;
    for(i=ctx->walls.n-1;i>=0;i--){
        Wall w=AT(ctx->walls,Wall,i);
        if(!w.standalone)continue;
        ctx->bandnext[i]=ctx->bandhead[w.source];ctx->bandhead[w.source]=i;
    }
}
static void make_donors(void) {
    int i,j,k,s;
    for(i=0;i<ctx->ng;i++){
        Group *g=&ctx->groups[i];Plane *p=g->p;int n=g->np;
        if(g->independent){
            g->bottomwall=-1;
            for(j=0;j<n;j++){
                int h=p[j].h;
                int top=surface_floor_sector(p[j].light,h,maxheight(h,g->maxs),p[j].top,D64_TEXHASH_BLANK);
                int bottom=surface_ceiling_sector(p[j].light,minheight(h,g->mins),h,D64_TEXHASH_BLANK,p[j].bottom);
                g->order[g->no++]=top;g->order[g->no++]=bottom;
            }
            continue;
        }
        g->surfaces[0]=shared_surface_sector(p[0].light,p[0].h,g->maxs,p[0].top,D64_TEXHASH_BLANK,
            g->template,&g->extra_ceilings[0]);
        for(j=1;j<n;j++)g->surfaces[j]=shared_surface_sector(p[j].light,p[j].h,p[j-1].h,p[j].top,p[j-1].bottom,
            p[j-1].light,&g->extra_ceilings[j]);
        g->surfaces[n]=surface_ceiling_sector(p[n-1].light,g->mins,p[n-1].h,D64_TEXHASH_BLANK,p[n-1].bottom);
        for(j=0;j<n-1;j++)g->walls[j]=sector(p[j].light,p[j+1].h,p[j].h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
        /* A single recessed plane could expose blocks of its submerged
           perimeter when the underside donor also owned that wall.
           KEX test 01-BottomWallFirst confirmed the independent blank-flat
           wall donor before T/U fixes both faces. Apply by topology (not
           by group ID); keep the validated multi-plane order unchanged.
           Emit only on cells that own submerged perimeter segs; the
           perimeter-only variant was also verified in KEX. */
        g->bottomwall=-1;
        if(n==1){
            g->bottomwall=sector(p[0].light,g->mins,p[0].h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
            g->order[g->no++]=g->bottomwall;
        }
        /* KEX-tested order: independent intermediate wall bands, top,
           bottom underside, then the shared horizontal sectors low -> high. */
        for(j=0;j<n-1;j++)g->order[g->no++]=g->walls[j];
        g->order[g->no++]=g->surfaces[0];
        if(g->extra_ceilings[0]>=0)g->order[g->no++]=g->extra_ceilings[0];
        g->order[g->no++]=g->surfaces[n];
        for(j=n-1;j>=1;j--){
            g->order[g->no++]=g->surfaces[j];
            if(g->extra_ceilings[j]>=0)g->order[g->no++]=g->extra_ceilings[j];
        }
    }
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int owners[2]={sideowner(l,0),sideowner(l,1)};
        if(ctx->mixed_band[i])continue; /* native fills plus independent bands */
        for(s=0;s<2;s++){
            int f=owners[s],b=owners[1-s],si=s?l.sidedef2:l.sidedef1,gi;
            raw_sector_t fs,bs;raw_sidedef_t side,clone;Group *g;WallMaterial material=0;
            if(f<0||f>=ctx->oldsecs||ctx->membership[f]<0)continue;
            gi=ctx->membership[f];g=&ctx->groups[gi];
            if(b>=ctx->oldsecs)fail("invalid back sector");
            fs=AT(ctx->sec,raw_sector_t,f);
            side=AT(ctx->side,raw_sidedef_t,si);clone=side;
            if(b<0) {
                /* KEX-confirmed separate-wall approach (test 06).
                   Keep the original linedef and sidedef in the physical
                   BLOCKMAP. For rendering, its grid-cell SEGs refer to a
                   coincident blank one-sided alias with NO_OCCLUSION and the
                   same physical sector. A separate textured one-sided wall
                   in the early independent leaf retains ordinary occlusion
                   and the original middle texture, flags and offsets.
                   The physical alias still has a one-sided boundary for
                   sight; neither generated line is in the BLOCKMAP. */
                if(fs.floor_h>=fs.ceil_h||!D64TextureVisible(side.mid_index))continue;
                k=ctx->localowner[f];
                if(k<0){
                    k=ctx->localowner[f]=sector(f,fs.floor_h,fs.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                }
                /* Keep the otherwise unused placeholder sector from the
                   tested 06 layout so its known-good baked output stays
                   identical; the visible wall is genuinely one-sided. */
                if(ctx->solidback[f]<0)
                    ctx->solidback[f]=sector(f,fs.ceil_h,fs.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                {
                    raw_linedef_t render=l;
                    raw_sidedef_t rs=AT(ctx->side,raw_sidedef_t,si);
                    Wall w={0};
                    render.start=s?l.end:l.start;render.end=s?l.start:l.end;
                    render.flags &= ~LINEFLAG_TWO_SIDED;
                    render.textureflags |= LINEFLAG_NO_BLOCKMAP;
                    if(s)render.renderflags&=~LINEFLAG_SCROLL_MASK;
                    rs.sector=k;render.sidedef1=append(&ctx->side,&rs);
                    render.sidedef2=D64_NO_INDEX;
                    w.line=append(&ctx->line,&render);
                    w.owner=k;w.source=i;w.side=s;append(&ctx->walls,&w);
                }
                {
                    raw_linedef_t alias=l;
                    raw_sidedef_t blank=clone;
                    blank.mid_index=D64_TEXHASH_BLANK;
                    alias.flags|=LINEFLAG_NO_OCCLUSION;
                    alias.textureflags|=LINEFLAG_NO_BLOCKMAP;
                    k=append(&ctx->side,&blank);
                    if(s){alias.sidedef2=k;alias.renderflags&=~LINEFLAG_SCROLL_MASK;}else alias.sidedef1=k;
                    ctx->physical_alias[i]=append(&ctx->line,&alias);
                }
                continue;
            } else {
                bs=AT(ctx->sec,raw_sector_t,b);
                /* Different groups use their own independent plane leaves;
                 * match physical wall heights, not the neighbor's stack. */
                /* Preserve the previously verified recessed-boundary ordering.
                   For open boundaries and other physical height differences use
                   the independent-wall route already used for internal steps. */
                if(ctx->wallhead[i]<0) {
                    /* An ordinary step or soffit belongs to the two physical
                       sectors, not the false plane(s). Keep an uninterrupted
                       native upper/lower wall, including slots that may open
                       later through native floor/ceiling actions. */
                    int low=D64TextureVisible(side.lower_index),up=D64TextureVisible(side.upper_index);
                    if(!low&&!up)continue;
                    k=ctx->localowner[f];
                    if(k<0)
                        k=ctx->localowner[f]=sector(f,fs.floor_h,fs.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                    if(!low)side.lower_index=D64_TEXHASH_BLANK;
                    if(!up)side.upper_index=D64_TEXHASH_BLANK;
                    addwall(i,s,k,b,side,1,native_wall_material(i,s));
                    if(low)clone.lower_index=D64_TEXHASH_BLANK;
                    if(up)clone.upper_index=D64_TEXHASH_BLANK;
                } else if(ctx->membership[b]>=0||g->independent||
                    bs.floor_h<g->p[0].h||bs.ceil_h<g->maxs||
                    fs.floor_h!=g->mins||fs.ceil_h!=g->maxs) {
                    int low=fs.floor_h<bs.floor_h,up=fs.ceil_h>bs.ceil_h;
                    if(!low&&!up)continue;
                    k=ctx->localowner[f];
                    if(k<0)
                        k=ctx->localowner[f]=sector(f,fs.floor_h,fs.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                    {
                        raw_sidedef_t lo=side,hi=side;
                        WallMaterial lo_material=native_wall_material(i,s),hi_material=lo_material;
                        if(low)lo=wall_style(i,s,fs.floor_h,bs.floor_h,side,&lo_material);
                        if(up)hi=wall_style(i,s,bs.ceil_h,fs.ceil_h,side,&hi_material);
                        if(low&&up&&(lo.x_offset!=hi.x_offset||lo.y_offset!=hi.y_offset||lo_material!=hi_material)){
                            /* Separate upper span with its own independent owner. */
                            int upperOwner=sector(f,fs.floor_h,fs.ceil_h,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
                            hi.lower_index=D64_TEXHASH_BLANK;
                            addwall(i,s,upperOwner,b,hi,1,hi_material);
                            AT(ctx->walls,Wall,ctx->walls.n-1).standalone=1;
                            clone.upper_index=D64_TEXHASH_BLANK;
                            up=0;
                        }
                        side=low?lo:hi;
                        material=low?lo_material:hi_material;
                        if(up)side.upper_index=hi.upper_index;
                    }
                    if(!low)side.lower_index=D64_TEXHASH_BLANK;
                    if(!up)side.upper_index=D64_TEXHASH_BLANK;
                    addwall(i,s,k,b,side,1,material);
                    if(low)clone.lower_index=D64_TEXHASH_BLANK;
                    if(up)clone.upper_index=D64_TEXHASH_BLANK;
                } else {
                    raw_sidedef_t styled;
                    styled=wall_style(i,s,g->p[0].h,bs.floor_h,side,&material);
                    styled.upper_index=D64_TEXHASH_BLANK;
                    addwall(i,s,g->surfaces[0],b,styled,0,material);
                    for(j=0;j<g->np-1;j++){
                        styled=wall_style(i,s,g->p[j+1].h,g->p[j].h,side,&material);
                        styled.upper_index=D64_TEXHASH_BLANK;
                        addwall(i,s,g->walls[j],g->surfaces[j],styled,1,material);
                    }
                    styled=wall_style(i,s,g->mins,g->p[g->np-1].h,side,&material);
                    styled.upper_index=D64_TEXHASH_BLANK;
                    addwall(i,s,g->bottomwall>=0?g->bottomwall:g->surfaces[g->np],g->surfaces[g->np-1],styled,1,material);
                    clone.lower_index=D64_TEXHASH_BLANK;
                }
            }
            /* A physical sidedef may be shared by unrelated lines. Clone it
               before blanking the moved wall, preserving all other fields. */
            k=append(&ctx->side,&clone);
            if(s)AT(ctx->line,raw_linedef_t,i).sidedef2=k;
            else AT(ctx->line,raw_linedef_t,i).sidedef1=k;
        }
    }
}
static void volume_backing_walls(void) {
    int i,flip;
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int f=sideowner(l,0),b=sideowner(l,1);
        if(f<0||b<0||ctx->wallhead[i]>=0)continue;
        for(flip=0;flip<2;flip++){
            int own=flip?b:f,opp=flip?f:b;
            raw_sidedef_t style=AT(ctx->side,raw_sidedef_t,flip?l.sidedef2:l.sidedef1);
            if(!ctx->volumes[own].n||ctx->membership[own]>=0)continue;
            native_band_backing(i,flip,own,opp,style);
        }
    }
}
static int cap_rank(int owner) {
    raw_sector_t s=AT(ctx->sec,raw_sector_t,owner);
    int floor=D64TextureVisible(s.floor_index),ceil=D64TextureVisible(s.ceiling_index);
    if(!floor&&!ceil)return 0;
    if(floor&&ceil)fail("cap sort requires separate face owners");
    return floor?1:2;
}
static int cap_compare(int a,int b) {
    int aa=cap_rank(a),bb=cap_rank(b);
    raw_sector_t x=AT(ctx->sec,raw_sector_t,a),y=AT(ctx->sec,raw_sector_t,b);
    if(aa!=bb)return aa-bb;
    if(aa==1)return (int)x.floor_h-y.floor_h;     /* low->high floors */
    if(aa==2)return (int)y.ceil_h-x.ceil_h;      /* high->low ceilings */
    return 0;
}
/* The physical cells retain the finest effective density on each receptor.
 * The cap grid plan can terminate individual faces earlier. A static donor
 * face with no visible texture has no cap to clip; its density must not
 * force the whole receiver into a finer physical grid. Use the immutable
 * authoring sector, not a sector whose flats have already been blanked by
 * this bake. Preserve both original ENHANCED values for editor recovery.
 * Keep the full requested density on tagged/special donors and donors
 * which are themselves receivers, where native actions or more elaborate
 * surface relationships may make the blank face meaningful. */
static int donor_density(int source,int *requested) {
    const raw_sector_t *s=&ctx->author_secs[source];
    int top=clip_top[source],bottom=clip_bottom[source];
    *requested=maxheight(*requested,maxheight(top,bottom));
    if(!s->tag&&!s->special&&!is_receptor(source)) {
        if(!D64TextureVisible(s->floor_index))top=0;
        if(!D64TextureVisible(s->ceiling_index))bottom=0;
    }
    return maxheight(top,bottom);
}
static void prepare_backing(void) {
    int i,j,reduced=0;
    ctx->backing=checked((size_t)ctx->oldsecs*sizeof(int));
    ctx->density=checked((size_t)ctx->oldsecs*sizeof(int));
    ctx->sorted_backing_floor=checked((size_t)ctx->oldsecs*sizeof(int));
    ctx->sorted_backing_ceiling=checked((size_t)ctx->oldsecs*sizeof(int));
    for(i=0;i<ctx->oldsecs;i++){
        raw_sector_t old=AT(ctx->sec,raw_sector_t,i);
        int requested=0,physical_floor=0,physical_ceiling=0;
        ctx->backing[i]=-1;
        ctx->sorted_backing_floor[i]=ctx->sorted_backing_ceiling[i]=-1;
        if(!is_receptor(i))continue;
        for(j=0;j<ctx->refs[i].n;j++){
            int d=donor_density(ctx->refs[i].ref[j].donor,&requested);
            if(d>ctx->density[i])ctx->density[i]=d;
        }
        for(j=0;j<ctx->volumes[i].n;j++){
            int d=donor_density(ctx->volumes[i].v[j].donor,&requested);
            if(d>ctx->density[i])ctx->density[i]=d;
        }
        if(ctx->density[i]<requested)reduced++;
        ctx->backing[i]=sector(i,old.floor_h,old.ceil_h,old.floor_index,old.ceiling_index);
        /* Native backing normally renders before all donated caps. If a
           false-flat face starts behind the real floor/ceiling, that order
           is wrong for this receptor. Move just the affected native face
           into the sorted cap hierarchy. Leave the other native face,
           walls, physical cells and all normal cases in their old order.
           Restrict this ordering to false-flat receivers without
           volumes or No Flats, and static native sectors. Only correct faces
           within the shared group bounds: intentional out-of-room flats
           retain their previous rendering. Donors may move:
           the priority reflects their starting heights, not a runtime sort. */
        if(ctx->membership[i]>=0&&!ctx->volumes[i].n&&!EnhancedNoFlats(i)
           &&!old.tag&&!old.special){
            Group *g=&ctx->groups[ctx->membership[i]];
            int floor_conflict=0,ceil_conflict=0,nearest_floor=1,nearest_ceiling=1;
            for(j=0;j<g->no;j++){
                int owner=g->order[j];
                raw_sector_t cap=AT(ctx->sec,raw_sector_t,owner);
                if(D64TextureVisible(cap.floor_index)&&cap.floor_h>=old.floor_h)nearest_floor=0;
                if(D64TextureVisible(cap.ceiling_index)&&cap.ceil_h<=old.ceil_h)nearest_ceiling=0;
                if(D64TextureVisible(cap.floor_index)&&cap.floor_h>=g->mins&&cap.floor_h<old.floor_h)
                    floor_conflict=1;
                if(D64TextureVisible(cap.ceiling_index)&&cap.ceil_h<=g->maxs&&cap.ceil_h>old.ceil_h)
                    ceil_conflict=1;
            }
            if(floor_conflict&&D64TextureVisible(old.floor_index)){
                if(nearest_floor)physical_floor=1;
                else ctx->sorted_backing_floor[i]=sector(i,old.floor_h,old.ceil_h,old.floor_index,D64_TEXHASH_BLANK);
                AT(ctx->sec,raw_sector_t,ctx->backing[i]).floor_index=D64_TEXHASH_BLANK;
                AT(ctx->sec,raw_sector_t,ctx->backing[i]).flag &= ~SECTORFLAG_LIQUID;
                ctx->sorted_backing_faces++;
            }
            if(ceil_conflict&&D64TextureVisible(old.ceiling_index)){
                if(nearest_ceiling)physical_ceiling=1;
                else ctx->sorted_backing_ceiling[i]=sector(i,old.floor_h,old.ceil_h,D64_TEXHASH_BLANK,old.ceiling_index);
                AT(ctx->sec,raw_sector_t,ctx->backing[i]).ceiling_index=D64_TEXHASH_BLANK;
                ctx->sorted_backing_faces++;
            }
        }
        /* A closest native face can reuse the physical leaf, already
           inside all render-only caps. Only use an independent sorted cap
           where there is another donated face in front of it. */
        if(!physical_floor){
            AT(ctx->sec,raw_sector_t,i).floor_index=D64_TEXHASH_BLANK;
            AT(ctx->sec,raw_sector_t,i).flag &= ~SECTORFLAG_LIQUID;
        }
        if(!physical_ceiling)AT(ctx->sec,raw_sector_t,i).ceiling_index=D64_TEXHASH_BLANK;
    }
    if(reduced)PrintMsg("ENHANCED: skipped unnecessary blank-face clip grid density on %d receptor sectors\n",reduced);
}
static int seg(int a,int b,int li,int flip) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    Point p=point(a),q=point(b),o=point(flip?l.end:l.start);
    raw_seg_t s;
    double dist=hypot(p.x-o.x,p.y-o.y);
    if(dist>65535.)fail("seg offset exceeds format");
    s.start=a;s.end=b;s.linedef=li;s.flip=flip;
    s.angle=(unsigned short)((int)llround(atan2(q.y-p.y,q.x-p.x)*D64_ANGLE_TURN/6.283185307179586));
    s.dist=(unsigned short)llround(dist);return append(&ctx->seg,&s);
}
static void word(int n) { uint16_t w=n;append(&ctx->leaf,&w); }
static raw_bbox_t bbox(const Poly *p) {
    double x0=p->p[0].x,x1=x0,y0=p->p[0].y,y1=y0;int i;
    for(i=1;i<p->n;i++){
        Point q=p->p[i];if(q.x<x0)x0=q.x;if(q.x>x1)x1=q.x;if(q.y<y0)y0=q.y;if(q.y>y1)y1=q.y;
    }
    if(floor(x0)<-32768||ceil(x1)>32767||floor(y0)<-32768||ceil(y1)>32767)fail("polygon bbox outside node range");
    return (raw_bbox_t){ceil(y1),floor(y0),floor(x0),ceil(x1)};
}
static double area(const Poly *p) {
    double a=0;int i;
    for(i=0;i<p->n;i++){Point u=p->p[i],v=p->p[(i+1)%p->n];a+=u.x*v.y-u.y*v.x;}
    return -a/2;
}
static int same(Point a,Point b) { return fabs(a.x-b.x)<1e-9&&fabs(a.y-b.y)<1e-9; }
static void addpoint(Poly *p,Point q) {
    if(p->n&&same(p->p[p->n-1],q))return;
    if(p->n==MAX_POLY)fail("polygon has too many vertices");
    p->p[p->n++]=q;
}
static void splitpoly(const Poly *p,int axis,int cut,Poly *r,Poly *l) {
    int i;r->n=l->n=0;
    for(i=0;i<p->n;i++){
        Point a=p->p[i],b=p->p[(i+1)%p->n];
        double sa=axis?a.y-cut:a.x-cut,sb=axis?b.y-cut:b.x-cut;
        if(axis){sa=-sa;sb=-sb;}
        if(sa>=0)addpoint(r,a);
        if(sa<=0)addpoint(l,a);
        if(sa*sb<0){
            double t=sa/(sa-sb);Point q={a.x+t*(b.x-a.x),a.y+t*(b.y-a.y)};
            if(axis)q.y=cut;else q.x=cut;
            q.x=round(q.x*D64_FIXED_SCALE)/D64_FIXED_SCALE;q.y=round(q.y*D64_FIXED_SCALE)/D64_FIXED_SCALE;
            addpoint(r,q);addpoint(l,q);
        }
    }
    if(r->n>1&&same(r->p[0],r->p[r->n-1]))r->n--;
    if(l->n>1&&same(l->p[0],l->p[l->n-1]))l->n--;
}
static int matches(Point a,Point b,raw_seg_t s) {
    Point u=point(s.start),v=point(s.end);double dx=v.x-u.x,dy=v.y-u.y,len=hypot(dx,dy),da,db;
    if(len<1e-8)return 0;
    if(fabs((a.x-u.x)*dy-(a.y-u.y)*dx)/len>0.0002||fabs((b.x-u.x)*dy-(b.y-u.y)*dx)/len>0.0002)return 0;
    da=((a.x-u.x)*dx+(a.y-u.y)*dy)/len;db=((b.x-u.x)*dx+(b.y-u.y)*dy)/len;
    return da>=-0.0002&&db<=len+0.0002&&db>da;
}
/* Consider only real static receiver cells with
 * blanked native faces and their independent native backing preserved.
 * No authoring geometry, BSP partition, wall, or animated face changes. */
static int compact_grid_cell(int owner,int donor) {
    const raw_sector_t *src,*baked;
    if(donor||owner<0||owner>=ctx->oldsecs||ctx->backing[owner]<0||!ctx->density[owner])return 0;
    src=&ctx->author_secs[owner];
    baked=&AT(ctx->sec,raw_sector_t,owner);
    return !src->tag&&!src->special&&!(src->flag&~0x0200u)&&
           baked->floor_index==D64_TEXHASH_BLANK&&baked->ceiling_index==D64_TEXHASH_BLANK;
}
static int emit_leaf(const Poly *p,int owner,int old,int donor,int *edge) {
    raw_subsec_t src=ctx->oldss[old],out;int i,j,first=ctx->seg.n;
    int compact=compact_grid_cell(owner,donor);
    if(p->n<3||area(p)<=0)fail("degenerate or counter-clockwise leaf");
    word(p->n);
    for(i=0;i<p->n;i++){
        int a=vertex(p->p[i]),b=vertex(p->p[(i+1)%p->n]),si=D64_NO_INDEX;
        if(edge[i]>=0){
            raw_seg_t s=ctx->oldseg[edge[i]];
            if(!donor) {
                int physical=ctx->physical_alias[s.linedef];
                si=seg(a,b,physical>=0?physical:s.linedef,s.flip);
            }
            else for(j=0;j<ctx->walls.n;j++){
                Wall *w=&AT(ctx->walls,Wall,j);
                if(w->owner==owner&&w->source==s.linedef&&w->side==s.flip){
                    Point u=point(a),v=point(b);
                    si=seg(a,b,w->line,0);
                    if(w->standalone&&ctx->volume_edge[w->source])
                        w->covered_length+=hypot(v.x-u.x,v.y-u.y);
                    break;
                }
            }
        }
        word(a);word(si);
    }
    if(first==ctx->seg.n){
        raw_seg_t s=ctx->oldseg[src.first];
        if(donor || ctx->physical_alias[s.linedef]>=0){
            /* All LEAFS entries in this cell are minisegs (D64_NO_INDEX).
               The off-map, same-sector SEG supplies only ownership.
               Share its singleton SSECTORS range with other cells of
               this owner; never share a drawable or borrowed wall SEG.
               NODES, LEAFS polygons and visit order stay unchanged. */
            if(!ctx->anchor_seg[owner])
                ctx->anchor_seg[owner]=seg(ctx->anchor_v1,ctx->anchor_v2,anchor(owner),0)+1;
            else ctx->reused_anchor_segs++;
            out.first=ctx->anchor_seg[owner]-1;out.num=1;
            return D64_NODE_SUBSECTOR_FLAG|append(&ctx->ss,&out);
        }
        /* Each interior cell uses the same original SEG as an ownership
           reference, not as a wall LEAFS entry. Reuse only within this
           independent ownership-only pool; a genuine wall SEG always
           retains its own copy, including its mutable rendering flags.
           The R_AddLine call sequence and source SEG data stay the same. */
        if(compact){
            int *slot=&ctx->borrowed_grid_seg[src.first];
            if(!*slot)*slot=append(&ctx->seg,&s)+1;
            else ctx->reused_borrowed_grid_segs++;
            out.first=*slot-1;out.num=1;
            return D64_NODE_SUBSECTOR_FLAG|append(&ctx->ss,&out);
        }
        append(&ctx->seg,&s);
    }
    out.first=first;out.num=ctx->seg.n-first;
    return D64_NODE_SUBSECTOR_FLAG|append(&ctx->ss,&out);
}
static int node(int x,int y,int dx,int dy,int r,int l,const Poly *rp,const Poly *lp) {
    raw_node_t n={0};n.x=x;n.y=y;n.dx=dx;n.dy=dy;n.right=r;n.left=l;n.b1=bbox(rp);n.b2=bbox(lp);
    return append(&ctx->node,&n);
}
/* A blank-flat wall donor needs a render leaf only when this cell
   contains an original boundary edge assigned to that donor. */
static int has_wall_edge(const Poly *p,int owner,const int *edge) {
    int i,j;
    for(i=0;i<p->n;i++)if(edge[i]>=0){
        raw_seg_t s=ctx->oldseg[edge[i]];
        for(j=0;j<ctx->walls.n;j++){
            Wall w=AT(ctx->walls,Wall,j);
            if(w.owner==owner&&w.source==s.linedef&&w.side==s.flip)return 1;
        }
    }
    return 0;
}
static void region_edges(const Poly *p,int old,int *edge) {
    int i,j;raw_subsec_t src=ctx->oldss[old];
    for(i=0;i<p->n;i++){
        edge[i]=-1;
        for(j=src.first;j<src.first+src.num;j++)
            if(matches(p->p[i],p->p[(i+1)%p->n],ctx->oldseg[j])){
                edge[i]=j;break;
            }
    }
}

/* Keep the existing initial-height sort across false planes and volume
 * caps, then promote only faces that must be nested inside a finer
 * same-facing cap. With the off-map partitions, the coarse tier is
 * visited outside the fine subtree; independent unsorted tiers can
 * draw a distant cap over a nearer one. Floors and ceilings are
 * considered separately (ascending floor Z, descending ceiling Z).
 * Blank-flat wall owners and standalone bands use the original local
 * polygon, outside the entire cap hierarchy. This avoids wall/cap
 * interleaving across cells and does not require additional wall grids.
 * The original clip directives are never modified. */
static GridPlan make_grid_plan(int o,Group *g) {
    VolumeSet *vols=&ctx->volumes[o];
    GridPlan plan={0};
    int i,j,limit=(g?g->no:0)+2*vols->n,last[3]={0,0,0};
    plan.max_density=is_receptor(o)?ctx->density[o]:0;
    plan.active[0]=1;
    plan.active[plan.max_density]=1;
    if(ctx->sorted_backing_floor[o]>=0)limit++;
    if(ctx->sorted_backing_ceiling[o]>=0)limit++;
    if(!limit)return plan;
    ctx->grid_caps=checked((size_t)limit*sizeof(*ctx->grid_caps));
    plan.caps=ctx->grid_caps;
    if(g)for(i=0;i<g->no;i++){
        int owner=g->order[i];
        plan.caps[plan.n++]=(GridCap){owner,cap_rank(owner),0};
    }
    for(i=0;i<vols->n;i++){
        Volume v=vols->v[i];
        if(D64TextureVisible(AT(ctx->sec,raw_sector_t,v.bottom).ceiling_index))
            plan.caps[plan.n++]=(GridCap){v.bottom,2,0};
        if(D64TextureVisible(AT(ctx->sec,raw_sector_t,v.top).floor_index))
            plan.caps[plan.n++]=(GridCap){v.top,1,0};
    }
    if(ctx->sorted_backing_floor[o]>=0)
        plan.caps[plan.n++]=(GridCap){ctx->sorted_backing_floor[o],1,0};
    if(ctx->sorted_backing_ceiling[o]>=0)
        plan.caps[plan.n++]=(GridCap){ctx->sorted_backing_ceiling[o],2,0};
    /* Stable sort: preserve authored tie order for coincident faces. */
    for(i=1;i<plan.n;i++){
        GridCap cap=plan.caps[i];j=i;
        while(j&&cap_compare(plan.caps[j-1].owner,cap.owner)>0){
            plan.caps[j]=plan.caps[j-1];j--;
        }
        plan.caps[j]=cap;
    }
    for(i=0;i<plan.n;i++){
        GridCap *cap=&plan.caps[i];
        int d=0;
        if(cap->rank){
            int source=ctx->sector_source[cap->owner];
            if(source<0||source>=metadata_sectors)fail("invalid cap density source");
            /* Start native occluding faces ungridded. Promote only as far
               as the preceding same-facing donated cap requires. */
            if(cap->owner!=ctx->sorted_backing_floor[o]&&
               cap->owner!=ctx->sorted_backing_ceiling[o])
                d=cap->rank==1?clip_top[source]:clip_bottom[source];
            if(d<last[cap->rank])d=last[cap->rank];
            last[cap->rank]=d;
        }
        if(d>plan.max_density)fail("cap density exceeds physical tier");
        cap->density=d;
        plan.active[d]=1;
    }
    return plan;
}
static int append_grid_caps(const Poly *p,int old,int *edge,
                            const GridPlan *plan,int density,int root) {
    int i,k;
    /* Experimental: the last two, and only visible, faces at one tier
       can share a render-only leaf. Their heights never permit both
       faces to be visible simultaneously. Keep any wall-bearing cell,
       or multiple/different donor/dynamic layers, on the old path. */
    int paired=0;
    if(plan->n>=2){
        int topi=plan->n-2,boti=plan->n-1;
        GridCap top=plan->caps[topi],bot=plan->caps[boti];
        int source=ctx->sector_source[top.owner];
        raw_sector_t ts=AT(ctx->sec,raw_sector_t,top.owner);
        raw_sector_t bs=AT(ctx->sec,raw_sector_t,bot.owner);
        int only_pair=1;
        for(i=0;i<topi;i++)if(plan->caps[i].rank)only_pair=0;
        if(only_pair&&top.rank==1&&bot.rank==2&&top.density==density&&bot.density==density&&
           density>0&&source>=0&&source<ctx->oldsecs&&source==ctx->sector_source[bot.owner]&&
           ts.floor_h>=bs.ceil_h&&!ctx->author_secs[source].tag&&!ctx->author_secs[source].special&&
           !(ctx->author_secs[source].flag&~0x0200u)&&!is_receptor(source)&&
           !has_wall_edge(p,top.owner,edge)&&!has_wall_edge(p,bot.owner,edge)){
            int owner=ctx->paired_cap_owner[top.owner]-1;
            if(owner<0){
                owner=sector(source,ts.floor_h,bs.ceil_h,ts.floor_index,bs.ceiling_index);
                ctx->paired_cap_owner[top.owner]=owner+1;
                /* Equal/inverted sector heights must not make the
                   off-map ownership anchor behave like an occluder. */
                ctx->paired_cap_sector[owner]=1;
            }
            k=emit_leaf(p,owner,old,1,edge);
            root=node(ctx->split,0,0,256,k,root,p,p);
            ctx->paired_cap_cells++;
            paired=1;
        }
    }
    for(i=plan->n-1-2*paired;i>=0;i--){
        GridCap cap=plan->caps[i];
        if(cap.density!=density)continue;
        if(!cap.rank&&!has_wall_edge(p,cap.owner,edge))continue;
        k=emit_leaf(p,cap.owner,old,1,edge);
        root=node(ctx->split,0,0,256,k,root,p,p);
    }
    return root;
}
static int append_grid_bands(const Poly *p,int old,int *edge,int root) {
    int i,j,k;
    if(ctx->bandhead){
        for(i=0;i<p->n;i++)if(edge[i]>=0){
            raw_seg_t s=ctx->oldseg[edge[i]];
            int w;
            for(w=ctx->bandhead[s.linedef];w>=0;w=ctx->bandnext[w]){
                Wall *b=&AT(ctx->walls,Wall,w);
                if(b->side!=s.flip)continue;
                /* A cell may hold more than one edge of a BSP-split line.
                   Emit a given wall owner only once in this cell. */
                for(j=0;j<i;j++)if(edge[j]>=0&&ctx->oldseg[edge[j]].linedef==s.linedef&&
                    ctx->oldseg[edge[j]].flip==s.flip)break;
                if(j<i)continue;
                k=emit_leaf(p,b->owner,old,1,edge);
                b->covered=1;
                root=node(ctx->split,0,0,256,k,root,p,p);
            }
        }
    }
    return root;
}
/* Subdivide coarse-to-fine on the same aligned power-of-two grid.
 * Only the finest tier emits genuine gameplay cells. Coarser render
 * leaves wrap the completed finer subtree; nothing changes the physical
 * lookup branch or adds to BLOCKMAP. When all densities are equal this
 * is exactly the original shared-grid traversal. */
static int grid(const Poly *p,int old,int o,Group *g,const GridPlan *plan,int density) {
    raw_bbox_t b=bbox(p);int axis,k,edge[MAX_POLY],root;
    int spacing=density?(256>>density):0;
    if(cur_comms->cancelled)fail("build cancelled");
    if(spacing&&!g&&!ctx->volumes[o].n){
        raw_subsec_t src=ctx->oldss[old];int i,j,visible=0;
        for(i=0;i<p->n&&!visible;i++)for(j=src.first;j<src.first+src.num;j++){
            raw_seg_t seg=ctx->oldseg[j];int w;
            for(w=ctx->bandhead[seg.linedef];w>=0;w=ctx->bandnext[w])
                if(AT(ctx->walls,Wall,w).side==seg.flip&&matches(p->p[i],p->p[(i+1)%p->n],seg)){
                    visible=1;break;
                }
            if(visible)break;
        }
        if(!visible)spacing=0;
    }
    if(spacing)for(k=0;k<2;k++){
        int lo,hi,cut,r,l;Poly rp,lp;
        axis=(b.maxy-b.miny>b.maxx-b.minx)?1:0;axis^=k;
        lo=axis?b.miny:b.minx;hi=axis?b.maxy:b.maxx;
        cut=(int)floor(((lo+hi)/2.)/spacing)*spacing;
        if(cut<=lo)cut=(int)floor(lo/(double)spacing)*spacing+spacing;
        if(cut>=hi)continue;
        splitpoly(p,axis,cut,&rp,&lp);
        if(rp.n<3||lp.n<3||area(&rp)<=1e-10||area(&lp)<=1e-10)continue;
        r=grid(&rp,old,o,g,plan,density);
        l=grid(&lp,old,o,g,plan,density);
        return axis?node(0,cut,256,0,r,l,&rp,&lp):node(cut,0,0,256,r,l,&rp,&lp);
    }
    if(density==plan->max_density){
        region_edges(p,old,edge);
        root=emit_leaf(p,o,old,0,edge);
        root=append_grid_caps(p,old,edge,plan,density,root);
        return density==0?append_grid_bands(p,old,edge,root):root;
    }
    for(k=density+1;k<=plan->max_density&&!plan->active[k];k++);
    if(k>plan->max_density)fail("missing physical grid tier");
    root=grid(p,old,o,g,plan,k);
    region_edges(p,old,edge);
    root=append_grid_caps(p,old,edge,plan,density,root);
    return density==0?append_grid_bands(p,old,edge,root):root;
}
static int region(const Poly *p,int old,int o,Group *g) {
    GridPlan plan=make_grid_plan(o,g);
    int root,edge[MAX_POLY],d,k;
    for(d=0;d<plan.max_density&&!plan.active[d];d++);
    root=grid(p,old,o,g,&plan,d);
    free(ctx->grid_caps);ctx->grid_caps=NULL;
    region_edges(p,old,edge);
    if(ctx->backing[o]>=0){
        k=emit_leaf(p,ctx->backing[o],old,1,edge);
        root=node(ctx->split,0,0,256,k,root,p,p);
    }
    if(g&&ctx->localowner[o]>=0&&has_wall_edge(p,ctx->localowner[o],edge)){
        k=emit_leaf(p,ctx->localowner[o],old,1,edge);
        root=node(ctx->split,0,0,256,k,root,p,p);
    }
    return root;
}
static int readword(int pos) {
    const unsigned char *p=ctx->oldleaf+pos;
    if(pos<0||pos+2>ctx->oldleafbytes)fail("invalid LEAFS record");
    return p[0]|p[1]<<8;
}
static int tree(int idx,int depth) {
    if(depth>128)fail("source tree too deep for experimental pass");
    if(idx&D64_NODE_SUBSECTOR_FLAG){
        int old=idx&D64_NODE_INDEX_MASK,o,i,pos,n;
        raw_subsec_t s,t;Poly p;
        if(old>=ctx->oldsubs)fail("invalid source subsector");
        s=ctx->oldss[old];
        if(!s.num||s.first+s.num>ctx->oldsegs)fail("invalid source seg range");
        o=segowner(ctx->oldseg[s.first]);if(o<0||o>=ctx->oldsecs)fail("invalid owner");
        ctx->visited[o]=1;
        pos=ctx->leafpos[old];n=readword(pos);pos+=2;
        if(ctx->membership[o]<0){
            int band=ctx->volumes[o].n!=0;
            if(ctx->bandhead){
                for(i=s.first;i<s.first+s.num&&!band;i++){
                    raw_seg_t seg=ctx->oldseg[i];int w;
                    if(seg.linedef>=ctx->oldlines)fail("invalid source seg linedef");
                    for(w=ctx->bandhead[seg.linedef];w>=0;w=ctx->bandnext[w])
                        if(AT(ctx->walls,Wall,w).side==seg.flip){band=1;break;}
                }
            }
            if(band){
                if(n<3||n>MAX_POLY)fail("invalid standalone wall polygon");
                p.n=0;
                for(i=0;i<n;i++)addpoint(&p,point(readword(pos+4*i)));
                if(p.n>1&&same(p.p[0],p.p[p.n-1]))p.n--;
                if(p.n<3||area(&p)<=0)fail("invalid standalone wall polygon winding");
                for(i=s.first;i<s.first+s.num;i++)if(segowner(ctx->oldseg[i])!=o)
                    fail("mixed standalone wall sector ownership");
                return region(&p,old,o,NULL);
            }
            t.first=ctx->seg.n;t.num=s.num;
            for(i=0;i<s.num;i++)append(&ctx->seg,&ctx->oldseg[s.first+i]);
            word(n);
            for(i=0;i<n;i++){
                int vi=readword(pos+4*i),si=readword(pos+4*i+2);word(vi);
                if(si==D64_NO_INDEX)word(D64_NO_INDEX);
                else {if(si<s.first||si>=s.first+s.num)fail("leaf seg not in source subsector");word(t.first+si-s.first);}
            }
            return D64_NODE_SUBSECTOR_FLAG|append(&ctx->ss,&t);
        }
        if(n<3||n>MAX_POLY)fail("invalid target polygon");
        p.n=0;
        for(i=0;i<n;i++)addpoint(&p,point(readword(pos+4*i)));
        if(p.n>1&&same(p.p[0],p.p[p.n-1]))p.n--;
        if(p.n<3||area(&p)<=0)fail("invalid source polygon winding");
        for(i=s.first;i<s.first+s.num;i++)if(segowner(ctx->oldseg[i])!=o)fail("mixed physical sector ownership; check map geometry");
        return region(&p,old,o,&ctx->groups[ctx->membership[o]]);
    } else {
        raw_node_t n;
        if(idx>=ctx->oldnodes)fail("invalid source node");
        n=ctx->oldnode[idx];
        if((!(n.right&D64_NODE_SUBSECTOR_FLAG)&&n.right>=idx)||(!(n.left&D64_NODE_SUBSECTOR_FLAG)&&n.left>=idx))fail("invalid source node order");
        n.right=tree(n.right,depth+1);n.left=tree(n.left,depth+1);
        return append(&ctx->node,&n);
    }
}
/* Doom 64 initializes line_t.fineangle while loading SEGS, and only
 * when the seg starts at the linedef's first vertex. Wall aliases and
 * clipped grid edges can remove that initializer from a physical line,
 * even though the line is still in the original BLOCKMAP. A horizontal
 * default angle then makes sliding along vertical/diagonal walls fail.
 *
 * Preserve the last original initializer if the baked SEGS no longer
 * establish the same angle. These records are deliberately appended
 * AFTER all subsector ranges and LEAFS references have been finalized:
 * the native loader reads every SEG, but no BSP leaf draws these
 * records. Do not give them new geometry or BLOCKMAP entries.
 */
static void preserve_slide_angles(void) {
    int i;
    ctx->slide_angles=checked((size_t)ctx->oldlines*sizeof(int));
    for(i=0;i<ctx->seg.n;i++){
        raw_seg_t s=AT(ctx->seg,raw_seg_t,i);
        if(s.linedef<ctx->oldlines &&
           s.start==AT(ctx->line,raw_linedef_t,s.linedef).start)
            ctx->slide_angles[s.linedef]=(int)s.angle+1;
    }
    /* The loader uses the last matching SEG; visit the native source
       in reverse so exactly that initializer is preserved. */
    for(i=ctx->oldsegs-1;i>=0;i--){
        raw_seg_t s=ctx->oldseg[i];
        if(s.linedef>=ctx->oldlines ||
           s.start!=AT(ctx->line,raw_linedef_t,s.linedef).start ||
           ctx->slide_angles[s.linedef]<0)continue;
        if(ctx->slide_angles[s.linedef]!=(int)s.angle+1)
            append(&ctx->seg,&s);
        ctx->slide_angles[s.linedef]=-1;
    }
    free(ctx->slide_angles);ctx->slide_angles=NULL;
}
/* BAKED 2 is an editor-only, little-endian recovery envelope.
 * Original lump bytes are captured before the normal builder can prune,
 * merge or repartition anything. The gameplay data is still the baked WAD.
 */
static uint32_t rec_read(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void rec_write(unsigned char *p,uint32_t n) {
    p[0]=n&255;p[1]=(n>>8)&255;p[2]=(n>>16)&255;p[3]=(n>>24)&255;
}
static uint32_t rec_crc(const void *data,size_t size) {
    const unsigned char *p=data;
    uint32_t c=UINT32_MAX;
    size_t i; int j;
    for(i=0;i<size;i++){
        c^=p[i];
        for(j=0;j<8;j++)c=(c>>1)^((0u-(c&1u))&0xedb88320u);
    }
    return c^UINT32_MAX;
}
void FalseSurfaceClearRecovery(void) {
    int i;
    for(i=0;i<REC_COUNT;i++){free(original[i].data);original[i].data=NULL;original[i].len=ABSENT;}
    recovery_captured=0;
    free(clip_top);clip_top=NULL;
    free(clip_bottom);clip_bottom=NULL;
    free(blind_sector);blind_sector=NULL;
    free(noflats_sector);noflats_sector=NULL;
    free(line_options);line_options=NULL;
    free(donor_only_sector);donor_only_sector=NULL;
    metadata_sectors=metadata_lines=0;
}
static glbsp_ret_e rec_error(const char *why) {
    SetErrorMsg("ENHANCED recovery (%s): %s",GetLevelName(),why);
    return GLBSP_E_BadArgs;
}
/* A different spelling, symlink or hard link can still name the input. */
static int recovery_same_file(void) {
    if(cur_info->same_filenames)return 1;
#ifdef _WIN32
    {
        BY_HANDLE_FILE_INFORMATION a,b;
        DWORD sharing=FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE;
        HANDLE x=CreateFileA(cur_info->input_file,FILE_READ_ATTRIBUTES,sharing,
                            NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
        HANDLE y=CreateFileA(cur_info->output_file,FILE_READ_ATTRIBUTES,sharing,
                            NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
        int same=x!=INVALID_HANDLE_VALUE&&y!=INVALID_HANDLE_VALUE&&
            GetFileInformationByHandle(x,&a)&&GetFileInformationByHandle(y,&b)&&
            a.dwVolumeSerialNumber==b.dwVolumeSerialNumber&&
            a.nFileIndexHigh==b.nFileIndexHigh&&a.nFileIndexLow==b.nFileIndexLow;
        if(x!=INVALID_HANDLE_VALUE)CloseHandle(x);
        if(y!=INVALID_HANDLE_VALUE)CloseHandle(y);
        return same;
    }
#else
    {
        struct stat a,b;
        return !stat(cur_info->input_file,&a)&&!stat(cur_info->output_file,&b)&&
            a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
    }
#endif
}
static glbsp_ret_e capture_recovery(void) {
    int i;
    FalseSurfaceClearRecovery();
    for(i=0;i<REC_COUNT;i++){
        lump_t *l=FindLevelLump(recovery_names[i]);
        if(!l)continue;
        if(l->length<0||(l->length&&!l->data))return rec_error("invalid source lump");
        original[i].len=l->length;
        if(l->length){
            original[i].data=malloc(l->length);
            if(!original[i].data)return rec_error("out of memory capturing original map");
            memcpy(original[i].data,l->data,l->length);
        }
    }
    recovery_captured=1;
    return GLBSP_E_OK;
}
/* A closed all-self-referencing authoring outline otherwise gives the
 * ordinary BSP degenerate, one-vertex leaves facing the void. Preserve
 * its full original back sidedefs in BAKED 2; the actual off-map control
 * room needs only an inward-facing solid perimeter. Normalize ONLY
 * isolated simple cycles whose owner is a referenced donor, not a
 * receptor. Wall donation still reads original[] (front/back unchanged).
 * This runs once after capture, before the normal BSP trials. */
static glbsp_ret_e normalize_control_outlines(lump_t *meta) {
    lump_t *ll=FindLevelLump("LINEDEFS"), *sl=FindLevelLump("SIDEDEFS");
    lump_t *vl=FindLevelLump("VERTEXES"), *sc=FindLevelLump("SECTORS");
    raw_linedef_t *lines;
    const raw_sidedef_t *sides;
    const raw_vertex_t *verts;
    int nl,ns,nv,nsec,i,j,changed=0;
    int *mark=NULL,*head=NULL,*count=NULL,*degree=NULL,*a=NULL,*b=NULL;
    char *copy=NULL,*line,*next;
    glbsp_ret_e result=GLBSP_E_OK;
    if(!ll||!sl||!vl||!sc||ll->length<0||sl->length<0||vl->length<0||sc->length<0||
        ll->length%sizeof(raw_linedef_t)||sl->length%sizeof(raw_sidedef_t)||
        vl->length%sizeof(raw_vertex_t)||sc->length%sizeof(raw_sector_t)||
        meta->length<=0||!meta->data)return GLBSP_E_OK;
    nl=ll->length/sizeof(raw_linedef_t);ns=sl->length/sizeof(raw_sidedef_t);
    nv=vl->length/sizeof(raw_vertex_t);nsec=sc->length/sizeof(raw_sector_t);
    if(nl>65535||ns>65535||nv>65535||nsec>D64_SIGNED_RECORD_LIMIT)return GLBSP_E_OK;
    lines=(raw_linedef_t*)ll->data;sides=(const raw_sidedef_t*)sl->data;verts=(const raw_vertex_t*)vl->data;
    mark=calloc(nsec+1,sizeof(int));head=calloc(nsec+1,sizeof(int));
    count=calloc(nsec+1,sizeof(int));degree=calloc(nv+1,sizeof(int));
    a=calloc(nv+1,sizeof(int));b=calloc(nv+1,sizeof(int));
    copy=malloc((size_t)meta->length+1);
    if(!mark||!head||!count||!degree||!a||!b||!copy){
        result=rec_error("out of memory checking donor outlines");goto done;
    }
    memcpy(copy,meta->data,meta->length);copy[meta->length]=0;
    /* Metadata is fully validated later by parse_fs2. Here use bounded
       token scans and checked indices only to identify candidate sectors. */
    for(line=copy;line;line=next){
        char command[16],receiver[32],donor[32],*end,*comment;
        long r,d;
        next=strchr(line,'\n');if(next)*next++=0;
        comment=strchr(line,'#');if(comment)*comment=0;
        if(sscanf(line,"%15s %31s %31s",command,receiver,donor)!=3)continue;
        errno=0;r=strtol(receiver,&end,10);if(errno||*end||r<0)continue;
        errno=0;d=strtol(donor,&end,10);if(errno||*end||d<0)continue;
        if((!strcmp(command,"volume")||!strcmp(command,"surface"))&&r<nsec&&d<nsec){
            mark[r]|=2;mark[d]|=1;
        }else if(!strcmp(command,"wall")&&r<nl&&d<nl){
            for(j=0;j<2;j++){
                int si=j?lines[r].sidedef2:lines[r].sidedef1;
                if(si<ns&&sides[si].sector<nsec)mark[sides[si].sector]|=2;
                si=j?lines[d].sidedef2:lines[d].sidedef1;
                if(si<ns&&sides[si].sector<nsec)mark[sides[si].sector]|=1;
            }
        }
    }
    /* Reuse the authoring donor/receptor classification for the
       BLOCKMAP bounds pass, before outline normalization adds other bits. */
    if(!cur_info->no_block_rem){
        donor_only_sector=calloc(nsec?nsec:1,1);
        if(!donor_only_sector){result=rec_error("out of memory marking donors");goto done;}
        for(i=0;i<nsec;i++)donor_only_sector[i]=(mark[i]==1);
    }
    for(i=0;i<nl;i++){
        raw_linedef_t l=lines[i];
        int f=l.sidedef1<ns?sides[l.sidedef1].sector:-1;
        int back=l.sidedef2<ns?sides[l.sidedef2].sector:-1;
        if(f>=nsec||back>=nsec||l.start>=nv||l.end>=nv)goto done;
        if(EnhancedNoBsp(i))continue;
        if(f>=0&&f==back&&(l.flags&LINEFLAG_TWO_SIDED)&&l.start!=l.end){
            count[f]++;head[f]=i;
        }else{
            if(f>=0)mark[f]|=4;
            if(back>=0)mark[back]|=4;
        }
        for(j=0;j<2;j++){
            int v=j?l.end:l.start;
            if(degree[v]==0)a[v]=i;
            else if(degree[v]==1)b[v]=i;
            degree[v]++;
        }
    }
    for(i=0;i<nsec;i++)if(mark[i]==1&&count[i]>=3){
        int start=lines[head[i]].start,v=start,prev=-1,k,step,valid=1;
        double area=0;
        for(step=0;step<count[i];step++){
            int nextv;
            raw_linedef_t l;
            if(degree[v]!=2){valid=0;break;}
            k=a[v]==prev?b[v]:a[v];l=lines[k];
            if(l.sidedef1>=ns||l.sidedef2>=ns||sides[l.sidedef1].sector!=i||
               sides[l.sidedef2].sector!=i){valid=0;break;}
            nextv=l.start==v?l.end:l.start;
            area+=(double)verts[v].x*verts[nextv].y-(double)verts[nextv].x*verts[v].y;
            prev=k;v=nextv;
            if(v==start&&step+1!=count[i]){valid=0;break;}
        }
        if(!valid||v!=start||area==0)continue;
        v=start;prev=-1;
        for(step=0;step<count[i];step++){
            raw_linedef_t *l;
            int nextv,forward;
            k=a[v]==prev?b[v]:a[v];l=&lines[k];
            forward=l->start==v;nextv=forward?l->end:l->start;
            if(forward!=(area<0)){
                uint16_t swap=l->start;l->start=l->end;l->end=swap;
                l->sidedef1=l->sidedef2;
            }
            l->sidedef2=D64_NO_INDEX;
            l->flags=(l->flags&~LINEFLAG_TWO_SIDED)|LINEFLAG_IMPASSABLE;
            prev=k;v=nextv;
        }
        changed++;
    }
    if(changed)PrintMsg("ENHANCED: normalized %d isolated Surface Sector outlines for physical BSP\n",changed);
done:
    free(mark);free(head);free(count);free(degree);free(a);free(b);free(copy);
    return result;
}

/* Non-geometry directives are read before GetLinedefs/GetSectors so the
 * legacy algorithms can honor them without altering native flag words or
 * specials. Hex UTF-8 labels are opaque to the node builder. */
static int option_index(const char *word,int limit) {
    char *end;long n;
    errno=0;n=strtol(word,&end,10);
    return errno||end==word||*end||n<0||n>=limit?-1:(int)n;
}
static glbsp_ret_e read_metadata_options(lump_t *meta) {
    lump_t *sl=FindLevelLump("SECTORS"),*ll=FindLevelLump("LINEDEFS"),*tl=FindLevelLump("THINGS");
    char *copy=NULL,*line,*next;
    unsigned char *seen_sec=NULL,*seen_line=NULL,*seen_thing=NULL;
    int things=tl?tl->length/(int)sizeof(raw_thing_t):0,ns,nl,i;
    const char *error="invalid metadata directive";
    if(!sl||!ll||sl->length<0||ll->length<0||
       sl->length%sizeof(raw_sector_t)||ll->length%sizeof(raw_linedef_t)||
       meta->length<=0||!meta->data)return rec_error(error);
    ns=sl->length/sizeof(raw_sector_t);nl=ll->length/sizeof(raw_linedef_t);
    if(ns>D64_SIGNED_RECORD_LIMIT||nl>D64_UNSIGNED_RECORD_LIMIT)return rec_error("source geometry exceeds index limits");
    for(i=0;i<meta->length;i++)if(!((const unsigned char *)meta->data)[i]||((const unsigned char *)meta->data)[i]>=128)
        return rec_error("metadata must be ASCII");
    clip_top=malloc(ns?ns:1);clip_bottom=malloc(ns?ns:1);blind_sector=calloc(ns?ns:1,1);noflats_sector=calloc(ns?ns:1,1);line_options=calloc(nl?nl:1,1);
    seen_sec=calloc(ns?ns:1,1);seen_line=calloc(nl?nl:1,1);seen_thing=calloc(things?things:1,1);
    copy=malloc((size_t)meta->length+1);
    if(!clip_top||!clip_bottom||!blind_sector||!noflats_sector||!line_options||!seen_sec||!seen_line||!seen_thing||!copy){
        error="out of memory reading metadata";goto done;
    }
    memset(clip_top,LEGACY_DENSITY,ns);
    memset(clip_bottom,LEGACY_DENSITY,ns);
    metadata_sectors=ns;metadata_lines=nl;
    memcpy(copy,meta->data,meta->length);copy[meta->length]=0;
    for(line=copy;line;line=next){
        char *w[5],*p,*comment;int n=0,a,b;
        next=strchr(line,'\n');if(next)*next++=0;
        comment=strchr(line,'#');if(comment)*comment=0;
        n=tokenize(line,w,5);if(n<0)goto done;
        if(!n)continue;
        if(!strcmp(w[0],"clip")){
            int bottom;
            if((n!=3&&n!=4)||(a=option_index(w[1],ns))<0||(b=option_index(w[2],8))<0||(seen_sec[a]&1))goto done;
            bottom=n==4?option_index(w[3],8):b;
            if(bottom<0)goto done;
            seen_sec[a]|=1;clip_top[a]=b;clip_bottom[a]=bottom;
        }else if(!strcmp(w[0],"blind")){
            if(n!=2||(a=option_index(w[1],ns))<0||blind_sector[a])goto done;
            blind_sector[a]=1;
        }else if(!strcmp(w[0],"noflats")){
            if(n!=2||(a=option_index(w[1],ns))<0||noflats_sector[a])goto done;
            noflats_sector[a]=1;
        }else if(!strcmp(w[0],"noblockmap")||!strcmp(w[0],"mergesides")||!strcmp(w[0],"nobsp")){
            int bit=!strcmp(w[0],"noblockmap")?ENH_NO_BLOCKMAP:
                !strcmp(w[0],"mergesides")?ENH_MERGE_SIDES:ENH_NO_BSP;
            if(n!=2||(a=option_index(w[1],nl))<0||(line_options[a]&bit))goto done;
            line_options[a]|=bit;
        }else if(!strcmp(w[0],"label")){
            unsigned char *seen;int bound;size_t len;
            if(n!=4)goto done;
            if(!strcmp(w[1],"sector")){seen=seen_sec;bound=ns;}
            else if(!strcmp(w[1],"line")){seen=seen_line;bound=nl;}
            else if(!strcmp(w[1],"thing")){seen=seen_thing;bound=things;}
            else goto done;
            if((a=option_index(w[2],bound))<0||(seen[a]&2))goto done;
            len=strlen(w[3]);if(!len||(len&1))goto done;
            for(p=w[3];*p;p++)if(!isxdigit((unsigned char)*p))goto done;
            seen[a]|=2;
        }
    }
    error=NULL;
done:
    free(copy);free(seen_sec);free(seen_line);free(seen_thing);
    return error?rec_error(error):GLBSP_E_OK;
}

/* Verify the complete envelope AND current baked geometry before restoring.
 * Refuse stale compiled geometry rather than silently discarding edits. */
static glbsp_ret_e restore_recovery(lump_t *meta) {
    const unsigned char *p=meta->data,*body,*author,*snap[REC_COUNT];
    uint32_t total,author_len,anchors,counts[4],lens[REC_COUNT],final_lens[CHECK_COUNT];
    size_t pos; int i;
    if(meta->length<REC_FIXED)return rec_error("truncated BAKED 2 header");
    total=meta->length;
    if(rec_read(p+8)!=rec_crc(p+12,total-12))return rec_error("recovery checksum mismatch");
    body=p+12;author_len=rec_read(body);anchors=rec_read(body+4);
    if(!author_len||anchors>D64_SIGNED_INDEX_CAPACITY)return rec_error("invalid recovery counts");
    for(i=0;i<4;i++)counts[i]=rec_read(body+8+4*i);
    pos=36;
    for(i=0;i<CHECK_COUNT;i++,pos+=8){
        lump_t *l=FindLevelLump(recovery_names[i]);
        uint32_t len=rec_read(p+pos),crc=rec_read(p+pos+4);
        final_lens[i]=len;
        if((!l&&len!=ABSENT)||(l&&(len!=(uint32_t)l->length||
                (l->length&&!l->data)||crc!=rec_crc(l->data,l->length)))){
            SetErrorMsg("ENHANCED recovery (%s): baked %s was modified; refusing to discard edits",
                        GetLevelName(),recovery_names[i]);
            return GLBSP_E_BadArgs;
        }
    }
    for(i=0;i<REC_COUNT;i++,pos+=4)lens[i]=rec_read(p+pos);
    if(pos!=REC_FIXED||author_len>total-pos)return rec_error("invalid authoring payload length");
    author=p+pos;pos+=author_len;
    if(memchr(author,0,author_len))return rec_error("invalid authoring text");
    for(i=0;i<REC_COUNT;i++){
        snap[i]=NULL;
        if(lens[i]==ABSENT)continue;
        if(lens[i]>total-pos)return rec_error("truncated original lump");
        snap[i]=p+pos;pos+=lens[i];
    }
    if((size_t)anchors*8!=total-pos)return rec_error("invalid anchor manifest length");
    {
        const uint32_t sizes[4]={8,16,12,24};
        for(i=0;i<4;i++)
            if(final_lens[i]==ABSENT||final_lens[i]%sizes[i]||
                counts[i]>final_lens[i]/sizes[i])
                return rec_error("invalid pre-overlay geometry counts");
    }
    for(i=0;i<(int)anchors;i++){
        uint32_t line=rec_read(p+pos+8*i),owner=rec_read(p+pos+8*i+4);
        if(line<counts[1]||line>=final_lens[1]/16||owner>=final_lens[3]/24)
            return rec_error("invalid anchor index");
    }
    /* All validation is done. Metadata bytes stay alive until the last copy. */
    for(i=0;i<REC_COUNT;i++){
        if(lens[i]==ABSENT)RemoveLevelLump(recovery_names[i]);
        else AppendLevelLump(CreateLevelLump(recovery_names[i]),snap[i],lens[i]);
    }
    {
        unsigned char *copy=malloc(author_len);
        if(!copy)return rec_error("out of memory restoring authoring metadata");
        memcpy(copy,author,author_len);
        AppendLevelLump(CreateLevelLump("ENHANCED"),copy,author_len);
        free(copy);
    }
    PrintMsg("ENHANCED: restored original authoring geometry for %s\n",GetLevelName());
    return GLBSP_E_OK;
}
static void write_recovery(lump_t *meta,const uint32_t counts[4]) {
    int i,n=0; size_t size=REC_FIXED,pos; unsigned char *p;
    if(!recovery_captured)fail("missing original source snapshot");
    for(i=0;i<ctx->sec.n;i++)if(ctx->anchor[i]>=0)n++;
    size+=(size_t)meta->length+(size_t)n*8;
    if(size>INT_MAX-4)fail("recovery metadata too large");
    for(i=0;i<REC_COUNT;i++)if(original[i].len!=ABSENT){
        if(original[i].len>(size_t)(INT_MAX-4)-size)fail("recovery metadata too large");
        size+=original[i].len;
    }
    if(size>INT_MAX-4)fail("recovery metadata too large");
    p=checked(size);
    memcpy(p,REC_PREFIX,8);
    rec_write(p+12,meta->length);rec_write(p+16,n);
    for(i=0;i<4;i++)rec_write(p+20+4*i,counts[i]);
    pos=36;
    for(i=0;i<CHECK_COUNT;i++,pos+=8){
        lump_t *l=FindLevelLump(recovery_names[i]);
        rec_write(p+pos,l?(uint32_t)l->length:ABSENT);
        rec_write(p+pos+4,l?rec_crc(l->data,l->length):0);
    }
    for(i=0;i<REC_COUNT;i++,pos+=4)rec_write(p+pos,original[i].len);
    memcpy(p+pos,meta->data,meta->length);pos+=meta->length;
    for(i=0;i<REC_COUNT;i++)if(original[i].len!=ABSENT&&original[i].len){
        memcpy(p+pos,original[i].data,original[i].len);pos+=original[i].len;
    }
    for(i=0;i<ctx->sec.n;i++)if(ctx->anchor[i]>=0){
        rec_write(p+pos,ctx->anchor[i]);rec_write(p+pos+4,i);pos+=8;
    }
    rec_write(p+8,rec_crc(p+12,size-12));
    AppendLevelLump(CreateLevelLump("ENHANCED"),p,size);
    free(p);
}

/* Only suppress the physical floor/ceiling polygons. Native leaf ownership,
 * vertex count and wall SEG references remain valid. Do this after every
 * geometry pass, so the surface baker still has real polygons to work with.
 * A donor's independent rendered caps must not inherit its local No Flats. */
static void suppress_flats(void) {
    int i,j,ns,nseg,nline,nside,nsec,bytes,pos=0,count=0,any=0;
    const raw_subsec_t *ss;
    const raw_seg_t *segs;
    const raw_linedef_t *lines;
    const raw_sidedef_t *sides;
    unsigned char *leaf,*hide;
    for(i=0;i<ctx->oldsecs;i++)if(EnhancedNoFlats(i)){any=1;break;}
    if(!any)return;
    ss=input("SSECTORS",sizeof(*ss),&ns);
    segs=input("SEGS",sizeof(*segs),&nseg);
    lines=input("LINEDEFS",sizeof(*lines),&nline);
    sides=input("SIDEDEFS",sizeof(*sides),&nside);
    input("SECTORS",sizeof(raw_sector_t),&nsec);
    leaf=(unsigned char *)input("LEAFS",1,&bytes);
    hide=checked((size_t)nsec);
    for(i=0;i<ctx->oldsecs;i++)if(EnhancedNoFlats(i)){
        hide[i]=1;
        if(ctx->backing&&ctx->backing[i]>=0)hide[ctx->backing[i]]=1;
    }
    for(i=0;i<ns;i++){
        int n,si,owner;
        raw_seg_t s;
        raw_linedef_t l;
        if(pos>bytes-2||!ss[i].num||ss[i].first+ss[i].num>nseg){
            free(hide);fail("invalid No Flats subsector");
        }
        n=leaf[pos]|leaf[pos+1]<<8;pos+=2;
        if(n>(bytes-pos)/4){free(hide);fail("invalid No Flats leaf");}
        s=segs[ss[i].first];
        if(s.linedef>=nline||s.flip>1){free(hide);fail("invalid No Flats seg");}
        l=lines[s.linedef];si=s.flip?l.sidedef2:l.sidedef1;
        if(si>=nside||sides[si].sector>=nsec){free(hide);fail("invalid No Flats owner");}
        owner=sides[si].sector;
        if(hide[owner]&&n>0){
            for(j=1;j<n;j++){
                leaf[pos+4*j]=leaf[pos];leaf[pos+4*j+1]=leaf[pos+1];
            }
            count++;
        }
        pos+=4*n;
    }
    free(hide);
    if(pos!=bytes)fail("No Flats leaf count mismatch");
    PrintMsg("ENHANCED: suppressed flats in %d subsectors\n",count);
}
/* Post-bake consolidation. During tree construction these owners MUST be
 * distinct: wall matching and the painter's ordering use their identities.
 * Once the BSP is complete, keep every line, seg, leaf, and node, and only
 * remap static generated sector references. Visible cap polygons remain
 * independent; only their fully identical sector records may coalesce. */
typedef struct {
    raw_sector_t sector;
    int source, role, index;
} CompactSector;
static int compact_sector_cmp(const void *a,const void *b) {
    const CompactSector *x=a,*y=b;
    int d=x->source-y->source;
    if(!d)d=x->role-y->role;
    if(!d)d=memcmp(&x->sector,&y->sector,sizeof(x->sector));
    return d?d:x->index-y->index;
}
static int same_compact_sector(const CompactSector *x,const CompactSector *y) {
    return x->source==y->source && x->role==y->role &&
        !memcmp(&x->sector,&y->sector,sizeof(x->sector));
}
static void compact_join(int *parent,int a,int b) {
    a=UtilComponentRoot(parent,a);b=UtilComponentRoot(parent,b);
    if(a!=b){if(a<b)parent[b]=a;else parent[a]=b;}
}
/* Discard only duplicate inert ownership anchors after their sectors and
 * blank sides have been consolidated. The polygons, wall SEG contents,
 * BSP ordering and original LINEDEFS prefix must stay intact. */
static void compact_cap_anchors(int *linemap,int *segmap,int *lineidx,int *segidx) {
    int i,j,oldlines=ctx->line.n,oldsegs=ctx->seg.n,nlines=0,nsegs=0,pos=0;
    for(i=0;i<oldlines;i++)if(linemap[i]!=i){
        raw_linedef_t a=AT(ctx->line,raw_linedef_t,i);
        raw_linedef_t b=AT(ctx->line,raw_linedef_t,linemap[i]);
        if(i<ctx->oldlines||linemap[i]<ctx->oldlines||
           a.start!=ctx->anchor_v1||a.end!=ctx->anchor_v2||
           memcmp(&a,&b,sizeof(a)))
            fail("invalid duplicate cap anchor line");
    }
    for(i=0;i<oldsegs;i++){
        raw_seg_t a=AT(ctx->seg,raw_seg_t,i);
        if(a.linedef>=oldlines)fail("invalid cap anchor SEG line");
        if(segmap[i]!=i){
            raw_seg_t b=AT(ctx->seg,raw_seg_t,segmap[i]);
            if(linemap[a.linedef]!=b.linedef||
               a.start!=ctx->anchor_v1||a.end!=ctx->anchor_v2)
                fail("invalid duplicate cap anchor SEG");
            a.linedef=b.linedef;
            if(memcmp(&a,&b,sizeof(a)))fail("different cap anchor SEG");
        }else if(linemap[a.linedef]!=a.linedef)
            fail("removed cap anchor line has a non-anchor SEG");
    }
    for(i=0;i<oldlines;i++)if(linemap[i]==i)lineidx[i]=nlines++;
    for(i=0;i<oldlines;i++)if(linemap[i]!=i)lineidx[i]=lineidx[linemap[i]];
    for(i=0;i<oldsegs;i++)if(segmap[i]==i)segidx[i]=nsegs++;
    for(i=0;i<oldsegs;i++)if(segmap[i]!=i)segidx[i]=segidx[segmap[i]];
    for(i=0;i<ctx->ss.n;i++){
        raw_subsec_t *ss=&AT(ctx->ss,raw_subsec_t,i);
        int first=ss->first;
        if(!ss->num||first+ss->num>oldsegs)fail("invalid cap subsector");
        for(j=0;j<ss->num;j++){
            if((segmap[first+j]!=first+j&&ss->num!=1)||
               segidx[first+j]!=segidx[first]+j)
                fail("noncontiguous cap subsector after anchor reuse");
        }
        ss->first=segidx[first];
    }
    for(i=0;i<ctx->ss.n;i++){
        int count;
        if(pos>=ctx->leaf.n)fail("invalid cap LEAFS count");
        count=AT(ctx->leaf,uint16_t,pos++);
        if(count>(ctx->leaf.n-pos)/2)fail("invalid cap LEAFS polygon");
        for(j=0;j<count;j++){
            uint16_t *si=&AT(ctx->leaf,uint16_t,pos+2*j+1);
            if(*si!=D64_NO_INDEX){
                if(*si>=oldsegs||segmap[*si]!=*si)
                    fail("drawable LEAFS entry would reference a removed cap anchor");
                *si=segidx[*si];
            }
        }
        pos+=2*count;
    }
    if(pos!=ctx->leaf.n)fail("cap LEAFS count mismatch");
    for(i=0;i<oldlines;i++)if(linemap[i]==i)
        AT(ctx->line,raw_linedef_t,lineidx[i])=AT(ctx->line,raw_linedef_t,i);
    for(i=0;i<oldsegs;i++)if(segmap[i]==i){
        raw_seg_t a=AT(ctx->seg,raw_seg_t,i);
        a.linedef=lineidx[a.linedef];
        AT(ctx->seg,raw_seg_t,segidx[i])=a;
    }
    for(i=0;i<ctx->sec.n;i++)if(ctx->anchor[i]>=0){
        ctx->anchor[i]=lineidx[ctx->anchor[i]];
        ctx->anchor_seg[i]=segidx[ctx->anchor_seg[i]-1]+1;
    }
    ctx->line.n=nlines;ctx->seg.n=nsegs;
    PrintMsg("ENHANCED: reused %d cap anchor lines and %d ownership SEGS (%d bytes saved)\n",
             oldlines-nlines,oldsegs-nsegs,
             (oldlines-nlines)*(int)sizeof(raw_linedef_t)+(oldsegs-nsegs)*(int)sizeof(raw_seg_t));
}
static void compact_helper_sectors(void) {
    int i,j,k,n=ctx->sec.n,nkeys=0,out,merged=0,unused=0,visible_merged=0,anchor_merged=0;
    int *map,*role,*deny,*blocked,*newidx,*parent,*gameplay,*sidemap;
    int *linemap,*segmap,*lineidx,*segidx;
    CompactSector *keys;
    size_t before_reject=D64RejectBytes(n);
    int oldside=ctx->side.n,sideout,oldline=ctx->line.n,oldseg=ctx->seg.n;
    if(n<=ctx->oldsecs)return;
    /* All arrays have the same lifetime; one allocation also makes
       the existing longjmp cleanup sufficient for allocation failures. */
    ctx->compact_work=checked((size_t)n*(sizeof(CompactSector)+7*sizeof(int))+((size_t)oldside+2*(size_t)oldline+2*(size_t)oldseg)*sizeof(int));
    keys=ctx->compact_work;
    map=(int *)(keys+n);role=map+n;deny=role+n;blocked=deny+n;newidx=blocked+n;
    parent=newidx+n;gameplay=parent+n;sidemap=gameplay+n;
    linemap=sidemap+oldside;lineidx=linemap+oldline;segmap=lineidx+oldline;segidx=segmap+oldseg;
    for(i=0;i<n;i++)map[i]=parent[i]=i;
    /* role bit 1 = referenced side; bit 2 = front or subsector owner.
       Unused records, reverse-only records, and actual wall owners
       are treated independently. Never pool across those roles. */
    for(i=0;i<ctx->side.n;i++){
        int owner=AT(ctx->side,raw_sidedef_t,i).sector;
        if(owner>=n)fail("invalid helper sector reference");
        role[owner]|=1;
    }
    for(i=0;i<ctx->line.n;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        int front=sideowner(l,0),back=sideowner(l,1);
        int protect=i<ctx->oldlines || !(l.textureflags&LINEFLAG_NO_BLOCKMAP) ||
            l.type || l.usetype || l.tag || l.renderflags;
        if(front>=0){role[front]|=2;if(protect)deny[front]=1;}
        if(back>=0&&protect)deny[back]=1;
        /* P_RecursiveSound walks native sector line lists, not BLOCKMAP.
           Include every sidedef pair, even closed ones: future actions can
           open them. This also protects neighbor-height and stair actions. */
        if(front>=0&&back>=0)compact_join(parent,front,back);
    }
    for(i=0;i<ctx->ss.n;i++){
        raw_subsec_t ss=AT(ctx->ss,raw_subsec_t,i);
        raw_seg_t seg;
        int owner;
        if(!ss.num||ss.first+ss.num>ctx->seg.n)fail("invalid helper subsector range");
        seg=AT(ctx->seg,raw_seg_t,ss.first);
        if(seg.linedef>=ctx->line.n||seg.flip>1)fail("invalid helper seg");
        owner=sideowner(AT(ctx->line,raw_linedef_t,seg.linedef),seg.flip);
        if(owner<0||owner>=n)fail("invalid helper subsector owner");
        role[owner]|=2;
    }
    for(i=0;i<ctx->oldsecs;i++){
        if(ctx->backing[i]>=0)deny[ctx->backing[i]]=1;
        if(ctx->sorted_backing_floor[i]>=0)deny[ctx->sorted_backing_floor[i]]=1;
        if(ctx->sorted_backing_ceiling[i]>=0)deny[ctx->sorted_backing_ceiling[i]]=1;
    }
    /* A purely generated, static component is the only place where
       merging sector identity cannot introduce a new path between
       authored sectors or change native neighbor-based actions. */
    for(i=0;i<n;i++){
        raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        if(i<ctx->oldsecs||deny[i]||s.tag||s.special||(s.flag&~0x0200u))
            gameplay[UtilComponentRoot(parent,i)]=1;
    }
    for(i=ctx->oldsecs;i<n;i++){
        raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        int source=ctx->sector_source[i];
        int visible=D64TextureVisible(s.floor_index)||D64TextureVisible(s.ceiling_index);
        /* Exact native records and source identity are still required.
           Protect all dynamic properties and every gameplay component.
           Do not merge unused visible records (e.g. sky initialization).
           Anchor-bearing caps form a separate equivalence class. */
        if(gameplay[UtilComponentRoot(parent,i)]||source<0||source>=ctx->oldsecs||
           s.tag||s.special||(s.flag&~0x0200u))
            continue;
        if(!role[i]){
            if(!visible&&ctx->anchor[i]<0){map[i]=-1;unused++;}
            continue;
        }
        if(ctx->anchor[i]>=0){
            if(!visible)continue; /* previous blank-anchor safeguard */
            role[i]|=4;
        }
        keys[nkeys++]=(CompactSector){s,source,role[i],i};
    }
    qsort(keys,nkeys,sizeof(*keys),compact_sector_cmp);
    for(i=0;i<nkeys;i=j){
        int rep;
        for(j=i+1;j<nkeys&&same_compact_sector(&keys[i],&keys[j]);j++);
        /* Preserve the last copy of a visible record, as loaders may
           select global sky settings in sector iteration order. */
        rep=(D64TextureVisible(keys[i].sector.floor_index)||
             D64TextureVisible(keys[i].sector.ceiling_index))?keys[j-1].index:keys[i].index;
        for(k=i;k<j;k++)map[keys[k].index]=rep;
    }
    /* A newly self-referencing line can behave differently on engines
       which test sector pointer identity. Keep the entire affected
       equivalence class separate if any line connects its members. */
    for(i=0;i<ctx->line.n;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        int a=sideowner(l,0),b=sideowner(l,1);
        if(a>=0&&b>=0&&a!=b&&map[a]==map[b]&&map[a]>=0)
            blocked[map[a]]=1;
    }
    for(i=ctx->oldsecs;i<n;i++)
        if(map[i]>=0&&blocked[map[i]])map[i]=i;
    for(i=0;i<oldline;i++)linemap[i]=i;
    for(i=0;i<oldseg;i++)segmap[i]=i;
    for(i=ctx->oldsecs;i<n;i++)if(map[i]>=0&&map[i]!=i){
        raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        int rep=map[i];
        merged++;
        if(D64TextureVisible(s.floor_index)||D64TextureVisible(s.ceiling_index))visible_merged++;
        if(ctx->anchor[i]>=0){
            int a=ctx->anchor[i],b=ctx->anchor[rep];
            int sa=ctx->anchor_seg[i]-1,sb=ctx->anchor_seg[rep]-1;
            if(a<ctx->oldlines||a>=oldline||b<ctx->oldlines||b>=oldline||
               sa<0||sa>=oldseg||sb<0||sb>=oldseg)
                fail("invalid cap anchor ownership");
            linemap[a]=b;segmap[sa]=sb;anchor_merged++;
        }
    }
    if(!merged&&!unused){free(ctx->compact_work);ctx->compact_work=NULL;return;}
    /* Compact stable survivors first. Visible classes can reference the
       last record, so resolve removed indices only after that pass. */
    out=0;
    for(i=0;i<n;i++)if(map[i]==i){
        newidx[i]=out;
        AT(ctx->sec,raw_sector_t,out)=AT(ctx->sec,raw_sector_t,i);
        ctx->sector_source[out]=ctx->sector_source[i];
        ctx->anchor[out]=ctx->anchor[i];
        ctx->anchor_seg[out]=ctx->anchor_seg[i];
        out++;
    }
    for(i=0;i<n;i++)if(map[i]!=i)newidx[i]=map[i]>=0?newidx[map[i]]:-1;
    for(i=0;i<ctx->side.n;i++){
        raw_sidedef_t *side=&AT(ctx->side,raw_sidedef_t,i);
        int idx=newidx[side->sector];
        if(idx<0)fail("attempted to remove referenced helper sector");
        side->sector=idx;
    }
    for(i=0;i<ctx->oldsecs;i++)if(ctx->backing[i]>=0)
        ctx->backing[i]=newidx[ctx->backing[i]];
    ctx->sec.n=out;
    /* Only the previously vetted invisible helper-side pool is eligible
       for secondary reuse. Two different pooled back sides can now have
       the same owner after the sector remap. Leave all material-bearing
       and authored sides unique as before. */
    memset(parent,0,(size_t)out*sizeof(int));
    for(i=0;i<oldside;i++)sidemap[i]=i;
    for(i=0;i<n;i++)if(ctx->blank_helper_side[i]){
        int side=ctx->blank_helper_side[i]-1,owner=newidx[i];
        if(owner<0||side>=oldside)fail("invalid remapped blank helper side");
        if(!parent[owner]||side+1<parent[owner])parent[owner]=side+1;
    }
    for(i=0;i<n;i++)if(ctx->blank_helper_side[i]){
        int side=ctx->blank_helper_side[i]-1,rep=parent[newidx[i]]-1;
        if(memcmp(&AT(ctx->side,raw_sidedef_t,side),
                  &AT(ctx->side,raw_sidedef_t,rep),sizeof(raw_sidedef_t)))
            fail("inconsistent remapped blank helper side");
        sidemap[side]=rep;
    }
    sideout=0;
    for(i=0;i<oldside;i++){
        if(sidemap[i]==i){
            AT(ctx->side,raw_sidedef_t,sideout)=AT(ctx->side,raw_sidedef_t,i);
            sidemap[i]=sideout++;
        }else sidemap[i]=sidemap[sidemap[i]];
    }
    for(i=0;i<ctx->line.n;i++){
        raw_linedef_t *l=&AT(ctx->line,raw_linedef_t,i);
        if(l->sidedef1!=D64_NO_INDEX)l->sidedef1=sidemap[l->sidedef1];
        if(l->sidedef2!=D64_NO_INDEX)l->sidedef2=sidemap[l->sidedef2];
    }
    ctx->side.n=sideout;
    ctx->reused_helper_sides+=oldside-sideout;
    if(anchor_merged)compact_cap_anchors(linemap,segmap,lineidx,segidx);
    if(visible_merged)PrintMsg("ENHANCED: consolidated %d identical static visible cap sectors\n",visible_merged);
    PrintMsg("ENHANCED: consolidated %d identical static helper sectors, removed %d unused "
             "(%d SECTORS bytes, %d REJECT bytes saved)\n",merged,unused,
             (n-out)*(int)sizeof(raw_sector_t),
             (int)(before_reject-D64RejectBytes(out)));
    free(ctx->compact_work);ctx->compact_work=NULL;
}
static void compile(lump_t *meta) {
    int i,pos=0,minx=32767,maxx=-32768,miny=32767,maxy=-32768,oldreject,root;
    const unsigned char *reject;
    uint32_t counts[4];
    load(&ctx->vert,"VERTEXES",sizeof(raw_vertex_t),D64_SIGNED_INDEX_CAPACITY);
    load(&ctx->line,"LINEDEFS",sizeof(raw_linedef_t),D64_UNSIGNED_RECORD_LIMIT);
    load(&ctx->side,"SIDEDEFS",sizeof(raw_sidedef_t),D64_UNSIGNED_RECORD_LIMIT);
    load(&ctx->sec,"SECTORS",sizeof(raw_sector_t),D64_SIGNED_RECORD_LIMIT);
    counts[0]=ctx->vert.n;counts[1]=ctx->line.n;counts[2]=ctx->side.n;counts[3]=ctx->sec.n;
    ctx->oldsecs=ctx->sec.n;ctx->oldlines=ctx->line.n;ctx->oldverts=ctx->vert.n;
    ctx->oldseg=input("SEGS",sizeof(raw_seg_t),&ctx->oldsegs);
    ctx->oldss=input("SSECTORS",sizeof(raw_subsec_t),&ctx->oldsubs);
    ctx->oldnode=input("NODES",sizeof(raw_node_t),&ctx->oldnodes);
    ctx->oldleaf=input("LEAFS",1,&ctx->oldleafbytes);
    init(&ctx->seg,sizeof(raw_seg_t),D64_UNSIGNED_RECORD_LIMIT);init(&ctx->ss,sizeof(raw_subsec_t),D64_SIGNED_RECORD_LIMIT);
    init(&ctx->node,sizeof(raw_node_t),D64_SIGNED_RECORD_LIMIT);init(&ctx->leaf,2,INT_MAX/4);init(&ctx->walls,sizeof(Wall),D64_UNSIGNED_RECORD_LIMIT);
    ctx->membership=checked(ctx->oldsecs*sizeof(int));
    ctx->visited=checked(ctx->oldsecs);ctx->vertexhash=checked(VERTEX_HASH_CAPACITY*sizeof(int));
    ctx->localowner=checked(ctx->oldsecs*sizeof(int));ctx->solidback=checked(ctx->oldsecs*sizeof(int));
    ctx->anchor=checked(D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->anchor_seg=checked(D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->borrowed_grid_seg=checked((size_t)ctx->oldsegs*sizeof(int));
    ctx->paired_cap_owner=checked(D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->paired_cap_sector=checked(D64_SIGNED_INDEX_CAPACITY);
    ctx->blank_helper_side=checked(D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->sector_source=checked(D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    for(i=0;i<D64_SIGNED_INDEX_CAPACITY;i++)ctx->sector_source[i]=-1;
    for(i=0;i<ctx->oldsecs;i++)ctx->sector_source[i]=i;
    ctx->physical_alias=checked(ctx->oldlines*sizeof(int));
    for(i=0;i<ctx->oldlines;i++)ctx->physical_alias[i]=-1;
    for(i=0;i<ctx->oldsecs;i++)ctx->membership[i]=ctx->localowner[i]=ctx->solidback[i]=-1;
    for(i=0;i<D64_SIGNED_INDEX_CAPACITY;i++)ctx->anchor[i]=-1;
    parse_fs2(meta);
    if(!ctx->ng&&!ctx->wallrefs.n&&!ctx->nvolumes){
        suppress_flats();
        write_recovery(meta,counts);
        PrintMsg("ENHANCED: saved metadata (no surface geometry)\n");
        return;
    }
    validate_groups();
    find_mixed_bands();
    for(i=0;i<ctx->oldverts;i++){
        Point p=point(i);
        unsigned slot=vertex_slot(AT(ctx->vert,raw_vertex_t,i));
        if(!ctx->vertexhash[slot])ctx->vertexhash[slot]=i+1;
        if(floor(p.x)<minx)minx=floor(p.x);
        if(ceil(p.x)>maxx)maxx=ceil(p.x);
        if(floor(p.y)<miny)miny=floor(p.y);
        if(ceil(p.y)>maxy)maxy=ceil(p.y);
    }
    if(maxx>32639||minx<-32640||miny<-32752||maxy>32751)fail("not enough signed-coordinate space for off-map partitions and anchors");
    if(maxx-minx+128>=32768||maxy-miny>=32768)fail("map span too large for experimental off-map partitions");
    ctx->split=maxx+128;ctx->ax=minx-112;
    ctx->anchor_v1=vertex((Point){ctx->ax,-8});ctx->anchor_v2=vertex((Point){ctx->ax,8});
    make_donors();
    make_volumes();
    volume_backing_walls();
    make_bands();
    prepare_backing();
    /* An invisible/empty wall donation is a harmless no-op, not invalid geometry. */
    for(i=0;i<ctx->wallrefs.n;i++){
        WallRef r=AT(ctx->wallrefs,WallRef,i);
        if(!r.used)PrintWarn("ENHANCED: wall relationship %d -> %d did not match any rendered side/band\n",
            LookupLinedef(r.receiver)->source_index,r.donor);
    }
    ctx->leafpos=checked(ctx->oldsubs*sizeof(int));
    for(i=0;i<ctx->oldsubs;i++){
        int n=readword(pos);ctx->leafpos[i]=pos;
        if(n>(ctx->oldleafbytes-pos-2)/4)fail("truncated LEAFS");
        pos+=2+4*n;
    }
    if(pos!=ctx->oldleafbytes||!ctx->oldsubs)fail("LEAFS count mismatch");
    root=tree(ctx->oldnodes?ctx->oldnodes-1:D64_NODE_SUBSECTOR_FLAG,0);
    if(root!=ctx->node.n-1||ctx->node.n+1!=ctx->ss.n)fail("bad baked tree root");
    preserve_slide_angles();
    for(i=0;i<ctx->walls.n;i++){
        Wall w=AT(ctx->walls,Wall,i);
        if(w.standalone&&!w.covered)fail("standalone receptor has no matching visible BSP edge");
        if(w.standalone&&ctx->volume_edge[w.source]){
            raw_linedef_t l=AT(ctx->line,raw_linedef_t,w.line);
            Point a=point(l.start),b=point(l.end);
            double length=hypot(b.x-a.x,b.y-a.y);
            if(fabs(w.covered_length-length)>0.001+length*0.00001)
                fail("volume wall BSP coverage is incomplete or duplicated");
        }
    }
    for(i=0;i<ctx->oldsecs;i++)if((ctx->membership[i]>=0||ctx->volumes[i].n)&&!ctx->visited[i])
        fail("marked sector has no source BSP leaf");
    compact_helper_sectors();
    reject=input("REJECT",1,&oldreject);
    {size_t reject_bytes=D64RejectBytes(ctx->sec.n);int a,b;
     ctx->reject=checked(reject_bytes);
     for(a=0;a<ctx->oldsecs;a++)for(b=0;b<ctx->oldsecs;b++){
         size_t old=(size_t)a*ctx->oldsecs+b,now=(size_t)a*ctx->sec.n+b;
         if(old/8<(size_t)oldreject&&(reject[old/8]&(1<<(old%8))))ctx->reject[now/8]|=1<<(now%8);
     }
     /* Include the explicitly blind original sectors and their generated
        render clones. The native special 999 remains independently valid. */
     for(a=0;a<ctx->sec.n;a++)if(EnhancedBlind(ctx->sector_source[a]))
         for(b=0;b<ctx->sec.n;b++)if(a!=b){
             size_t x=(size_t)a*ctx->sec.n+b,y=(size_t)b*ctx->sec.n+a;
             ctx->reject[x/8]|=1<<(x%8);ctx->reject[y/8]|=1<<(y%8);
         }
     AppendLevelLump(CreateLevelLump("REJECT"),ctx->reject,reject_bytes);}
    put("VERTEXES",&ctx->vert);put("LINEDEFS",&ctx->line);put("SIDEDEFS",&ctx->side);put("SECTORS",&ctx->sec);
    put("SEGS",&ctx->seg);put("SSECTORS",&ctx->ss);put("LEAFS",&ctx->leaf);put("NODES",&ctx->node);
    suppress_flats();
    write_recovery(meta,counts);
    if(ctx->reused_helper_sides)
        PrintMsg("ENHANCED: reused %d invisible helper sidedefs (%d bytes saved)\n",
            ctx->reused_helper_sides,ctx->reused_helper_sides*(int)sizeof(raw_sidedef_t));
    if(ctx->reused_borrowed_grid_segs)PrintMsg("ENHANCED: reused %d borrowed grid ownership SEGS (saved %d bytes)\n",ctx->reused_borrowed_grid_segs,ctx->reused_borrowed_grid_segs*(int)sizeof(raw_seg_t));
    if(ctx->sorted_backing_faces)
        PrintMsg("ENHANCED: ordered %d native backing faces by initial receptor height\n",ctx->sorted_backing_faces);
    if(ctx->paired_cap_cells)PrintMsg("ENHANCED: paired %d static two-face cap cells\n",ctx->paired_cap_cells);
    if(ctx->reused_anchor_segs)
        PrintMsg("ENHANCED: reused %d ownership SEGS (saved %d bytes)\n",
            ctx->reused_anchor_segs,ctx->reused_anchor_segs*(int)sizeof(raw_seg_t));
    PrintMsg("ENHANCED: baked %d plane groups, %d volume relationships, %d subsectors, %d segs, %d render sectors\n",
             ctx->ng,ctx->nvolumes,ctx->ss.n,ctx->seg.n,ctx->sec.n-ctx->oldsecs);
}
glbsp_ret_e FalseSurfaceCheck(void) {
    lump_t *l=FindLevelLump("ENHANCED");
    if(FindLevelLump("FSURFACE"))
        return rec_error("obsolete FSURFACE authoring format; use ENHANCED FS2");
    if(!l)return GLBSP_E_OK;
    /* A distinct destination protects the input even if a later map fails. */
    if(recovery_same_file())return rec_error("use -o with a separate output WAD");
    if(l->length>=5&&!memcmp(l->data,"BAKED",5)){
        glbsp_ret_e ret;
        if(l->length<8||memcmp(l->data,REC_PREFIX,8))
            return rec_error("legacy or unsupported baked format; use the original editable WAD");
        ret=restore_recovery(l);
        if(ret!=GLBSP_E_OK)return ret;
    }
    if(cur_info->unbake)return GLBSP_E_OK;
    {
        glbsp_ret_e ret=capture_recovery();
        if(ret!=GLBSP_E_OK)return ret;
        ret=read_metadata_options(l);
        if(ret!=GLBSP_E_OK)return ret;
        return normalize_control_outlines(l);
    }
}
glbsp_ret_e FalseSurfaceBuild(void) {
    lump_t *meta=FindLevelLump("ENHANCED");int bad;
    if(!meta)return GLBSP_E_OK;
    { uint16_t endian=1;
      if(*(unsigned char *)&endian!=1||sizeof(raw_vertex_t)!=8||sizeof(raw_sidedef_t)!=12||
         sizeof(raw_sector_t)!=24||sizeof(raw_linedef_t)!=16||sizeof(raw_seg_t)!=12||
         sizeof(raw_subsec_t)!=4||sizeof(raw_node_t)!=28){
          SetErrorMsg("ENHANCED: unsupported host byte order or packed record layout");return GLBSP_E_BadArgs;
      }
    }
    ctx=calloc(1,sizeof(*ctx));
    if(!ctx){SetErrorMsg("ENHANCED: out of memory");return GLBSP_E_BadArgs;}
    bad=setjmp(ctx->fail);
    if(!bad)compile(meta);
    free(ctx->vert.p);free(ctx->line.p);free(ctx->side.p);free(ctx->sec.p);free(ctx->seg.p);free(ctx->ss.p);
    free(ctx->leaf.p);free(ctx->node.p);free(ctx->walls.p);free(ctx->leafpos);free(ctx->membership);
    free(ctx->slide_angles);free(ctx->physical_alias);free(ctx->anchor);free(ctx->anchor_seg);free(ctx->borrowed_grid_seg);free(ctx->paired_cap_owner);free(ctx->paired_cap_sector);free(ctx->blank_helper_side);free(ctx->compact_work);free(ctx->localowner);free(ctx->solidback);free(ctx->meta);free(ctx->reject);
    free(ctx->visited);free(ctx->vertexhash);free(ctx->sector_source);free(ctx->backing);free(ctx->density);free(ctx->grid_caps);free(ctx->sorted_backing_floor);free(ctx->sorted_backing_ceiling);
    {int i;
        if(ctx->refs)for(i=0;i<ctx->oldsecs;i++)free(ctx->refs[i].ref);
        if(ctx->volumes)for(i=0;i<ctx->oldsecs;i++)free(ctx->volumes[i].v);
        if(ctx->groups)for(i=0;i<ctx->ng;i++){
            Group *g=&ctx->groups[i];
            free(g->p);free(g->surfaces);free(g->extra_ceilings);free(g->walls);free(g->order);
        }
    }
    free(ctx->groups);free(ctx->refs);free(ctx->parent);
    free(ctx->source_to_line);free(ctx->wallhead);free(ctx->wallrefs.p);
    free(ctx->bandhead);free(ctx->bandnext);free(ctx->volumes);free(ctx->volume_edge);free(ctx->mixed_band);free(ctx);ctx=NULL;
    return bad?GLBSP_E_BadArgs:GLBSP_E_OK;
}
