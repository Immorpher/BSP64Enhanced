/* ENHANCED FS2 directives, source geometry snapshot, and BAKED 2 recovery. */
#include "system.h"
#include "util.h"
#include "level.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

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
/* Relationship arrays are bounded by the eventual native output format,
 * not by an arbitrary eight-layer limit. Keep allocations owned by ctx
 * so the longjmp error path can release partially built maps. */
static void *grow_refs(FS *ctx,void *p,int *capacity,int n,size_t item) {
    if(n>=D64_UNSIGNED_RECORD_LIMIT)FSFail(ctx,"too many relationships for native map format");
    if(n<*capacity)return p;
    int next=*capacity?*capacity*2:4;
    void *q;
    if(next>D64_UNSIGNED_RECORD_LIMIT)next=D64_UNSIGNED_RECORD_LIMIT;
    q=realloc(p,(size_t)next*item);
    if(!q)FSFail(ctx,"out of memory growing surface relationships");
    *capacity=next;
    return q;
}
static int plane_cmp(const void *a,const void *b) {
    return ((const Plane *)b)->h-((const Plane *)a)->h;
}
void FSValidateGroups(FS *ctx) {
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
static int option_index(const char *word,int limit) {
    char *end;long n;
    errno=0;n=strtol(word,&end,10);
    return errno||end==word||*end||n<0||n>=limit?-1:(int)n;
}
/* All text metadata passes consume the same newline/comment boundaries. */
static char *split_metadata_line(char *line) {
    char *next=strchr(line,'\n'),*comment;
    if(next)*next++=0;
    comment=strchr(line,'#');if(comment)*comment=0;
    return next;
}
/* FS2 authoring uses direct source-lump indices. No gameplay tags, group IDs,
   donor XY shape assumptions, or post-prune sidedef indices are involved. */
static int source_number(FS *ctx,const char *word,int limit) {
    int n=option_index(word,limit);
    if(n<0)FSFail(ctx,"invalid source index in FS2");
    return n;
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
static void init_fs2(FS *ctx) {
    int i;
    if(!recovery_captured)FSFail(ctx,"FS2 requires original source geometry");
    if(original[1].len==ABSENT||original[1].len%sizeof(raw_linedef_t)||
       original[2].len==ABSENT||original[2].len%sizeof(raw_sidedef_t)||
       original[3].len==ABSENT||original[3].len%sizeof(raw_sector_t))
        FSFail(ctx,"malformed original source geometry");
    ctx->origlines=original[1].len/sizeof(raw_linedef_t);
    ctx->origsides=original[2].len/sizeof(raw_sidedef_t);
    ctx->origsecs=original[3].len/sizeof(raw_sector_t);
    if(ctx->origsecs!=ctx->oldsecs)FSFail(ctx,"normal BSP changed source sector indices");
    ctx->author_lines=(const raw_linedef_t *)original[1].data;
    ctx->author_sides=(const raw_sidedef_t *)original[2].data;
    ctx->author_secs=(const raw_sector_t *)original[3].data;
    ctx->refs=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(SurfaceSet));
    ctx->volumes=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(VolumeSet));
    ctx->volume_edge=FSAlloc(ctx,(size_t)ctx->oldlines);
    ctx->mixed_band=FSAlloc(ctx,(size_t)ctx->oldlines);
    ctx->groups=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(Group));
    ctx->parent=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(int));
    ctx->source_to_line=FSAlloc(ctx,(size_t)ctx->origlines*sizeof(int));
    ctx->wallhead=FSAlloc(ctx,(size_t)ctx->oldlines*sizeof(int));
    FSVecInit(&ctx->wallrefs,sizeof(WallRef),D64_UNSIGNED_RECORD_LIMIT);
    for(i=0;i<ctx->oldsecs;i++)ctx->parent[i]=i;
    for(i=0;i<ctx->origlines;i++)ctx->source_to_line[i]=-1;
    for(i=0;i<ctx->oldlines;i++){
        int src=LookupLinedef(i)->source_index;
        if(src<0||src>=ctx->origlines||ctx->source_to_line[src]>=0)
            FSFail(ctx,"invalid source-to-compiled linedef mapping");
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
int FSHasVolume(FS *ctx,int sector,int donor) {
    int i;
    if(sector<0)return 0;
    if(sector>=ctx->oldsecs)FSFail(ctx,"invalid physical sector reference");
    for(i=0;i<ctx->volumes[sector].n;i++)
        if(ctx->volumes[sector].v[i].donor==donor)return 1;
    return 0;
}
int FSIsReceptor(FS *ctx,int sector) {
    return ctx->refs[sector].n||ctx->volumes[sector].n;
}
void FSParseMetadata(FS *ctx,lump_t *meta) {
    char *line,*next,*w[5];
    int header=0,n,i,j,a,b,which,rc;
    if(meta->length<=0||!meta->data)FSFail(ctx,"empty metadata");
    init_fs2(ctx);
    ctx->meta=FSAlloc(ctx,(size_t)meta->length+1);
    memcpy(ctx->meta,meta->data,meta->length);
    if(memchr(ctx->meta,0,meta->length))FSFail(ctx,"embedded NUL in metadata");
    for(line=ctx->meta;line;line=next){
        next=split_metadata_line(line);
        n=tokenize(line,w,5);if(n<0)FSFail(ctx,"too many FS2 directive fields");if(!n)continue;
        if(!header){if(n!=1||strcmp(w[0],"FS2"))FSFail(ctx,"expected FS2 header");header=1;continue;}
        if(!strcmp(w[0],"surface")){
            SurfaceSet *r;SurfaceRef ref;
            if(n!=3&&n!=4)FSFail(ctx,"surface requires receptor, donor, optional floor/ceiling");
            a=source_number(ctx,w[1],ctx->origsecs);b=source_number(ctx,w[2],ctx->origsecs);
            if(a==b)FSFail(ctx,"a sector cannot receive its own surface");
            which=0;
            if(n==4){
                if(!strcmp(w[3],"ceiling"))which=1;
                else if(strcmp(w[3],"floor"))FSFail(ctx,"expected floor or ceiling");
            }
            ref=(SurfaceRef){b,which};r=&ctx->refs[a];
            for(j=0;j<r->n;j++)if(!refcmp(&r->ref[j],&ref))FSFail(ctx,"duplicate surface relationship");
            r->ref=grow_refs(ctx,r->ref,&r->capacity,r->n,sizeof(*r->ref));
            r->ref[r->n++]=ref;
        }else if(!strcmp(w[0],"volume")){
            VolumeSet *r;raw_sector_t source;
            if(n!=3)FSFail(ctx,"volume requires receptor and donor sector indices");
            a=source_number(ctx,w[1],ctx->origsecs);b=source_number(ctx,w[2],ctx->origsecs);
            if(a==b)FSFail(ctx,"a sector cannot receive its own volume");
            r=&ctx->volumes[a];
            if(FSHasVolume(ctx,a,b))FSFail(ctx,"duplicate volume relationship");
            r->v=grow_refs(ctx,r->v,&r->capacity,r->n,sizeof(*r->v));
            source=ctx->author_secs[b];
            r->v[r->n++]=(Volume){b,source.floor_h,source.ceil_h,-1,-1};
            ctx->nvolumes++;
        }else if(!strcmp(w[0],"wall")){
            WallRef ref;int k;
            if(n!=3)FSFail(ctx,"wall requires receptor and donor linedef indices");
            a=source_number(ctx,w[1],ctx->origlines);b=source_number(ctx,w[2],ctx->origlines);
            if(a==b)FSFail(ctx,"a linedef cannot receive its own wall");
            rc=ctx->source_to_line[a];
            if(rc<0||ctx->source_to_line[b]<0)FSFail(ctx,"referenced linedef was pruned (zero length)");
            if(EnhancedNoBsp(a)){
                PrintWarn("ENHANCED: No BSP receptor %d has no drawable wall edge\n",a);
                continue;
            }
            for(k=ctx->wallhead[rc];k>=0;k=AT(ctx->wallrefs,WallRef,k).next)
                if(AT(ctx->wallrefs,WallRef,k).donor==b)FSFail(ctx,"duplicate wall relationship");
            ref=(WallRef){rc,b,ctx->wallhead[rc],0,0};
            ctx->wallhead[rc]=FSVecAppend(ctx,&ctx->wallrefs,&ref);
        }else if(!strcmp(w[0],"clip")||!strcmp(w[0],"blind")||
                 !strcmp(w[0],"noblockmap")||!strcmp(w[0],"mergesides")||
                 !strcmp(w[0],"noflats")||!strcmp(w[0],"nobsp")||!strcmp(w[0],"label")) {
            /* Validated and indexed by read_metadata_options before normal BSP. */
        }else FSFail(ctx,"unknown FS2 directive");
    }
    if(!header)FSFail(ctx,"missing FS2 header");
    for(i=0;i<ctx->oldsecs;i++)if(ctx->refs[i].n){
        SurfaceSet *r=&ctx->refs[i];
        qsort(r->ref,r->n,sizeof(SurfaceRef),refcmp);
        for(j=0;j<r->n;j++)if(FSIsReceptor(ctx,r->ref[j].donor))
            FSFail(ctx,"surface donor must not also be a receptor (chained surfaces unsupported)");
    }
    for(i=0;i<ctx->oldsecs;i++)if(ctx->volumes[i].n){
        VolumeSet *r=&ctx->volumes[i];
        qsort(r->v,r->n,sizeof(Volume),volume_cmp);
        for(j=0;j<r->n;j++){
            Volume v=r->v[j];
            if(FSIsReceptor(ctx,v.donor))
                FSFail(ctx,"volume donor must not also be a receptor");
        }
    }
    /* Connect neighboring receptors which request the identical donor set.
       Disjoint pools stay independent even if they use the same donors. */
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        a=FSSideOwner(ctx,l,0);b=FSSideOwner(ctx,l,1);
        if(a<0||b<0)continue;
        if(a>=ctx->oldsecs||b>=ctx->oldsecs)FSFail(ctx,"invalid physical sector reference");
        if(ctx->refs[a].n&&ctx->refs[b].n&&same_refs(&ctx->refs[a],&ctx->refs[b]))
            UtilConnectComponentsLowest(ctx->parent,a,b);
    }
    for(i=0;i<ctx->oldsecs;i++)if(ctx->refs[i].n){
        Group *g;raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        a=UtilComponentRoot(ctx->parent,i);
        if(ctx->membership[a]<0){
            SurfaceSet *r=&ctx->refs[a];
            ctx->membership[a]=ctx->ng++;
            g=&ctx->groups[ctx->membership[a]];
            g->mins=32767;g->maxs=-32768;g->template=-1;g->np=r->n;
            g->p=FSAlloc(ctx,(size_t)g->np*sizeof(*g->p));
            g->surfaces=FSAlloc(ctx,(size_t)(g->np+1)*sizeof(*g->surfaces));
            g->walls=FSAlloc(ctx,(size_t)g->np*sizeof(*g->walls));
            g->extra_ceilings=FSAlloc(ctx,(size_t)g->np*sizeof(*g->extra_ceilings));
            g->order=FSAlloc(ctx,(size_t)(3*g->np+1)*sizeof(*g->order));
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
static build_result_t rec_error(const char *why) {
    SetErrorMsg("ENHANCED recovery (%s): %s",GetLevelName(),why);
    return BUILD_BAD_ARGS;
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
static build_result_t capture_recovery(void) {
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
    return BUILD_OK;
}
/* A closed all-self-referencing authoring outline otherwise gives the
 * ordinary BSP degenerate, one-vertex leaves facing the void. Preserve
 * its full original back sidedefs in BAKED 2; the actual off-map control
 * room needs only an inward-facing solid perimeter. Normalize ONLY
 * isolated simple cycles whose owner is a referenced donor, not a
 * receptor. Wall donation still reads original[] (front/back unchanged).
 * This runs once after capture, before the normal BSP trials. */
static build_result_t normalize_control_outlines(lump_t *meta) {
    lump_t *ll=FindLevelLump("LINEDEFS"), *sl=FindLevelLump("SIDEDEFS");
    lump_t *vl=FindLevelLump("VERTEXES"), *sc=FindLevelLump("SECTORS");
    raw_linedef_t *lines;
    const raw_sidedef_t *sides;
    const raw_vertex_t *verts;
    int nl,ns,nv,nsec,i,j,changed=0;
    int *mark=NULL,*head=NULL,*count=NULL,*degree=NULL,*a=NULL,*b=NULL;
    char *copy=NULL,*line,*next;
    build_result_t result=BUILD_OK;
    if(!ll||!sl||!vl||!sc||ll->length<0||sl->length<0||vl->length<0||sc->length<0||
        ll->length%sizeof(raw_linedef_t)||sl->length%sizeof(raw_sidedef_t)||
        vl->length%sizeof(raw_vertex_t)||sc->length%sizeof(raw_sector_t)||
        meta->length<=0||!meta->data)return BUILD_OK;
    nl=ll->length/sizeof(raw_linedef_t);ns=sl->length/sizeof(raw_sidedef_t);
    nv=vl->length/sizeof(raw_vertex_t);nsec=sc->length/sizeof(raw_sector_t);
    if(nl>65535||ns>65535||nv>65535||nsec>D64_SIGNED_RECORD_LIMIT)return BUILD_OK;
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
        char command[16],receiver[32],donor[32],*end;
        long r,d;
        next=split_metadata_line(line);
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
static int set_metadata_flag(int n,char **w,unsigned char *flags,int limit,int bit) {
    int a;
    if(n!=2||(a=option_index(w[1],limit))<0||(flags[a]&bit))return 0;
    flags[a]|=bit;
    return 1;
}
static build_result_t read_metadata_options(lump_t *meta) {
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
        char *w[5],*p;int n=0,a,b;
        next=split_metadata_line(line);
        n=tokenize(line,w,5);if(n<0)goto done;
        if(!n)continue;
        if(!strcmp(w[0],"clip")){
            int bottom;
            if((n!=3&&n!=4)||(a=option_index(w[1],ns))<0||(b=option_index(w[2],8))<0||(seen_sec[a]&1))goto done;
            bottom=n==4?option_index(w[3],8):b;
            if(bottom<0)goto done;
            seen_sec[a]|=1;clip_top[a]=b;clip_bottom[a]=bottom;
        }else if(!strcmp(w[0],"blind")){
            if(!set_metadata_flag(n,w,blind_sector,ns,1))goto done;
        }else if(!strcmp(w[0],"noflats")){
            if(!set_metadata_flag(n,w,noflats_sector,ns,1))goto done;
        }else if(!strcmp(w[0],"noblockmap")||!strcmp(w[0],"mergesides")||!strcmp(w[0],"nobsp")){
            int bit=!strcmp(w[0],"noblockmap")?ENH_NO_BLOCKMAP:
                !strcmp(w[0],"mergesides")?ENH_MERGE_SIDES:ENH_NO_BSP;
            if(!set_metadata_flag(n,w,line_options,nl,bit))goto done;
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
    return error?rec_error(error):BUILD_OK;
}

/* Verify the complete envelope AND current baked geometry before restoring.
 * Refuse stale compiled geometry rather than silently discarding edits. */
static build_result_t restore_recovery(lump_t *meta) {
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
            return BUILD_BAD_ARGS;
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
    return BUILD_OK;
}
void FSWriteRecovery(FS *ctx,lump_t *meta,const uint32_t counts[4]) {
    int i,n=0; size_t size=REC_FIXED,pos; unsigned char *p;
    if(!recovery_captured)FSFail(ctx,"missing original source snapshot");
    for(i=0;i<ctx->sec.n;i++)if(ctx->anchor[i]>=0)n++;
    size+=(size_t)meta->length+(size_t)n*8;
    if(size>INT_MAX-4)FSFail(ctx,"recovery metadata too large");
    for(i=0;i<REC_COUNT;i++)if(original[i].len!=ABSENT){
        if(original[i].len>(size_t)(INT_MAX-4)-size)FSFail(ctx,"recovery metadata too large");
        size+=original[i].len;
    }
    if(size>INT_MAX-4)FSFail(ctx,"recovery metadata too large");
    p=FSAlloc(ctx,size);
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

build_result_t FalseSurfaceCheck(void) {
    lump_t *l=FindLevelLump("ENHANCED");
    if(FindLevelLump("FSURFACE"))
        return rec_error("obsolete FSURFACE authoring format; use ENHANCED FS2");
    if(!l)return BUILD_OK;
    /* A distinct destination protects the input even if a later map fails. */
    if(recovery_same_file())return rec_error("use -o with a separate output WAD");
    if(l->length>=5&&!memcmp(l->data,"BAKED",5)){
        build_result_t ret;
        if(l->length<8||memcmp(l->data,REC_PREFIX,8))
            return rec_error("legacy or unsupported baked format; use the original editable WAD");
        ret=restore_recovery(l);
        if(ret!=BUILD_OK)return ret;
    }
    if(cur_info->unbake)return BUILD_OK;
    {
        build_result_t ret=capture_recovery();
        if(ret!=BUILD_OK)return ret;
        ret=read_metadata_options(l);
        if(ret!=BUILD_OK)return ret;
        return normalize_control_outlines(l);
    }
}

int FSClipSourceValid(int source) {
    return source>=0&&source<metadata_sectors;
}
int FSClipDensity(int source,int ceiling) {
    return ceiling?clip_bottom[source]:clip_top[source];
}
