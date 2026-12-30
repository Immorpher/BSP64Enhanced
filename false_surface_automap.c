/* Textured automap: reuse existing floor ownership anchors. No new
 * vertices, sectors, sides, lines, segs, nodes or polygon entries. */
#include "system.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

enum { MAP_VISIBLE=1, MAP_HIDDEN=2 };

typedef struct {
    int index, pos, owner, visible, height;
} AutomapLeaf;

static int map_leaf_cmp(const void *a,const void *b) {
    const AutomapLeaf *x=a,*y=b;
    int d=x->visible-y->visible;
    if(!d)d=x->height-y->height;
    return d?d:x->index-y->index;
}
static int map_leaf_child(int child,const int *index) {
    return child&D64_NODE_SUBSECTOR_FLAG
        ? D64_NODE_SUBSECTOR_FLAG|index[child&D64_NODE_INDEX_MASK] : child;
}
static int blank_anchor(FS *ctx,int owner,raw_seg_t s) {
    raw_linedef_t l;
    raw_sidedef_t side;
    if(ctx->anchor[owner]<ctx->oldlines || ctx->anchor[owner]!=s.linedef ||
       s.flip || s.dist || s.start!=ctx->anchor_v1 || s.end!=ctx->anchor_v2)
        return 0;
    l=AT(ctx->line,raw_linedef_t,s.linedef);
    if(l.start!=s.start||l.end!=s.end||l.sidedef1!=l.sidedef2||
       l.sidedef1==D64_NO_INDEX||l.sidedef1>=ctx->side.n||
       !(l.flags&LINEFLAG_TWO_SIDED)||!(l.textureflags&LINEFLAG_NO_BLOCKMAP)||
       l.type||l.usetype||l.tag||l.renderflags||
       (l.flags&~(LINEFLAG_TWO_SIDED|LINEFLAG_NO_OCCLUSION)))return 0;
    side=AT(ctx->side,raw_sidedef_t,l.sidedef1);
    return side.sector==owner&&!D64TextureVisible(side.upper_index)&&
        !D64TextureVisible(side.lower_index)&&!D64TextureVisible(side.mid_index);
}
/* Select a real polygon edge, preferring an eastward horizontal edge
 * in gridded cases (as in the successful one-edge-per-owner trials).
 * Using the original vertices is essential: the LEAFS record and SEG
 * must agree. The other cells still borrow the SEG solely for ownership. */
static int marker_edge(FS *ctx,int pos,int n,int shared) {
    int j,best=-1,best_h=0;
    double best_len=0;
    for(j=0;j<n;j++){
        int a=AT(ctx->leaf,uint16_t,pos+2*j);
        int b=AT(ctx->leaf,uint16_t,pos+2*((j+1)%n));
        Point p=FSPoint(ctx,a),q=FSPoint(ctx,b);
        double dx=q.x-p.x,dy=q.y-p.y,len=dx*dx+dy*dy;
        int h=(dy==0&&dx>0);
        if(len<=0)continue;
        if(!shared)return j;
        if(best<0||h>best_h||(h==best_h&&len>best_len)){
            best=j;best_h=h;best_len=len;
        }
    }
    return best;
}

void FSPrepareAutomap(FS *ctx) {
    int n=ctx->ss.n, ns=ctx->sec.n, i,j,pos=0,marked=0,physical=0,flags_changed=0;
    AutomapLeaf *entries;
    int *index,*uses;
    raw_subsec_t *ss_copy;
    uint16_t *leaf_copy;
    unsigned char *visibility,*no_flats,*marked_owner;
    /* One failure-owned scratch allocation, reused after the compact pass.
     * Keep record counts and byte lengths unchanged. */
    ctx->compact_work=FSAlloc(ctx,(size_t)n*(sizeof(AutomapLeaf)+sizeof(int)+sizeof(raw_subsec_t))+
                    (size_t)ctx->seg.n*sizeof(int)+(size_t)ctx->leaf.n*sizeof(uint16_t)+
                    (size_t)ctx->oldsecs+2*(size_t)ns);
    entries=ctx->compact_work;
    index=(int *)(entries+n);
    uses=index+n;
    ss_copy=(raw_subsec_t *)(uses+ctx->seg.n);
    leaf_copy=(uint16_t *)(ss_copy+n);
    visibility=(unsigned char *)(leaf_copy+ctx->leaf.n);
    no_flats=visibility+ctx->oldsecs;
    marked_owner=no_flats+ns;
    /* Hide on the isolated control sector should not by default hide a
     * donated floor in a visible room. Use recipient visibility for
     * compiled donated floors only. A shared donor that also reaches a
     * hidden receptor stays hidden: don't reveal secret areas or split
     * the shared sector just for the automap. The authored flags and
     * original control geometry are untouched. */
    for(i=0;i<ctx->oldsecs;i++){
        int mask=(ctx->author_secs[i].flag&SECTORFLAG_HIDE_AUTOMAP)?MAP_HIDDEN:MAP_VISIBLE;
        for(j=0;j<ctx->refs[i].n;j++)visibility[ctx->refs[i].ref[j].donor]|=mask;
        for(j=0;j<ctx->volumes[i].n;j++)visibility[ctx->volumes[i].v[j].donor]|=mask;
        if(EnhancedNoFlats(i)){
            no_flats[i]=1;
            if(ctx->backing[i]>=0)no_flats[ctx->backing[i]]=1;
        }
    }
    for(i=ctx->oldsecs;i<ns;i++){
        raw_sector_t *s=&AT(ctx->sec,raw_sector_t,i);
        int source=ctx->sector_source[i],old=s->flag;
        if(!D64TextureVisible(s->floor_index)||no_flats[i]||
           source<0||source>=ctx->oldsecs||!visibility[source])continue;
        if(visibility[source]==MAP_VISIBLE)s->flag&=~SECTORFLAG_HIDE_AUTOMAP;
        else s->flag|=SECTORFLAG_HIDE_AUTOMAP;
        if(s->flag!=old)flags_changed++;
    }
    for(i=0;i<n;i++){
        raw_subsec_t ss=AT(ctx->ss,raw_subsec_t,i);
        raw_seg_t s;
        raw_sector_t z;
        int count,owner;
        if(!ss.num||ss.first+ss.num>ctx->seg.n||pos>=ctx->leaf.n)
            FSFail(ctx,"invalid automap subsector");
        s=AT(ctx->seg,raw_seg_t,ss.first);
        if(s.linedef>=ctx->line.n||s.flip>1)FSFail(ctx,"invalid automap seg");
        owner=FSSideOwner(ctx,AT(ctx->line,raw_linedef_t,s.linedef),s.flip);
        if(owner<0||owner>=ns)FSFail(ctx,"invalid automap owner");
        z=AT(ctx->sec,raw_sector_t,owner);
        count=AT(ctx->leaf,uint16_t,pos);
        if(count>(ctx->leaf.n-pos-1)/2)FSFail(ctx,"invalid automap polygon");
        entries[i]=(AutomapLeaf){i,pos,owner,
            !!(!(z.flag&SECTORFLAG_HIDE_AUTOMAP)&&!no_flats[owner]&&D64TextureVisible(z.floor_index)),z.floor_h};
        if(ss.num==1)uses[ss.first]++;
        pos+=1+count*2;
    }
    if(pos!=ctx->leaf.n)FSFail(ctx,"automap leaf count mismatch");
    for(i=0;i<n;i++){
        AutomapLeaf e=entries[i];
        int owner=e.owner, p=e.pos+1,count=AT(ctx->leaf,uint16_t,e.pos);
        raw_subsec_t ss=AT(ctx->ss,raw_subsec_t,i);
        raw_seg_t *seg;
        raw_linedef_t *line;
        int a,b,k;
        Point x,y;
        if(!e.visible||marked_owner[owner]||count<3||ss.num!=1||
           ctx->anchor_seg[owner]!=ss.first+1)continue;
        if(owner<ctx->oldsecs&&!FSIsReceptor(ctx,owner))continue;
        seg=&AT(ctx->seg,raw_seg_t,ss.first);
        if(!blank_anchor(ctx,owner,*seg))continue;
        for(j=0;j<count;j++)if(AT(ctx->leaf,uint16_t,p+2*j+1)!=D64_NO_INDEX)break;
        if(j!=count)continue;
        k=marker_edge(ctx,p,count,uses[ss.first]>1);
        if(k<0)continue;
        a=AT(ctx->leaf,uint16_t,p+2*k);b=AT(ctx->leaf,uint16_t,p+2*((k+1)%count));
        x=FSPoint(ctx,a);y=FSPoint(ctx,b);
        line=&AT(ctx->line,raw_linedef_t,seg->linedef);
        line->start=seg->start=a;line->end=seg->end=b;
        /* Pre-mark this invisible ownership edge as discovered. The
         * Hide on Automap flag still suppresses it in line mode,
         * and No Blockmap remains set. This also helps a gridded
         * native floor appear before the player sees its marker. */
        line->flags|=LINEFLAG_HIDE_AUTOMAP|LINEFLAG_SHOW_AUTOMAP|
                     LINEFLAG_NO_OCCLUSION;
        seg->angle=(unsigned short)((int)llround(atan2(y.y-x.y,y.x-x.x)*D64_ANGLE_TURN/6.283185307179586));
        AT(ctx->leaf,uint16_t,p+2*k+1)=ss.first;
        marked_owner[owner]=1;marked++;
        if(owner<ctx->oldsecs)physical++;
    }
    /* The engine's textured automap visits subsectors by index rather
     * than by the 3D BSP painter traversal. Draw hidden/blank floors
     * first, then drawable floors from low to high; preserve ties.
     * Relabel child references, never change BSP traversal topology.
     * No extra serialized geometry or scratch allocation survives this pass. */
    if(marked||flags_changed){
        qsort(entries,(size_t)n,sizeof(*entries),map_leaf_cmp);
        pos=0;
        for(i=0;i<n;i++){
            AutomapLeaf e=entries[i];
            int len=1+2*AT(ctx->leaf,uint16_t,e.pos);
            index[e.index]=i;
            ss_copy[i]=AT(ctx->ss,raw_subsec_t,e.index);
            memcpy(leaf_copy+pos,(uint16_t *)ctx->leaf.p+e.pos,(size_t)len*sizeof(uint16_t));
            pos+=len;
        }
        memcpy(ctx->ss.p,ss_copy,(size_t)n*sizeof(*ss_copy));
        memcpy(ctx->leaf.p,leaf_copy,(size_t)ctx->leaf.n*sizeof(*leaf_copy));
        for(i=0;i<ctx->node.n;i++){
            raw_node_t *node=&AT(ctx->node,raw_node_t,i);
            node->right=map_leaf_child(node->right,index);
            node->left=map_leaf_child(node->left,index);
        }
        PrintMsg("ENHANCED: linked %d automap ownership edges (%d physical), adjusted %d donor flags (no extra geometry)\n",
                 marked,physical,flags_changed);
    }
    free(ctx->compact_work);ctx->compact_work=NULL;
}
