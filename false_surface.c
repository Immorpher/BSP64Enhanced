/* Experimental Doom 64 false-surface compiler.
 * The normal BSP is built first. Only marked leaves are subdivided; their
 * coincident render-only leaves hang on off-map partitions whose gameplay
 * branch points to the real leaf. Original BLOCKMAP is never rebuilt here.
 */
#include "system.h"
#include "structs.h"
#include "wad.h"
#include "false_surface.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <limits.h>

#define BLANK 58801
#define NONE 111
#define MAX_GROUPS 32
#define MAX_PLANES 8
#define MAX_POLY 256
#define GRID 8
#define NIL 65535
#define LEAF 32768
#define MAX_RECORDS 65534

typedef struct { void *p; int n, cap, size, limit; } Vec;
typedef struct { int h, top, bottom, light; } Plane;
typedef struct {
    int id, np, mins, maxs, template;
    Plane p[MAX_PLANES];
    int surfaces[MAX_PLANES+1], walls[MAX_PLANES-1], bottomwall, order[MAX_PLANES*2], no;
} Group;
typedef struct { double x,y; } Point;
typedef struct { Point p[MAX_POLY]; int n; } Poly;
typedef struct { int line, owner, source, side; } Wall;
typedef struct {
    Vec vert, line, side, sec, seg, ss, leaf, node, walls;
    const raw_seg_t *oldseg;
    const raw_subsec_t *oldss;
    const raw_node_t *oldnode;
    const unsigned char *oldleaf;
    int oldsegs, oldsubs, oldnodes, oldsecs, oldlines, oldverts, oldleafbytes;
    int *leafpos, *membership, *anchor, *localowner, *vertexhash;
    unsigned char *visited;
    Group groups[MAX_GROUPS]; int ng;
    int ax, split;
    int anchor_v1, anchor_v2;
    char *meta;
    unsigned char *reject;
    jmp_buf fail;
} FS;
static FS *ctx;
#define AT(v,T,i) (((T *)(v).p)[i])
static void fail(const char *s) { SetErrorMsg("ENHANCED (FS1): %s",s); longjmp(ctx->fail,1); }
static void *checked(size_t n) { void *p=calloc(n?n:1,1); if(!p) fail("out of memory"); return p; }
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
    if(s==NIL)return -1;
    if(s>=ctx->side.n)fail("invalid sidedef index");
    return AT(ctx->side,raw_sidedef_t,s).sector;
}
static int segowner(raw_seg_t s) {
    if(s.linedef>=ctx->oldlines||s.flip>1)fail("invalid physical seg");
    return sideowner(AT(ctx->line,raw_linedef_t,s.linedef),s.flip);
}
static void parse(lump_t *l) {
    char *q,*line,*next; Group *g=NULL; int header=0,i,j;
    ctx->meta=checked((size_t)l->length+1); memcpy(ctx->meta,l->data,l->length);
    if(memchr(ctx->meta,0,l->length))fail("embedded NUL in metadata");
    for(line=ctx->meta;line;line=next) {
        char key[32],x; int a,b,c,d,n;
        next=strchr(line,'\n');if(next)*next++=0;
        q=strchr(line,'#');if(q)*q=0;
        if(sscanf(line,"%31s",key)!=1)continue;
        if(!header){if(sscanf(line," FS1 %c",&x)!=EOF || strcmp(key,"FS1"))fail("expected FS1 header");header=1;continue;}
        if(!strcmp(key,"group")){
            if(g||ctx->ng==MAX_GROUPS||sscanf(line," %*s %d %c",&a,&x)!=1||a<1)fail("invalid group");
            for(i=0;i<ctx->ng;i++)if(ctx->groups[i].id==a)fail("duplicate group ID");
            g=&ctx->groups[ctx->ng++];g->id=a;g->mins=32767;g->maxs=-32768;g->template=-1;
        } else if(!strcmp(key,"sector")){
            if(!g||sscanf(line," %*s %d %c",&a,&x)!=1||a<0||a>=ctx->oldsecs||ctx->membership[a]>=0)fail("invalid or repeated member sector");
            ctx->membership[a]=ctx->ng-1;
            {raw_sector_t s=AT(ctx->sec,raw_sector_t,a);
             if(s.floor_h<g->mins){g->mins=s.floor_h;g->template=a;}
             if(s.ceil_h>g->maxs)g->maxs=s.ceil_h;}
        } else if(!strcmp(key,"plane")){
            n=sscanf(line," %*s %d %d %d %d %c",&a,&b,&c,&d,&x);
            if(!g||g->np==MAX_PLANES||n!=4||a<-32768||a>32767||b<0||b>65535||c<0||c>65535||d<0||d>=ctx->oldsecs)fail("invalid plane (height top-hash bottom-hash lighting-sector)");
            g->p[g->np++]=(Plane){a,b,c,d};
        } else if(!strcmp(key,"end")){
            if(!g||g->template<0||!g->np||sscanf(line," %*s %c",&x)!=EOF)fail("incomplete group");
            g=NULL;
        } else fail("unknown metadata command");
    }
    if(!header||g||!ctx->ng)fail("incomplete FS1 metadata");
    for(i=0;i<ctx->ng;i++){
        g=&ctx->groups[i];qsort(g->p,g->np,sizeof(Plane),plane_cmp);
        for(j=0;j<g->np;j++)if(g->p[j].h<=g->mins||g->p[j].h>=g->maxs||(j&&g->p[j].h==g->p[j-1].h))fail("plane heights must be distinct and inside group vertical bounds");
    }
}
static unsigned vertex_slot(raw_vertex_t v) {
    unsigned slot=((uint32_t)v.x * 2654435761u ^ (uint32_t)v.y * 2246822519u);
    /* Fixed-point integer map coordinates have zero low bits; mix high bits. */
    slot ^= slot >> 16; slot *= 0x7feb352du; slot ^= slot >> 15;
    slot &= 65535u;
    while(ctx->vertexhash[slot]){
        raw_vertex_t old=AT(ctx->vert,raw_vertex_t,ctx->vertexhash[slot]-1);
        if(old.x==v.x&&old.y==v.y)break;
        slot=(slot+1)&65535u;
    }
    return slot;
}
static int vertex(Point p) {
    raw_vertex_t v; int i; unsigned slot; double xx=p.x*65536.,yy=p.y*65536.;
    if(xx<INT32_MIN||xx>INT32_MAX||yy<INT32_MIN||yy>INT32_MAX)fail("vertex outside fixed-point range");
    v.x=(int32_t)llround(xx);v.y=(int32_t)llround(yy);
    slot=vertex_slot(v);
    if(ctx->vertexhash[slot])return ctx->vertexhash[slot]-1;
    i=append(&ctx->vert,&v);ctx->vertexhash[slot]=i+1;return i;
}
static Point point(int i) {
    raw_vertex_t v;
    if(i>=ctx->vert.n)fail("invalid vertex");
    v=AT(ctx->vert,raw_vertex_t,i);return (Point){v.x/65536.,v.y/65536.};
}
static int sector(int templ,int f,int c,int ft,int ct) {
    raw_sector_t s=AT(ctx->sec,raw_sector_t,templ);
    s.floor_h=f;s.ceil_h=c;s.floor_index=ft;s.ceiling_index=ct;
    s.special=0;s.tag=0;s.flag=0;
    return append(&ctx->sec,&s);
}
static int newline(int a,int b,int front,int back,raw_sidedef_t s,int noocc) {
    raw_sidedef_t t={0,0,BLANK,BLANK,NONE,0};
    raw_linedef_t l={0};s.sector=front;t.sector=back;
    l.start=a;l.end=b;l.flags=LINEFLAG_TWO_SIDED|(noocc?LINEFLAG_NO_OCCLUSION:0);
    l.renderflags=LINEFLAG_COLOR_BLENDING;l.textureflags=LINEFLAG_NO_BLOCKMAP;
    l.sidedef1=append(&ctx->side,&s);l.sidedef2=append(&ctx->side,&t);
    return append(&ctx->line,&l);
}
static int anchor(int owner) {
    raw_sidedef_t s={0,0,BLANK,BLANK,NONE,0};
    if(ctx->anchor[owner]<0)
        ctx->anchor[owner]=newline(ctx->anchor_v1,ctx->anchor_v2,owner,owner,s,0);
    return ctx->anchor[owner];
}
static void addwall(int li,int side,int owner,int back,raw_sidedef_t s,int noocc) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);Wall w;
    s.mid_index=NONE;
    w.line=newline(side?l.end:l.start,side?l.start:l.end,owner,back,s,noocc);
    w.owner=owner;w.source=li;w.side=side;
    append(&ctx->walls,&w);
}
static void make_donors(void) {
    int i,j,k,s;
    for(i=0;i<ctx->ng;i++){
        Group *g=&ctx->groups[i];Plane *p=g->p;int n=g->np;
        raw_sector_t template=AT(ctx->sec,raw_sector_t,g->template);
        g->surfaces[0]=sector(p[0].light,p[0].h,g->maxs,p[0].top,template.ceiling_index);
        for(j=1;j<n;j++)g->surfaces[j]=sector(p[j].light,p[j].h,p[j-1].h,p[j].top,p[j-1].bottom);
        g->surfaces[n]=sector(p[n-1].light,g->mins,p[n-1].h,BLANK,p[n-1].bottom);
        for(j=0;j<n-1;j++)g->walls[j]=sector(p[j].light,p[j+1].h,p[j].h,BLANK,BLANK);
        /* A single recessed plane could expose blocks of its submerged
           perimeter when the underside donor also owned that wall.
           KEX test 01-BottomWallFirst confirmed the independent blank-flat
           wall donor before T/U fixes both faces. Apply by topology (not
           by group ID); keep the validated multi-plane order unchanged.
           Emit only on cells that own submerged perimeter segs; the
           perimeter-only variant was also verified in KEX. */
        g->bottomwall=-1;
        if(n==1){
            g->bottomwall=sector(p[0].light,g->mins,p[0].h,BLANK,BLANK);
            g->order[g->no++]=g->bottomwall;
        }
        /* KEX-tested order: independent intermediate wall bands, top,
           bottom underside, then the shared horizontal sectors low -> high. */
        for(j=0;j<n-1;j++)g->order[g->no++]=g->walls[j];
        g->order[g->no++]=g->surfaces[0];g->order[g->no++]=g->surfaces[n];
        for(j=n-1;j>=1;j--)g->order[g->no++]=g->surfaces[j];
    }
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        int owners[2]={sideowner(l,0),sideowner(l,1)};
        for(s=0;s<2;s++){
            int f=owners[s],b=owners[1-s],si=s?l.sidedef2:l.sidedef1,gi;
            raw_sector_t fs,bs;raw_sidedef_t side,clone;Group *g;
            if(f<0||f>=ctx->oldsecs||ctx->membership[f]<0)continue;
            gi=ctx->membership[f];g=&ctx->groups[gi];
            if(b<0)fail("marked sector touches a one-sided wall; use an enclosed pool with a dry rim in this prototype");
            if(b>=ctx->oldsecs)fail("invalid back sector");
            fs=AT(ctx->sec,raw_sector_t,f);bs=AT(ctx->sec,raw_sector_t,b);
            side=AT(ctx->side,raw_sidedef_t,si);clone=side;
            if(ctx->membership[b]==gi) {
                int low=fs.floor_h<bs.floor_h,up=fs.ceil_h>bs.ceil_h;
                if(!low&&!up)continue;
                k=ctx->localowner[f];
                if(k<0)k=ctx->localowner[f]=sector(f,fs.floor_h,fs.ceil_h,BLANK,BLANK);
                if(!low)side.lower_index=BLANK;
                if(!up)side.upper_index=BLANK;
                addwall(i,s,k,b,side,1);
                if(low)clone.lower_index=BLANK;
                if(up)clone.upper_index=BLANK;
            } else {
                if(ctx->membership[b]>=0)fail("adjacent false-surface groups are not supported yet");
                if(bs.floor_h<g->p[0].h||bs.ceil_h<g->maxs||fs.floor_h!=g->mins||fs.ceil_h!=g->maxs)fail("group boundary must be a full-depth pool next to a dry rim; internal platforms may vary");
                side.upper_index=BLANK;
                addwall(i,s,g->surfaces[0],b,side,0);
                for(j=0;j<g->np-1;j++)addwall(i,s,g->walls[j],g->surfaces[j],side,1);
                addwall(i,s,g->bottomwall>=0?g->bottomwall:g->surfaces[g->np],g->surfaces[g->np-1],side,1);
                clone.lower_index=BLANK;
            }
            /* A physical sidedef may be shared by unrelated lines. Clone it
               before blanking the moved wall, preserving all other fields. */
            k=append(&ctx->side,&clone);
            if(s)AT(ctx->line,raw_linedef_t,i).sidedef2=k;
            else AT(ctx->line,raw_linedef_t,i).sidedef1=k;
        }
    }
}
static int seg(int a,int b,int li,int flip) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    Point p=point(a),q=point(b),o=point(flip?l.end:l.start);
    raw_seg_t s;
    double dist=hypot(p.x-o.x,p.y-o.y);
    if(dist>65535.)fail("seg offset exceeds format");
    s.start=a;s.end=b;s.linedef=li;s.flip=flip;
    s.angle=(unsigned short)((int)llround(atan2(q.y-p.y,q.x-p.x)*65536./6.283185307179586));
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
            q.x=round(q.x*65536.)/65536.;q.y=round(q.y*65536.)/65536.;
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
static int emit_leaf(const Poly *p,int owner,int old,int donor,int *edge) {
    raw_subsec_t src=ctx->oldss[old],out;int i,j,first=ctx->seg.n;
    if(p->n<3||area(p)<=0)fail("degenerate or counter-clockwise leaf");
    word(p->n);
    for(i=0;i<p->n;i++){
        int a=vertex(p->p[i]),b=vertex(p->p[(i+1)%p->n]),si=NIL;
        if(edge[i]>=0){
            raw_seg_t s=ctx->oldseg[edge[i]];
            if(!donor)si=seg(a,b,s.linedef,s.flip);
            else for(j=0;j<ctx->walls.n;j++){
                Wall w=AT(ctx->walls,Wall,j);
                if(w.owner==owner&&w.source==s.linedef&&w.side==s.flip){si=seg(a,b,w.line,0);break;}
            }
        }
        word(a);word(si);
    }
    if(first==ctx->seg.n){
        if(donor)seg(ctx->anchor_v1,ctx->anchor_v2,anchor(owner),0);
        else append(&ctx->seg,&ctx->oldseg[src.first]);
    }
    out.first=first;out.num=ctx->seg.n-first;
    return LEAF|append(&ctx->ss,&out);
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
static int cell(const Poly *p,int old,int owner,Group *g) {
    int edge[MAX_POLY],i,j,root,k,local=0;
    raw_subsec_t src=ctx->oldss[old];
    for(i=0;i<p->n;i++){
        edge[i]=-1;
        for(j=src.first;j<src.first+src.num;j++)if(matches(p->p[i],p->p[(i+1)%p->n],ctx->oldseg[j])){edge[i]=j;break;}
    }
    root=emit_leaf(p,owner,old,0,edge);
    for(i=g->no-1;i>=0;i--){
        if(g->order[i]==g->bottomwall&&!has_wall_edge(p,g->bottomwall,edge))continue;
        k=emit_leaf(p,g->order[i],old,1,edge);
        root=node(ctx->split,0,0,256,k,root,p,p);
    }
    if(ctx->localowner[owner]>=0){
        for(i=0;i<p->n&&!local;i++)if(edge[i]>=0){
            raw_seg_t s=ctx->oldseg[edge[i]];
            for(j=0;j<ctx->walls.n;j++){
                Wall w=AT(ctx->walls,Wall,j);
                if(w.owner==ctx->localowner[owner]&&w.source==s.linedef&&w.side==s.flip){local=1;break;}
            }
        }
        if(local){k=emit_leaf(p,ctx->localowner[owner],old,1,edge);root=node(ctx->split,0,0,256,k,root,p,p);}
    }
    return root;
}
static int grid(const Poly *p,int old,int o,Group *g) {
    raw_bbox_t b=bbox(p);int axis,k;
    if(cur_comms->cancelled)fail("build cancelled");
    for(k=0;k<2;k++){
        int lo,hi,cut,r,l;Poly rp,lp;
        axis=(b.maxy-b.miny>b.maxx-b.minx)?1:0;axis^=k;
        lo=axis?b.miny:b.minx;hi=axis?b.maxy:b.maxx;
        cut=(int)floor(((lo+hi)/2.)/GRID)*GRID;
        if(cut<=lo)cut=(int)floor(lo/(double)GRID)*GRID+GRID;
        if(cut>=hi)continue;
        splitpoly(p,axis,cut,&rp,&lp);
        if(rp.n<3||lp.n<3||area(&rp)<=1e-10||area(&lp)<=1e-10)continue;
        r=grid(&rp,old,o,g);l=grid(&lp,old,o,g);
        return axis?node(0,cut,256,0,r,l,&rp,&lp):node(cut,0,0,256,r,l,&rp,&lp);
    }
    return cell(p,old,o,g);
}
static int readword(int pos) {
    const unsigned char *p=ctx->oldleaf+pos;
    if(pos<0||pos+2>ctx->oldleafbytes)fail("invalid LEAFS record");
    return p[0]|p[1]<<8;
}
static int tree(int idx,int depth) {
    if(depth>128)fail("source tree too deep for experimental pass");
    if(idx&LEAF){
        int old=idx&32767,o,i,pos,n;
        raw_subsec_t s,t;Poly p;
        if(old>=ctx->oldsubs)fail("invalid source subsector");
        s=ctx->oldss[old];
        if(!s.num||s.first+s.num>ctx->oldsegs)fail("invalid source seg range");
        o=segowner(ctx->oldseg[s.first]);if(o<0||o>=ctx->oldsecs)fail("invalid owner");
        ctx->visited[o]=1;
        pos=ctx->leafpos[old];n=readword(pos);pos+=2;
        if(ctx->membership[o]<0){
            t.first=ctx->seg.n;t.num=s.num;
            for(i=0;i<s.num;i++)append(&ctx->seg,&ctx->oldseg[s.first+i]);
            word(n);
            for(i=0;i<n;i++){
                int vi=readword(pos+4*i),si=readword(pos+4*i+2);word(vi);
                if(si==NIL)word(NIL);
                else {if(si<s.first||si>=s.first+s.num)fail("leaf seg not in source subsector");word(t.first+si-s.first);}
            }
            return LEAF|append(&ctx->ss,&t);
        }
        if(n<3||n>MAX_POLY)fail("invalid target polygon");
        p.n=0;
        for(i=0;i<n;i++)addpoint(&p,point(readword(pos+4*i)));
        if(p.n>1&&same(p.p[0],p.p[p.n-1]))p.n--;
        if(p.n<3||area(&p)<=0)fail("invalid source polygon winding");
        for(i=s.first;i<s.first+s.num;i++)if(segowner(ctx->oldseg[i])!=o)fail("mixed physical sector ownership; check map geometry");
        return grid(&p,old,o,&ctx->groups[ctx->membership[o]]);
    } else {
        raw_node_t n;
        if(idx>=ctx->oldnodes)fail("invalid source node");
        n=ctx->oldnode[idx];
        if((!(n.right&LEAF)&&n.right>=idx)||(!(n.left&LEAF)&&n.left>=idx))fail("invalid source node order");
        n.right=tree(n.right,depth+1);n.left=tree(n.left,depth+1);
        return append(&ctx->node,&n);
    }
}
static void compile(lump_t *meta) {
    int i,pos=0,minx=32767,maxx=-32768,miny=32767,maxy=-32768,oldreject,root;
    const unsigned char *reject;
    load(&ctx->vert,"VERTEXES",sizeof(raw_vertex_t),32768);
    load(&ctx->line,"LINEDEFS",sizeof(raw_linedef_t),MAX_RECORDS);
    load(&ctx->side,"SIDEDEFS",sizeof(raw_sidedef_t),MAX_RECORDS);
    load(&ctx->sec,"SECTORS",sizeof(raw_sector_t),32767);
    ctx->oldsecs=ctx->sec.n;ctx->oldlines=ctx->line.n;ctx->oldverts=ctx->vert.n;
    ctx->oldseg=input("SEGS",sizeof(raw_seg_t),&ctx->oldsegs);
    ctx->oldss=input("SSECTORS",sizeof(raw_subsec_t),&ctx->oldsubs);
    ctx->oldnode=input("NODES",sizeof(raw_node_t),&ctx->oldnodes);
    ctx->oldleaf=input("LEAFS",1,&ctx->oldleafbytes);
    init(&ctx->seg,sizeof(raw_seg_t),MAX_RECORDS);init(&ctx->ss,sizeof(raw_subsec_t),32767);
    init(&ctx->node,sizeof(raw_node_t),32767);init(&ctx->leaf,2,INT_MAX/4);init(&ctx->walls,sizeof(Wall),MAX_RECORDS);
    ctx->membership=checked(ctx->oldsecs*sizeof(int));
    ctx->visited=checked(ctx->oldsecs);ctx->vertexhash=checked(65536*sizeof(int));
    ctx->localowner=checked(ctx->oldsecs*sizeof(int));ctx->anchor=checked(32768*sizeof(int));
    for(i=0;i<ctx->oldsecs;i++)ctx->membership[i]=ctx->localowner[i]=-1;
    for(i=0;i<32768;i++)ctx->anchor[i]=-1;
    parse(meta);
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
    ctx->leafpos=checked(ctx->oldsubs*sizeof(int));
    for(i=0;i<ctx->oldsubs;i++){
        int n=readword(pos);ctx->leafpos[i]=pos;
        if(n>(ctx->oldleafbytes-pos-2)/4)fail("truncated LEAFS");
        pos+=2+4*n;
    }
    if(pos!=ctx->oldleafbytes||!ctx->oldsubs)fail("LEAFS count mismatch");
    root=tree(ctx->oldnodes?ctx->oldnodes-1:LEAF,0);
    if(root!=ctx->node.n-1||ctx->node.n+1!=ctx->ss.n)fail("bad baked tree root");
    for(i=0;i<ctx->oldsecs;i++)if(ctx->membership[i]>=0&&!ctx->visited[i])
        fail("marked sector has no source BSP leaf");
    reject=input("REJECT",1,&oldreject);
    {size_t bits=(size_t)ctx->sec.n*ctx->sec.n;int a,b;
     ctx->reject=checked((bits+7)/8);
     for(a=0;a<ctx->oldsecs;a++)for(b=0;b<ctx->oldsecs;b++){
         size_t old=(size_t)a*ctx->oldsecs+b,now=(size_t)a*ctx->sec.n+b;
         if(old/8<(size_t)oldreject&&(reject[old/8]&(1<<(old%8))))ctx->reject[now/8]|=1<<(now%8);
     }
     AppendLevelLump(CreateLevelLump("REJECT"),ctx->reject,(bits+7)/8);}
    put("VERTEXES",&ctx->vert);put("LINEDEFS",&ctx->line);put("SIDEDEFS",&ctx->side);put("SECTORS",&ctx->sec);
    put("SEGS",&ctx->seg);put("SSECTORS",&ctx->ss);put("LEAFS",&ctx->leaf);put("NODES",&ctx->node);
    /* Migrate source maps using the old prototype name.  Do not retain
       editable directives in the baked WAD under either name. */
    if(!strcmp(meta->name,"FSURFACE"))memcpy(meta->name,"ENHANCED",sizeof("ENHANCED"));
    AppendLevelLump(CreateLevelLump("ENHANCED"),"BAKED 1\n",8);
    PrintMsg("ENHANCED (FS1): baked %d groups, %d subsectors, %d segs, %d render sectors\n",
             ctx->ng,ctx->ss.n,ctx->seg.n,ctx->sec.n-ctx->oldsecs);
}
glbsp_ret_e FalseSurfaceCheck(void) {
    lump_t *l=FindLevelLump("ENHANCED"), *legacy=FindLevelLump("FSURFACE");
    if(l&&legacy){
        SetErrorMsg("ENHANCED (FS1): both ENHANCED and legacy FSURFACE are present; keep only one");
        return GLBSP_E_BadArgs;
    }
    if(!l)l=legacy;
    if(!l)return GLBSP_E_OK;
    if(l->length>=5&&!memcmp(l->data,"BAKED",5)){SetErrorMsg("ENHANCED (FS1): already baked; rebuild from the editable source WAD");return GLBSP_E_BadArgs;}
    /* For metadata maps, never overwrite the only editable copy. */
    if(cur_info->same_filenames){SetErrorMsg("ENHANCED (FS1): use -o with a separate output WAD");return GLBSP_E_BadArgs;}
    return GLBSP_E_OK;
}
glbsp_ret_e FalseSurfaceBuild(void) {
    lump_t *meta=FindLevelLump("ENHANCED");int bad;
    if(!meta)meta=FindLevelLump("FSURFACE");
    if(!meta)return GLBSP_E_OK;
    { uint16_t endian=1;
      if(*(unsigned char *)&endian!=1||sizeof(raw_vertex_t)!=8||sizeof(raw_sidedef_t)!=12||
         sizeof(raw_sector_t)!=24||sizeof(raw_linedef_t)!=16||sizeof(raw_seg_t)!=12||
         sizeof(raw_subsec_t)!=4||sizeof(raw_node_t)!=28){
          SetErrorMsg("ENHANCED (FS1): unsupported host byte order or packed record layout");return GLBSP_E_BadArgs;
      }
    }
    ctx=calloc(1,sizeof(*ctx));
    if(!ctx){SetErrorMsg("ENHANCED (FS1): out of memory");return GLBSP_E_BadArgs;}
    bad=setjmp(ctx->fail);
    if(!bad)compile(meta);
    free(ctx->vert.p);free(ctx->line.p);free(ctx->side.p);free(ctx->sec.p);free(ctx->seg.p);free(ctx->ss.p);
    free(ctx->leaf.p);free(ctx->node.p);free(ctx->walls.p);free(ctx->leafpos);free(ctx->membership);
    free(ctx->anchor);free(ctx->localowner);free(ctx->meta);free(ctx->reject);
    free(ctx->visited);free(ctx->vertexhash);free(ctx);ctx=NULL;
    return bad?GLBSP_E_BadArgs:GLBSP_E_OK;
}
