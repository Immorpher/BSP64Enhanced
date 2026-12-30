/* Post-bake geometry consolidation and No Flats leaf suppression. */
#include "system.h"
#include "util.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <string.h>

/* Only suppress the physical floor/ceiling polygons. Native leaf ownership,
 * vertex count and wall SEG references remain valid. Do this after every
 * geometry pass, so the surface baker still has real polygons to work with.
 * A donor's independent rendered caps must not inherit its local No Flats. */
void FSSuppressFlats(FS *ctx) {
    int i,j,ns,nseg,nline,nside,nsec,bytes,pos=0,count=0,any=0;
    const raw_subsec_t *ss;
    const raw_seg_t *segs;
    const raw_linedef_t *lines;
    const raw_sidedef_t *sides;
    unsigned char *leaf,*hide;
    for(i=0;i<ctx->oldsecs;i++)if(EnhancedNoFlats(i)){any=1;break;}
    if(!any)return;
    ss=FSInput(ctx,"SSECTORS",sizeof(*ss),&ns);
    segs=FSInput(ctx,"SEGS",sizeof(*segs),&nseg);
    lines=FSInput(ctx,"LINEDEFS",sizeof(*lines),&nline);
    sides=FSInput(ctx,"SIDEDEFS",sizeof(*sides),&nside);
    FSInput(ctx,"SECTORS",sizeof(raw_sector_t),&nsec);
    leaf=(unsigned char *)FSInput(ctx,"LEAFS",1,&bytes);
    hide=FSAlloc(ctx,(size_t)nsec);
    for(i=0;i<ctx->oldsecs;i++)if(EnhancedNoFlats(i)){
        hide[i]=1;
        if(ctx->backing&&ctx->backing[i]>=0)hide[ctx->backing[i]]=1;
    }
    for(i=0;i<ns;i++){
        int n,si,owner;
        raw_seg_t s;
        raw_linedef_t l;
        if(pos>bytes-2||!ss[i].num||ss[i].first+ss[i].num>nseg){
            free(hide);FSFail(ctx,"invalid No Flats subsector");
        }
        n=leaf[pos]|leaf[pos+1]<<8;pos+=2;
        if(n>(bytes-pos)/4){free(hide);FSFail(ctx,"invalid No Flats leaf");}
        s=segs[ss[i].first];
        if(s.linedef>=nline||s.flip>1){free(hide);FSFail(ctx,"invalid No Flats seg");}
        l=lines[s.linedef];si=s.flip?l.sidedef2:l.sidedef1;
        if(si>=nside||sides[si].sector>=nsec){free(hide);FSFail(ctx,"invalid No Flats owner");}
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
    if(pos!=bytes)FSFail(ctx,"No Flats leaf count mismatch");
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
/* Discard only duplicate inert ownership anchors after their sectors and
 * blank sides have been consolidated. The polygons, wall SEG contents,
 * BSP ordering and original LINEDEFS prefix must stay intact. */
static void compact_cap_anchors(FS *ctx,int *linemap,int *segmap,int *lineidx,int *segidx) {
    int i,j,oldlines=ctx->line.n,oldsegs=ctx->seg.n,nlines=0,nsegs=0,pos=0;
    for(i=0;i<oldlines;i++)if(linemap[i]!=i){
        raw_linedef_t a=AT(ctx->line,raw_linedef_t,i);
        raw_linedef_t b=AT(ctx->line,raw_linedef_t,linemap[i]);
        if(i<ctx->oldlines||linemap[i]<ctx->oldlines||
           a.start!=ctx->anchor_v1||a.end!=ctx->anchor_v2||
           memcmp(&a,&b,sizeof(a)))
            FSFail(ctx,"invalid duplicate cap anchor line");
    }
    for(i=0;i<oldsegs;i++){
        raw_seg_t a=AT(ctx->seg,raw_seg_t,i);
        if(a.linedef>=oldlines)FSFail(ctx,"invalid cap anchor SEG line");
        if(segmap[i]!=i){
            raw_seg_t b=AT(ctx->seg,raw_seg_t,segmap[i]);
            if(linemap[a.linedef]!=b.linedef||
               a.start!=ctx->anchor_v1||a.end!=ctx->anchor_v2)
                FSFail(ctx,"invalid duplicate cap anchor SEG");
            a.linedef=b.linedef;
            if(memcmp(&a,&b,sizeof(a)))FSFail(ctx,"different cap anchor SEG");
        }else if(linemap[a.linedef]!=a.linedef)
            FSFail(ctx,"removed cap anchor line has a non-anchor SEG");
    }
    for(i=0;i<oldlines;i++)if(linemap[i]==i)lineidx[i]=nlines++;
    for(i=0;i<oldlines;i++)if(linemap[i]!=i)lineidx[i]=lineidx[linemap[i]];
    for(i=0;i<oldsegs;i++)if(segmap[i]==i)segidx[i]=nsegs++;
    for(i=0;i<oldsegs;i++)if(segmap[i]!=i)segidx[i]=segidx[segmap[i]];
    for(i=0;i<ctx->ss.n;i++){
        raw_subsec_t *ss=&AT(ctx->ss,raw_subsec_t,i);
        int first=ss->first;
        if(!ss->num||first+ss->num>oldsegs)FSFail(ctx,"invalid cap subsector");
        for(j=0;j<ss->num;j++){
            if((segmap[first+j]!=first+j&&ss->num!=1)||
               segidx[first+j]!=segidx[first]+j)
                FSFail(ctx,"noncontiguous cap subsector after anchor reuse");
        }
        ss->first=segidx[first];
    }
    for(i=0;i<ctx->ss.n;i++){
        int count;
        if(pos>=ctx->leaf.n)FSFail(ctx,"invalid cap LEAFS count");
        count=AT(ctx->leaf,uint16_t,pos++);
        if(count>(ctx->leaf.n-pos)/2)FSFail(ctx,"invalid cap LEAFS polygon");
        for(j=0;j<count;j++){
            uint16_t *si=&AT(ctx->leaf,uint16_t,pos+2*j+1);
            if(*si!=D64_NO_INDEX){
                if(*si>=oldsegs||segmap[*si]!=*si)
                    FSFail(ctx,"drawable LEAFS entry would reference a removed cap anchor");
                *si=segidx[*si];
            }
        }
        pos+=2*count;
    }
    if(pos!=ctx->leaf.n)FSFail(ctx,"cap LEAFS count mismatch");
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
void FSCompactHelpers(FS *ctx) {
    int i,j,k,n=ctx->sec.n,nkeys=0,out,merged=0,unused=0,visible_merged=0,anchor_merged=0;
    int *map,*role,*deny,*blocked,*newidx,*parent,*gameplay,*sidemap;
    int *linemap,*segmap,*lineidx,*segidx;
    CompactSector *keys;
    size_t before_reject=D64RejectBytes(n);
    int oldside=ctx->side.n,sideout,oldline=ctx->line.n,oldseg=ctx->seg.n;
    if(n<=ctx->oldsecs)return;
    /* All arrays have the same lifetime; one allocation also makes
       the existing longjmp cleanup sufficient for allocation failures. */
    ctx->compact_work=FSAlloc(ctx,(size_t)n*(sizeof(CompactSector)+7*sizeof(int))+((size_t)oldside+2*(size_t)oldline+2*(size_t)oldseg)*sizeof(int));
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
        if(owner>=n)FSFail(ctx,"invalid helper sector reference");
        role[owner]|=1;
    }
    for(i=0;i<ctx->line.n;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        int front=FSSideOwner(ctx,l,0),back=FSSideOwner(ctx,l,1);
        int protect=i<ctx->oldlines || !(l.textureflags&LINEFLAG_NO_BLOCKMAP) ||
            l.type || l.usetype || l.tag || l.renderflags;
        if(front>=0){role[front]|=2;if(protect)deny[front]=1;}
        if(back>=0&&protect)deny[back]=1;
        /* P_RecursiveSound walks native sector line lists, not BLOCKMAP.
           Include every sidedef pair, even closed ones: future actions can
           open them. This also protects neighbor-height and stair actions. */
        if(front>=0&&back>=0)UtilConnectComponentsLowest(parent,front,back);
    }
    for(i=0;i<ctx->ss.n;i++){
        raw_subsec_t ss=AT(ctx->ss,raw_subsec_t,i);
        raw_seg_t seg;
        int owner;
        if(!ss.num||ss.first+ss.num>ctx->seg.n)FSFail(ctx,"invalid helper subsector range");
        seg=AT(ctx->seg,raw_seg_t,ss.first);
        if(seg.linedef>=ctx->line.n||seg.flip>1)FSFail(ctx,"invalid helper seg");
        owner=FSSideOwner(ctx,AT(ctx->line,raw_linedef_t,seg.linedef),seg.flip);
        if(owner<0||owner>=n)FSFail(ctx,"invalid helper subsector owner");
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
        if(i<ctx->oldsecs||deny[i]||!FSStaticHelperSector(&s))
            gameplay[UtilComponentRoot(parent,i)]=1;
    }
    for(i=ctx->oldsecs;i<n;i++){
        raw_sector_t s=AT(ctx->sec,raw_sector_t,i);
        int source=ctx->sector_source[i];
        int visible=FSHasVisibleFlat(&s);
        /* Exact native records and source identity are still required.
           Protect all dynamic properties and every gameplay component.
           Do not merge unused visible records (e.g. sky initialization).
           Anchor-bearing caps form a separate equivalence class. */
        if(gameplay[UtilComponentRoot(parent,i)]||source<0||source>=ctx->oldsecs||
           !FSStaticHelperSector(&s))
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
        rep=FSHasVisibleFlat(&keys[i].sector)?keys[j-1].index:keys[i].index;
        for(k=i;k<j;k++)map[keys[k].index]=rep;
    }
    /* A newly self-referencing line can behave differently on engines
       which test sector pointer identity. Keep the entire affected
       equivalence class separate if any line connects its members. */
    for(i=0;i<ctx->line.n;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        int a=FSSideOwner(ctx,l,0),b=FSSideOwner(ctx,l,1);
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
        if(FSHasVisibleFlat(&s))visible_merged++;
        if(ctx->anchor[i]>=0){
            int a=ctx->anchor[i],b=ctx->anchor[rep];
            int sa=ctx->anchor_seg[i]-1,sb=ctx->anchor_seg[rep]-1;
            if(a<ctx->oldlines||a>=oldline||b<ctx->oldlines||b>=oldline||
               sa<0||sa>=oldseg||sb<0||sb>=oldseg)
                FSFail(ctx,"invalid cap anchor ownership");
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
        if(idx<0)FSFail(ctx,"attempted to remove referenced helper sector");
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
        if(owner<0||side>=oldside)FSFail(ctx,"invalid remapped blank helper side");
        if(!parent[owner]||side+1<parent[owner])parent[owner]=side+1;
    }
    for(i=0;i<n;i++)if(ctx->blank_helper_side[i]){
        int side=ctx->blank_helper_side[i]-1,rep=parent[newidx[i]]-1;
        if(memcmp(&AT(ctx->side,raw_sidedef_t,side),
                  &AT(ctx->side,raw_sidedef_t,rep),sizeof(raw_sidedef_t)))
            FSFail(ctx,"inconsistent remapped blank helper side");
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
    if(anchor_merged)compact_cap_anchors(ctx,linemap,segmap,lineidx,segidx);
    if(visible_merged)PrintMsg("ENHANCED: consolidated %d identical static visible cap sectors\n",visible_merged);
    PrintMsg("ENHANCED: consolidated %d identical static helper sectors, removed %d unused "
             "(%d SECTORS bytes, %d REJECT bytes saved)\n",merged,unused,
             (n-out)*(int)sizeof(raw_sector_t),
             (int)(before_reject-D64RejectBytes(out)));
    free(ctx->compact_work);ctx->compact_work=NULL;
}
