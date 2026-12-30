/* Experimental Doom 64 false-surface compiler.
 * The normal BSP is built first. Only marked leaves are subdivided; their
 * coincident render-only leaves hang on off-map partitions whose gameplay
 * branch points to the real leaf. Original BLOCKMAP is never rebuilt here.
 */

/* Bake coordination, shared vector operations and failure cleanup. */
#include "system.h"
#include "level.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>

void FSFail(FS *ctx,const char *s) { SetErrorMsg("ENHANCED: %s",s); longjmp(ctx->fail,1); }
void *FSAlloc(FS *ctx,size_t n) { void *p=calloc(n?n:1,1); if(!p) FSFail(ctx,"out of memory"); return p; }
void FSVecInit(Vec *v,int size,int lim) { v->size=size;v->limit=lim; }
int FSVecAppend(FS *ctx,Vec *v,const void *p) {
    int i=v->n;
    if(i>=v->limit) FSFail(ctx,"map exceeds baked WAD index/size limit (reduce area or layers)");
    if(i==v->cap) {
        int cap=v->cap?v->cap*2:64; void *q;
        if(cap>v->limit) cap=v->limit;
        q=realloc(v->p,(size_t)cap*v->size);
        if(!q) FSFail(ctx,"out of memory");
        v->p=q;v->cap=cap;
    }
    memcpy((char *)v->p+(size_t)i*v->size,p,v->size);v->n++;
    return i;
}
const void *FSInput(FS *ctx,const char *name,int size,int *n) {
    lump_t *l=FindLevelLump(name);
    if(!l||l->length<0||l->length%size) FSFail(ctx,"missing or malformed input geometry lump");
    *n=l->length/size;return l->data;
}
static void load(FS *ctx,Vec *v,const char *name,int size,int limit) {
    int n; const char *p=FSInput(ctx,name,size,&n); FSVecInit(v,size,limit);
    if(n>limit) FSFail(ctx,"original geometry exceeds index limits");
    if(n){v->p=FSAlloc(ctx,(size_t)n*size);memcpy(v->p,p,(size_t)n*size);v->n=v->cap=n;}
}
static void put(const char *name,Vec *v) {
    AdoptLevelLump(name,v->p,v->n*v->size);
    v->p=NULL;
    v->cap=0;
}
int FSSideOwner(FS *ctx,raw_linedef_t l,int flip) {
    int s=flip?l.sidedef2:l.sidedef1;
    if(s==D64_NO_INDEX)return -1;
    if(s>=ctx->side.n)FSFail(ctx,"invalid sidedef index");
    if(AT(ctx->side,raw_sidedef_t,s).sector>=ctx->sec.n)FSFail(ctx,"invalid sidedef sector index");
    return AT(ctx->side,raw_sidedef_t,s).sector;
}
static void compile(FS *ctx,lump_t *meta) {
    int i,oldreject;
    const unsigned char *reject;
    uint32_t counts[4];
    load(ctx,&ctx->vert,"VERTEXES",sizeof(raw_vertex_t),D64_SIGNED_INDEX_CAPACITY);
    load(ctx,&ctx->line,"LINEDEFS",sizeof(raw_linedef_t),D64_UNSIGNED_RECORD_LIMIT);
    load(ctx,&ctx->side,"SIDEDEFS",sizeof(raw_sidedef_t),D64_UNSIGNED_RECORD_LIMIT);
    load(ctx,&ctx->sec,"SECTORS",sizeof(raw_sector_t),D64_SIGNED_RECORD_LIMIT);
    counts[0]=ctx->vert.n;counts[1]=ctx->line.n;counts[2]=ctx->side.n;counts[3]=ctx->sec.n;
    ctx->oldsecs=ctx->sec.n;ctx->oldlines=ctx->line.n;ctx->oldverts=ctx->vert.n;
    ctx->oldseg=FSInput(ctx,"SEGS",sizeof(raw_seg_t),&ctx->oldsegs);
    ctx->oldss=FSInput(ctx,"SSECTORS",sizeof(raw_subsec_t),&ctx->oldsubs);
    ctx->oldnode=FSInput(ctx,"NODES",sizeof(raw_node_t),&ctx->oldnodes);
    ctx->oldleaf=FSInput(ctx,"LEAFS",1,&ctx->oldleafbytes);
    FSVecInit(&ctx->seg,sizeof(raw_seg_t),D64_UNSIGNED_RECORD_LIMIT);FSVecInit(&ctx->ss,sizeof(raw_subsec_t),D64_SIGNED_RECORD_LIMIT);
    FSVecInit(&ctx->node,sizeof(raw_node_t),D64_SIGNED_RECORD_LIMIT);FSVecInit(&ctx->leaf,2,INT_MAX/4);FSVecInit(&ctx->walls,sizeof(Wall),D64_UNSIGNED_RECORD_LIMIT);
    ctx->membership=FSAlloc(ctx,ctx->oldsecs*sizeof(int));
    for(i=0;i<ctx->oldsecs;i++)ctx->membership[i]=-1;
    FSParseMetadata(ctx,meta);
    if(!ctx->ng&&!ctx->wallrefs.n&&!ctx->nvolumes){
        FSSuppressFlats(ctx);
        FSWriteRecovery(ctx,meta,counts);
        PrintMsg("ENHANCED: saved metadata (no surface geometry)\n");
        return;
    }
    // Clip/ownership work tables are only needed when baking geometry.
    ctx->visited=FSAlloc(ctx,ctx->oldsecs);ctx->vertexhash=FSAlloc(ctx,VERTEX_HASH_CAPACITY*sizeof(int));
    ctx->localowner=FSAlloc(ctx,ctx->oldsecs*sizeof(int));ctx->solidback=FSAlloc(ctx,ctx->oldsecs*sizeof(int));
    ctx->anchor=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->anchor_seg=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->borrowed_grid_seg=FSAlloc(ctx,(size_t)ctx->oldsegs*sizeof(int));
    ctx->paired_cap_owner=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->paired_cap_sector=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY);
    ctx->blank_helper_side=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    ctx->sector_source=FSAlloc(ctx,D64_SIGNED_INDEX_CAPACITY*sizeof(int));
    for(i=0;i<D64_SIGNED_INDEX_CAPACITY;i++)ctx->sector_source[i]=-1;
    for(i=0;i<ctx->oldsecs;i++)ctx->sector_source[i]=i;
    ctx->physical_alias=FSAlloc(ctx,ctx->oldlines*sizeof(int));
    for(i=0;i<ctx->oldlines;i++)ctx->physical_alias[i]=-1;
    for(i=0;i<ctx->oldsecs;i++)ctx->localowner[i]=ctx->solidback[i]=-1;
    for(i=0;i<D64_SIGNED_INDEX_CAPACITY;i++)ctx->anchor[i]=-1;
    FSValidateGroups(ctx);
    FSBuildDonors(ctx);
    FSPrepareBacking(ctx);
    /* An invisible/empty wall donation is a harmless no-op, not invalid geometry. */
    for(i=0;i<ctx->wallrefs.n;i++){
        WallRef r=AT(ctx->wallrefs,WallRef,i);
        if(!r.used)PrintWarn("ENHANCED: wall relationship %d -> %d did not match any rendered side/band\n",
            LookupLinedef(r.receiver)->source_index,r.donor);
    }
    FSBuildTree(ctx);
    FSCompactHelpers(ctx);
    FSPrepareAutomap(ctx);
    reject=FSInput(ctx,"REJECT",1,&oldreject);
    {size_t reject_bytes=D64RejectBytes(ctx->sec.n);int a,b;
     ctx->reject=FSAlloc(ctx,reject_bytes);
     for(a=0;a<ctx->oldsecs;a++)for(b=0;b<ctx->oldsecs;b++){
         size_t old=D64RejectBitIndex(ctx->oldsecs,a,b);
         if(old/8<(size_t)oldreject&&D64RejectBitSet(reject,old))
             D64SetRejectBit(ctx->reject,D64RejectBitIndex(ctx->sec.n,a,b));
     }
     /* Include the explicitly blind original sectors and their generated
        render clones. The native special 999 remains independently valid. */
     for(a=0;a<ctx->sec.n;a++)if(EnhancedBlind(ctx->sector_source[a]))
         for(b=0;b<ctx->sec.n;b++)if(a!=b)
             D64SetRejectPair(ctx->reject,ctx->sec.n,a,b);
     AdoptLevelLump("REJECT",ctx->reject,reject_bytes);
     ctx->reject=NULL;}
    put("VERTEXES",&ctx->vert);put("LINEDEFS",&ctx->line);put("SIDEDEFS",&ctx->side);put("SECTORS",&ctx->sec);
    put("SEGS",&ctx->seg);put("SSECTORS",&ctx->ss);put("LEAFS",&ctx->leaf);put("NODES",&ctx->node);
    FSSuppressFlats(ctx);
    FSWriteRecovery(ctx,meta,counts);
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
build_result_t FalseSurfaceBuild(void) {
    lump_t *meta=FindLevelLump("ENHANCED");int bad;
    FS *ctx;
    if(!meta)return BUILD_OK;
    { uint16_t endian=1;
      if(*(unsigned char *)&endian!=1||sizeof(raw_vertex_t)!=8||sizeof(raw_sidedef_t)!=12||
         sizeof(raw_sector_t)!=24||sizeof(raw_linedef_t)!=16||sizeof(raw_seg_t)!=12||
         sizeof(raw_subsec_t)!=4||sizeof(raw_node_t)!=28){
          SetErrorMsg("ENHANCED: unsupported host byte order or packed record layout");return BUILD_BAD_ARGS;
      }
    }
    ctx=calloc(1,sizeof(*ctx));
    if(!ctx){SetErrorMsg("ENHANCED: out of memory");return BUILD_BAD_ARGS;}
    bad=setjmp(ctx->fail);
    if(!bad)compile(ctx,meta);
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
    free(ctx->bandhead);free(ctx->bandnext);free(ctx->volumes);free(ctx->volume_edge);free(ctx->mixed_band);free(ctx);
    return bad?BUILD_BAD_ARGS:BUILD_OK;
}
