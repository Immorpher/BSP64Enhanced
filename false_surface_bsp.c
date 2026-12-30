/* Physical backing, clip-grid subdivision, render ordering, and BSP leaves. */
#include "system.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <math.h>

#define MAX_POLY 256

typedef struct { Point p[MAX_POLY]; int n; } Poly;
typedef struct {
    int n, max_density, active[8];
    GridCap *caps;
} GridPlan;
static int segowner(FS *ctx,raw_seg_t s) {
    if(s.linedef>=ctx->oldlines||s.flip>1)FSFail(ctx,"invalid physical seg");
    return FSSideOwner(ctx,AT(ctx->line,raw_linedef_t,s.linedef),s.flip);
}
static int cap_rank(FS *ctx,int owner) {
    raw_sector_t s=AT(ctx->sec,raw_sector_t,owner);
    int floor=D64TextureVisible(s.floor_index),ceil=D64TextureVisible(s.ceiling_index);
    if(!floor&&!ceil)return 0;
    if(floor&&ceil)FSFail(ctx,"cap sort requires separate face owners");
    return floor?1:2;
}
static int cap_compare(FS *ctx,int a,int b) {
    int aa=cap_rank(ctx,a),bb=cap_rank(ctx,b);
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
static int donor_density(FS *ctx,int source,int *requested) {
    const raw_sector_t *s=&ctx->author_secs[source];
    int top=FSClipDensity(source,0),bottom=FSClipDensity(source,1);
    *requested=maxheight(*requested,maxheight(top,bottom));
    if(!s->tag&&!s->special&&!FSIsReceptor(ctx,source)) {
        if(!D64TextureVisible(s->floor_index))top=0;
        if(!D64TextureVisible(s->ceiling_index))bottom=0;
    }
    return maxheight(top,bottom);
}
static void blank_floor(raw_sector_t *s) {
    s->floor_index=D64_TEXHASH_BLANK;
    s->flag &= ~SECTORFLAG_LIQUID;
}
void FSPrepareBacking(FS *ctx) {
    int i,j,reduced=0;
    ctx->backing=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(int));
    ctx->density=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(int));
    ctx->sorted_backing_floor=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(int));
    ctx->sorted_backing_ceiling=FSAlloc(ctx,(size_t)ctx->oldsecs*sizeof(int));
    for(i=0;i<ctx->oldsecs;i++){
        raw_sector_t old=AT(ctx->sec,raw_sector_t,i);
        int requested=0,physical_floor=0,physical_ceiling=0;
        ctx->backing[i]=-1;
        ctx->sorted_backing_floor[i]=ctx->sorted_backing_ceiling[i]=-1;
        if(!FSIsReceptor(ctx,i))continue;
        for(j=0;j<ctx->refs[i].n;j++){
            int d=donor_density(ctx,ctx->refs[i].ref[j].donor,&requested);
            if(d>ctx->density[i])ctx->density[i]=d;
        }
        for(j=0;j<ctx->volumes[i].n;j++){
            int d=donor_density(ctx,ctx->volumes[i].v[j].donor,&requested);
            if(d>ctx->density[i])ctx->density[i]=d;
        }
        if(ctx->density[i]<requested)reduced++;
        ctx->backing[i]=FSCreateSector(ctx,i,old.floor_h,old.ceil_h,old.floor_index,old.ceiling_index);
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
                else ctx->sorted_backing_floor[i]=FSCreateSector(ctx,i,old.floor_h,old.ceil_h,old.floor_index,D64_TEXHASH_BLANK);
                blank_floor(&AT(ctx->sec,raw_sector_t,ctx->backing[i]));
                ctx->sorted_backing_faces++;
            }
            if(ceil_conflict&&D64TextureVisible(old.ceiling_index)){
                if(nearest_ceiling)physical_ceiling=1;
                else ctx->sorted_backing_ceiling[i]=FSCreateSector(ctx,i,old.floor_h,old.ceil_h,D64_TEXHASH_BLANK,old.ceiling_index);
                AT(ctx->sec,raw_sector_t,ctx->backing[i]).ceiling_index=D64_TEXHASH_BLANK;
                ctx->sorted_backing_faces++;
            }
        }
        /* A closest native face can reuse the physical leaf, already
           inside all render-only caps. Only use an independent sorted cap
           where there is another donated face in front of it. */
        if(!physical_floor)blank_floor(&AT(ctx->sec,raw_sector_t,i));
        if(!physical_ceiling)AT(ctx->sec,raw_sector_t,i).ceiling_index=D64_TEXHASH_BLANK;
    }
    if(reduced)PrintMsg("ENHANCED: skipped unnecessary blank-face clip grid density on %d receptor sectors\n",reduced);
}
static int seg(FS *ctx,int a,int b,int li,int flip) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    Point p=FSPoint(ctx,a),q=FSPoint(ctx,b),o=FSPoint(ctx,flip?l.end:l.start);
    raw_seg_t s;
    double dist=hypot(p.x-o.x,p.y-o.y);
    if(dist>65535.)FSFail(ctx,"seg offset exceeds format");
    s.start=a;s.end=b;s.linedef=li;s.flip=flip;
    s.angle=(unsigned short)((int)llround(atan2(q.y-p.y,q.x-p.x)*D64_ANGLE_TURN/6.283185307179586));
    s.dist=(unsigned short)llround(dist);return FSVecAppend(ctx,&ctx->seg,&s);
}
static void word(FS *ctx,int n) { uint16_t w=n;FSVecAppend(ctx,&ctx->leaf,&w); }
static raw_bbox_t bbox(FS *ctx,const Poly *p) {
    double x0=p->p[0].x,x1=x0,y0=p->p[0].y,y1=y0;int i;
    for(i=1;i<p->n;i++){
        Point q=p->p[i];if(q.x<x0)x0=q.x;if(q.x>x1)x1=q.x;if(q.y<y0)y0=q.y;if(q.y>y1)y1=q.y;
    }
    if(floor(x0)<-32768||ceil(x1)>32767||floor(y0)<-32768||ceil(y1)>32767)FSFail(ctx,"polygon bbox outside node range");
    return (raw_bbox_t){ceil(y1),floor(y0),floor(x0),ceil(x1)};
}
static double area(const Poly *p) {
    double a=0;int i;
    for(i=0;i<p->n;i++){Point u=p->p[i],v=p->p[(i+1)%p->n];a+=u.x*v.y-u.y*v.x;}
    return -a/2;
}
static int same(Point a,Point b) { return fabs(a.x-b.x)<1e-9&&fabs(a.y-b.y)<1e-9; }
static void addpoint(FS *ctx,Poly *p,Point q) {
    if(p->n&&same(p->p[p->n-1],q))return;
    if(p->n==MAX_POLY)FSFail(ctx,"polygon has too many vertices");
    p->p[p->n++]=q;
}
static void splitpoly(FS *ctx,const Poly *p,int axis,int cut,Poly *r,Poly *l) {
    int i;r->n=l->n=0;
    for(i=0;i<p->n;i++){
        Point a=p->p[i],b=p->p[(i+1)%p->n];
        double sa=axis?a.y-cut:a.x-cut,sb=axis?b.y-cut:b.x-cut;
        if(axis){sa=-sa;sb=-sb;}
        if(sa>=0)addpoint(ctx,r,a);
        if(sa<=0)addpoint(ctx,l,a);
        if(sa*sb<0){
            double t=sa/(sa-sb);Point q={a.x+t*(b.x-a.x),a.y+t*(b.y-a.y)};
            if(axis)q.y=cut;else q.x=cut;
            q.x=round(q.x*D64_FIXED_SCALE)/D64_FIXED_SCALE;q.y=round(q.y*D64_FIXED_SCALE)/D64_FIXED_SCALE;
            addpoint(ctx,r,q);addpoint(ctx,l,q);
        }
    }
    if(r->n>1&&same(r->p[0],r->p[r->n-1]))r->n--;
    if(l->n>1&&same(l->p[0],l->p[l->n-1]))l->n--;
}
static int matches(FS *ctx,Point a,Point b,raw_seg_t s) {
    Point u=FSPoint(ctx,s.start),v=FSPoint(ctx,s.end);double dx=v.x-u.x,dy=v.y-u.y,len=hypot(dx,dy),da,db;
    if(len<1e-8)return 0;
    if(fabs((a.x-u.x)*dy-(a.y-u.y)*dx)/len>0.0002||fabs((b.x-u.x)*dy-(b.y-u.y)*dx)/len>0.0002)return 0;
    da=((a.x-u.x)*dx+(a.y-u.y)*dy)/len;db=((b.x-u.x)*dx+(b.y-u.y)*dy)/len;
    return da>=-0.0002&&db<=len+0.0002&&db>da;
}
/* Consider only real static receiver cells with
 * blanked native faces and their independent native backing preserved.
 * No authoring geometry, BSP partition, wall, or animated face changes. */
static int compact_grid_cell(FS *ctx,int owner,int donor) {
    const raw_sector_t *src,*baked;
    if(donor||owner<0||owner>=ctx->oldsecs||ctx->backing[owner]<0||!ctx->density[owner])return 0;
    src=&ctx->author_secs[owner];
    baked=&AT(ctx->sec,raw_sector_t,owner);
    return FSStaticHelperSector(src)&&
           baked->floor_index==D64_TEXHASH_BLANK&&baked->ceiling_index==D64_TEXHASH_BLANK;
}
static int wall_matches(const Wall *w,int owner,raw_seg_t s) {
    return w->owner==owner&&w->source==s.linedef&&w->side==s.flip;
}
static int emit_subsector(FS *ctx,int first,int count) {
    raw_subsec_t out;
    out.first=first;out.num=count;
    return D64_NODE_SUBSECTOR_FLAG|FSVecAppend(ctx,&ctx->ss,&out);
}
static int emit_leaf(FS *ctx,const Poly *p,int owner,int old,int donor,int *edge) {
    raw_subsec_t src=ctx->oldss[old];int i,j,first=ctx->seg.n;
    int compact=compact_grid_cell(ctx,owner,donor);
    if(p->n<3||area(p)<=0)FSFail(ctx,"degenerate or counter-clockwise leaf");
    word(ctx,p->n);
    for(i=0;i<p->n;i++){
        int a=FSVertex(ctx,p->p[i]),b=FSVertex(ctx,p->p[(i+1)%p->n]),si=D64_NO_INDEX;
        if(edge[i]>=0){
            raw_seg_t s=ctx->oldseg[edge[i]];
            if(!donor) {
                int physical=ctx->physical_alias[s.linedef];
                si=seg(ctx,a,b,physical>=0?physical:s.linedef,s.flip);
            }
            else for(j=0;j<ctx->walls.n;j++){
                Wall *w=&AT(ctx->walls,Wall,j);
                if(wall_matches(w,owner,s)){
                    Point u=FSPoint(ctx,a),v=FSPoint(ctx,b);
                    si=seg(ctx,a,b,w->line,0);
                    if(w->standalone&&ctx->volume_edge[w->source])
                        w->covered_length+=hypot(v.x-u.x,v.y-u.y);
                    break;
                }
            }
        }
        word(ctx,a);word(ctx,si);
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
                ctx->anchor_seg[owner]=seg(ctx,ctx->anchor_v1,ctx->anchor_v2,FSAnchor(ctx,owner),0)+1;
            else ctx->reused_anchor_segs++;
            return emit_subsector(ctx,ctx->anchor_seg[owner]-1,1);
        }
        /* Each interior cell uses the same original SEG as an ownership
           reference, not as a wall LEAFS entry. Reuse only within this
           independent ownership-only pool; a genuine wall SEG always
           retains its own copy, including its mutable rendering flags.
           The R_AddLine call sequence and source SEG data stay the same. */
        if(compact){
            int *slot=&ctx->borrowed_grid_seg[src.first];
            if(!*slot)*slot=FSVecAppend(ctx,&ctx->seg,&s)+1;
            else ctx->reused_borrowed_grid_segs++;
            return emit_subsector(ctx,*slot-1,1);
        }
        FSVecAppend(ctx,&ctx->seg,&s);
    }
    return emit_subsector(ctx,first,ctx->seg.n-first);
}
static int node(FS *ctx,int x,int y,int dx,int dy,int r,int l,const Poly *rp,const Poly *lp) {
    raw_node_t n={0};n.x=x;n.y=y;n.dx=dx;n.dy=dy;n.right=r;n.left=l;n.b1=bbox(ctx,rp);n.b2=bbox(ctx,lp);
    return FSVecAppend(ctx,&ctx->node,&n);
}
/* Wrap the existing tree in a render-only leaf. The off-map partition
 * keeps native physical lookup in the original branch. */
static int append_render_leaf(FS *ctx,const Poly *p,int old,int *edge,int owner,int root) {
    int k=emit_leaf(ctx,p,owner,old,1,edge);
    return node(ctx,ctx->split,0,0,256,k,root,p,p);
}
/* A blank-flat wall donor needs a render leaf only when this cell
   contains an original boundary edge assigned to that donor. */
static int has_wall_edge(FS *ctx,const Poly *p,int owner,const int *edge) {
    int i,j;
    for(i=0;i<p->n;i++)if(edge[i]>=0){
        raw_seg_t s=ctx->oldseg[edge[i]];
        for(j=0;j<ctx->walls.n;j++){
            if(wall_matches(&AT(ctx->walls,Wall,j),owner,s))return 1;
        }
    }
    return 0;
}
static void region_edges(FS *ctx,const Poly *p,int old,int *edge) {
    int i,j;raw_subsec_t src=ctx->oldss[old];
    for(i=0;i<p->n;i++){
        edge[i]=-1;
        for(j=src.first;j<src.first+src.num;j++)
            if(matches(ctx,p->p[i],p->p[(i+1)%p->n],ctx->oldseg[j])){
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
static GridPlan make_grid_plan(FS *ctx,int o,Group *g) {
    VolumeSet *vols=&ctx->volumes[o];
    GridPlan plan={0};
    int i,j,limit=(g?g->no:0)+2*vols->n,last[3]={0,0,0};
    plan.max_density=FSIsReceptor(ctx,o)?ctx->density[o]:0;
    plan.active[0]=1;
    plan.active[plan.max_density]=1;
    if(ctx->sorted_backing_floor[o]>=0)limit++;
    if(ctx->sorted_backing_ceiling[o]>=0)limit++;
    if(!limit)return plan;
    ctx->grid_caps=FSAlloc(ctx,(size_t)limit*sizeof(*ctx->grid_caps));
    plan.caps=ctx->grid_caps;
    if(g)for(i=0;i<g->no;i++){
        int owner=g->order[i];
        plan.caps[plan.n++]=(GridCap){owner,cap_rank(ctx,owner),0};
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
        while(j&&cap_compare(ctx,plan.caps[j-1].owner,cap.owner)>0){
            plan.caps[j]=plan.caps[j-1];j--;
        }
        plan.caps[j]=cap;
    }
    for(i=0;i<plan.n;i++){
        GridCap *cap=&plan.caps[i];
        int d=0;
        if(cap->rank){
            int source=ctx->sector_source[cap->owner];
            if(!FSClipSourceValid(source))FSFail(ctx,"invalid cap density source");
            /* Start native occluding faces ungridded. Promote only as far
               as the preceding same-facing donated cap requires. */
            if(cap->owner!=ctx->sorted_backing_floor[o]&&
               cap->owner!=ctx->sorted_backing_ceiling[o])
                d=FSClipDensity(source,cap->rank!=1);
            if(d<last[cap->rank])d=last[cap->rank];
            last[cap->rank]=d;
        }
        if(d>plan.max_density)FSFail(ctx,"cap density exceeds physical tier");
        cap->density=d;
        plan.active[d]=1;
    }
    return plan;
}
static int append_grid_caps(FS *ctx,const Poly *p,int old,int *edge,
                            const GridPlan *plan,int density,int root) {
    int i;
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
           ts.floor_h>=bs.ceil_h&&FSStaticHelperSector(&ctx->author_secs[source])&&!FSIsReceptor(ctx,source)&&
           !has_wall_edge(ctx,p,top.owner,edge)&&!has_wall_edge(ctx,p,bot.owner,edge)){
            int owner=ctx->paired_cap_owner[top.owner]-1;
            if(owner<0){
                owner=FSCreateSector(ctx,source,ts.floor_h,bs.ceil_h,ts.floor_index,bs.ceiling_index);
                ctx->paired_cap_owner[top.owner]=owner+1;
                /* Equal/inverted sector heights must not make the
                   off-map ownership anchor behave like an occluder. */
                ctx->paired_cap_sector[owner]=1;
            }
            root=append_render_leaf(ctx,p,old,edge,owner,root);
            ctx->paired_cap_cells++;
            paired=1;
        }
    }
    for(i=plan->n-1-2*paired;i>=0;i--){
        GridCap cap=plan->caps[i];
        if(cap.density!=density)continue;
        if(!cap.rank&&!has_wall_edge(ctx,p,cap.owner,edge))continue;
        root=append_render_leaf(ctx,p,old,edge,cap.owner,root);
    }
    return root;
}
static int append_grid_bands(FS *ctx,const Poly *p,int old,int *edge,int root) {
    int i,j;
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
                root=append_render_leaf(ctx,p,old,edge,b->owner,root);
                b->covered=1;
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
static int grid(FS *ctx,const Poly *p,int old,int o,Group *g,const GridPlan *plan,int density) {
    raw_bbox_t b=bbox(ctx,p);int axis,k,edge[MAX_POLY],root;
    int spacing=density?(256>>density):0;
    if(cur_comms->cancelled)FSFail(ctx,"build cancelled");
    if(spacing&&!g&&!ctx->volumes[o].n){
        raw_subsec_t src=ctx->oldss[old];int i,j,visible=0;
        for(i=0;i<p->n&&!visible;i++)for(j=src.first;j<src.first+src.num;j++){
            raw_seg_t seg=ctx->oldseg[j];int w;
            for(w=ctx->bandhead[seg.linedef];w>=0;w=ctx->bandnext[w])
                if(AT(ctx->walls,Wall,w).side==seg.flip&&matches(ctx,p->p[i],p->p[(i+1)%p->n],seg)){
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
        splitpoly(ctx,p,axis,cut,&rp,&lp);
        if(rp.n<3||lp.n<3||area(&rp)<=1e-10||area(&lp)<=1e-10)continue;
        r=grid(ctx,&rp,old,o,g,plan,density);
        l=grid(ctx,&lp,old,o,g,plan,density);
        return axis?node(ctx,0,cut,256,0,r,l,&rp,&lp):node(ctx,cut,0,0,256,r,l,&rp,&lp);
    }
    if(density==plan->max_density){
        region_edges(ctx,p,old,edge);
        root=emit_leaf(ctx,p,o,old,0,edge);
    }else{
        for(k=density+1;k<=plan->max_density&&!plan->active[k];k++);
        if(k>plan->max_density)FSFail(ctx,"missing physical grid tier");
        root=grid(ctx,p,old,o,g,plan,k);
        region_edges(ctx,p,old,edge);
    }
    root=append_grid_caps(ctx,p,old,edge,plan,density,root);
    return density==0?append_grid_bands(ctx,p,old,edge,root):root;
}
static int region(FS *ctx,const Poly *p,int old,int o,Group *g) {
    GridPlan plan=make_grid_plan(ctx,o,g);
    int root,edge[MAX_POLY],d;
    for(d=0;d<plan.max_density&&!plan.active[d];d++);
    root=grid(ctx,p,old,o,g,&plan,d);
    free(ctx->grid_caps);ctx->grid_caps=NULL;
    region_edges(ctx,p,old,edge);
    if(ctx->backing[o]>=0){
        root=append_render_leaf(ctx,p,old,edge,ctx->backing[o],root);
    }
    if(g&&ctx->localowner[o]>=0&&has_wall_edge(ctx,p,ctx->localowner[o],edge)){
        root=append_render_leaf(ctx,p,old,edge,ctx->localowner[o],root);
    }
    return root;
}
static int readword(FS *ctx,int pos) {
    const unsigned char *p=ctx->oldleaf+pos;
    if(pos<0||pos+2>ctx->oldleafbytes)FSFail(ctx,"invalid LEAFS record");
    return p[0]|p[1]<<8;
}
static void read_region_polygon(FS *ctx,Poly *p,int pos,int n,raw_subsec_t s,int owner,int band) {
    int i;
    if(n<3||n>MAX_POLY)FSFail(ctx,band?"invalid standalone wall polygon":"invalid target polygon");
    p->n=0;
    for(i=0;i<n;i++)addpoint(ctx,p,FSPoint(ctx,readword(ctx,pos+4*i)));
    if(p->n>1&&same(p->p[0],p->p[p->n-1]))p->n--;
    if(p->n<3||area(p)<=0)FSFail(ctx,band?"invalid standalone wall polygon winding":"invalid source polygon winding");
    for(i=s.first;i<s.first+s.num;i++)if(segowner(ctx,ctx->oldseg[i])!=owner)
        FSFail(ctx,band?"mixed standalone wall sector ownership":"mixed physical sector ownership; check map geometry");
}
static int tree(FS *ctx,int idx,int depth) {
    if(depth>128)FSFail(ctx,"source tree too deep for experimental pass");
    if(idx&D64_NODE_SUBSECTOR_FLAG){
        int old=idx&D64_NODE_INDEX_MASK,o,i,pos,n;
        raw_subsec_t s,t;Poly p;
        if(old>=ctx->oldsubs)FSFail(ctx,"invalid source subsector");
        s=ctx->oldss[old];
        if(!s.num||s.first+s.num>ctx->oldsegs)FSFail(ctx,"invalid source seg range");
        o=segowner(ctx,ctx->oldseg[s.first]);if(o<0||o>=ctx->oldsecs)FSFail(ctx,"invalid owner");
        ctx->visited[o]=1;
        pos=ctx->leafpos[old];n=readword(ctx,pos);pos+=2;
        if(ctx->membership[o]<0){
            int band=ctx->volumes[o].n!=0;
            if(ctx->bandhead){
                for(i=s.first;i<s.first+s.num&&!band;i++){
                    raw_seg_t seg=ctx->oldseg[i];int w;
                    if(seg.linedef>=ctx->oldlines)FSFail(ctx,"invalid source seg linedef");
                    for(w=ctx->bandhead[seg.linedef];w>=0;w=ctx->bandnext[w])
                        if(AT(ctx->walls,Wall,w).side==seg.flip){band=1;break;}
                }
            }
            if(band){
                read_region_polygon(ctx,&p,pos,n,s,o,1);
                return region(ctx,&p,old,o,NULL);
            }
            t.first=ctx->seg.n;t.num=s.num;
            for(i=0;i<s.num;i++)FSVecAppend(ctx,&ctx->seg,&ctx->oldseg[s.first+i]);
            word(ctx,n);
            for(i=0;i<n;i++){
                int vi=readword(ctx,pos+4*i),si=readword(ctx,pos+4*i+2);word(ctx,vi);
                if(si==D64_NO_INDEX)word(ctx,D64_NO_INDEX);
                else {if(si<s.first||si>=s.first+s.num)FSFail(ctx,"leaf seg not in source subsector");word(ctx,t.first+si-s.first);}
            }
            return emit_subsector(ctx,t.first,t.num);
        }
        read_region_polygon(ctx,&p,pos,n,s,o,0);
        return region(ctx,&p,old,o,&ctx->groups[ctx->membership[o]]);
    } else {
        raw_node_t n;
        if(idx>=ctx->oldnodes)FSFail(ctx,"invalid source node");
        n=ctx->oldnode[idx];
        if((!(n.right&D64_NODE_SUBSECTOR_FLAG)&&n.right>=idx)||(!(n.left&D64_NODE_SUBSECTOR_FLAG)&&n.left>=idx))FSFail(ctx,"invalid source node order");
        n.right=tree(ctx,n.right,depth+1);n.left=tree(ctx,n.left,depth+1);
        return FSVecAppend(ctx,&ctx->node,&n);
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
static void preserve_slide_angles(FS *ctx) {
    int i;
    ctx->slide_angles=FSAlloc(ctx,(size_t)ctx->oldlines*sizeof(int));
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
            FSVecAppend(ctx,&ctx->seg,&s);
        ctx->slide_angles[s.linedef]=-1;
    }
    free(ctx->slide_angles);ctx->slide_angles=NULL;
}

void FSBuildTree(FS *ctx) {
    int i,pos=0,root;
    ctx->leafpos=FSAlloc(ctx,ctx->oldsubs*sizeof(int));
    for(i=0;i<ctx->oldsubs;i++){
        int n=readword(ctx,pos);ctx->leafpos[i]=pos;
        if(n>(ctx->oldleafbytes-pos-2)/4)FSFail(ctx,"truncated LEAFS");
        pos+=2+4*n;
    }
    if(pos!=ctx->oldleafbytes||!ctx->oldsubs)FSFail(ctx,"LEAFS count mismatch");
    root=tree(ctx,ctx->oldnodes?ctx->oldnodes-1:D64_NODE_SUBSECTOR_FLAG,0);
    if(root!=ctx->node.n-1||ctx->node.n+1!=ctx->ss.n)FSFail(ctx,"bad baked tree root");
    preserve_slide_angles(ctx);
    for(i=0;i<ctx->walls.n;i++){
        Wall w=AT(ctx->walls,Wall,i);
        if(w.standalone&&!w.covered)FSFail(ctx,"standalone receptor has no matching visible BSP edge");
        if(w.standalone&&ctx->volume_edge[w.source]){
            raw_linedef_t l=AT(ctx->line,raw_linedef_t,w.line);
            Point a=FSPoint(ctx,l.start),b=FSPoint(ctx,l.end);
            double length=hypot(b.x-a.x,b.y-a.y);
            if(fabs(w.covered_length-length)>0.001+length*0.00001)
                FSFail(ctx,"volume wall BSP coverage is incomplete or duplicated");
        }
    }
    for(i=0;i<ctx->oldsecs;i++)if((ctx->membership[i]>=0||ctx->volumes[i].n)&&!ctx->visited[i])
        FSFail(ctx,"marked sector has no source BSP leaf");
}
