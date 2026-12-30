/* Native render-only geometry for false flats, floating sectors and wall bands. */
#include "system.h"
#include "util.h"
#include "level.h"
#include "false_surface_internal.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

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

static int minheight(int a,int b){return a<b?a:b;}
/* Decide whether a side's source sector actually supplies an adjacent
 * volume, or is a legacy equal-range companion control. Prefer identity
 * over heights, so intersecting volumes do not steal each other's walls. */
static int volume_material(FS *ctx,int li,int donor) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    return FSHasVolume(ctx,FSSideOwner(ctx,l,0),donor)||FSHasVolume(ctx,FSSideOwner(ctx,l,1),donor);
}
static int read_donor_side(FS *ctx,int k,int flip,raw_sidedef_t *style,
                           const char *bad_side,const char *bad_sector) {
    WallRef r=AT(ctx->wallrefs,WallRef,k);
    raw_linedef_t l=ctx->author_lines[r.donor];
    int si=flip?l.sidedef2:l.sidedef1;
    if(si==D64_NO_INDEX)return 0;
    if(si>=ctx->origsides)FSFail(ctx,bad_side);
    *style=ctx->author_sides[si];
    if(style->sector>=ctx->origsecs)FSFail(ctx,bad_sector);
    return 1;
}
static int donor_side(FS *ctx,int k,int flip,raw_sidedef_t *style) {
    return read_donor_side(ctx,k,flip,style,"invalid wall donor sidedef","invalid wall donor sector");
}
static void mark_wall_side(WallRef *r,int flip) {
    r->used=1;r->handled|=1u<<flip;
}
/* New DB64 Classic standalone bands use the middle slot. Legacy donated
 * wall styles use upper/lower slots. A real cap-owned control can use both.
 * Do not let standalone middle-only bands replace an entire native span. */
static int explicit_band(FS *ctx,int li,raw_sidedef_t s) {
    return !volume_material(ctx,li,s.sector)&&D64TextureVisible(s.mid_index)&&
        !D64TextureVisible(s.lower_index)&&!D64TextureVisible(s.upper_index);
}
static void find_mixed_bands(FS *ctx) {
    int i,flip,k;
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int a=FSSideOwner(ctx,l,0),b=FSSideOwner(ctx,l,1);
        if(a>=ctx->oldsecs||b>=ctx->oldsecs)FSFail(ctx,"invalid physical sector reference");
        int mixed=(a>=0&&(ctx->membership[a]>=0||ctx->volumes[a].n))||
                  (b>=0&&(ctx->membership[b]>=0||ctx->volumes[b].n));
        if(!mixed)continue;
        for(flip=0;flip<2;flip++){
            int own=flip?b:a;
            if(own<0)continue;
            for(k=ctx->wallhead[i];k>=0;k=AT(ctx->wallrefs,WallRef,k).next){
                raw_sidedef_t sd;raw_sector_t room,range;
                if(!donor_side(ctx,k,flip,&sd)||!explicit_band(ctx,i,sd))continue;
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
static unsigned native_wall_scroll(FS *ctx,int line,int flip) {
    return flip?0:AT(ctx->line,raw_linedef_t,line).renderflags&LINEFLAG_SCROLL_MASK;
}
/* Reconstructed native walls must keep the original material flags,
 * not force interpolation on walls explicitly authored without gradients.
 * Scrolling still belongs only to the source front sidedef. */
static WallMaterial native_wall_material(FS *ctx,int line,int flip) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,line);
    if(flip)l.renderflags&=~LINEFLAG_SCROLL_MASK;
    return donor_wall_material(l);
}
static raw_sidedef_t wall_style(FS *ctx,int line,int flip,int lo,int hi,raw_sidedef_t fallback,WallMaterial *material) {
    int i,chosen=-1;raw_sidedef_t style=fallback;
    *material=native_wall_material(ctx,line,flip);
    if(!ctx->wallhead||hi<=lo)return fallback;
    for(i=ctx->wallhead[line];i>=0;i=AT(ctx->wallrefs,WallRef,i).next){
        WallRef *r=&AT(ctx->wallrefs,WallRef,i);
        raw_linedef_t l=ctx->author_lines[r->donor];
        raw_sidedef_t s;raw_sector_t range;
        if(!read_donor_side(ctx,i,flip,&s,"wall donor has invalid sidedef","wall donor has invalid sector"))continue;
        range=ctx->author_secs[s.sector];
        if(volume_material(ctx,line,s.sector)||explicit_band(ctx,line,s))continue;
        if(range.floor_h>=range.ceil_h||range.floor_h>=hi||range.ceil_h<=lo)continue;
        /* Partial and additional donors can become independent bands;
         * the most recently authored full-span donation sets the base. */
        if(range.floor_h>lo||range.ceil_h<hi||chosen>=0)continue;
        chosen=i;
        *material=donor_wall_material(l);
        style.x_offset=s.x_offset;style.y_offset=s.y_offset;
        style.upper_index=s.upper_index;style.lower_index=s.lower_index;
        mark_wall_side(r,flip);
    }
    return style;
}

static unsigned vertex_slot(FS *ctx,raw_vertex_t v) {
    unsigned slot=UtilVertexHash(v.x,v.y)&(VERTEX_HASH_CAPACITY-1);
    while(ctx->vertexhash[slot]){
        raw_vertex_t old=AT(ctx->vert,raw_vertex_t,ctx->vertexhash[slot]-1);
        if(old.x==v.x&&old.y==v.y)break;
        slot=(slot+1)&(VERTEX_HASH_CAPACITY-1);
    }
    return slot;
}
int FSVertex(FS *ctx,Point p) {
    raw_vertex_t v; int i; unsigned slot; double xx=p.x*D64_FIXED_SCALE,yy=p.y*D64_FIXED_SCALE;
    if(xx<INT32_MIN||xx>INT32_MAX||yy<INT32_MIN||yy>INT32_MAX)FSFail(ctx,"vertex outside fixed-point range");
    v.x=(int32_t)llround(xx);v.y=(int32_t)llround(yy);
    slot=vertex_slot(ctx,v);
    if(ctx->vertexhash[slot])return ctx->vertexhash[slot]-1;
    i=FSVecAppend(ctx,&ctx->vert,&v);ctx->vertexhash[slot]=i+1;return i;
}
int FSCreateSector(FS *ctx,int templ,int f,int c,int ft,int ct) {
    raw_sector_t s=AT(ctx->sec,raw_sector_t,templ);
    s.floor_h=f;s.ceil_h=c;s.floor_index=ft;s.ceiling_index=ct;
    /* Preserve native properties, except the liquid effect on a deliberately
       blank helper floor. The engine draws floorpic+1 before floorpic for
       liquids: BLANK+1 is a real unrelated texture, not a blank surface.
       Do not let underside or wall-only leaves introduce that extra plane. */
    if(!D64TextureVisible(ft))s.flag &= ~SECTORFLAG_LIQUID;
    ctx->sector_source[ctx->sec.n]=ctx->sector_source[templ];
    return FSVecAppend(ctx,&ctx->sec,&s);
}
static int wall_sector(FS *ctx,int templ,int f,int c) {
    return FSCreateSector(ctx,templ,f,c,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK);
}
static int local_wall_owner(FS *ctx,int owner,raw_sector_t room) {
    if(ctx->localowner[owner]<0)
        ctx->localowner[owner]=wall_sector(ctx,owner,room.floor_h,room.ceil_h);
    return ctx->localowner[owner];
}
/* A shared interval can hold only one native tag, special and flag word.
 * Give incompatible visible ceiling properties their own leaf rather
 * than masking or merging either donor's authored properties. */
/* Keep the faces in distinct sectors for initial-height sorting, even
 * when native tags and properties happen to match. */
static int shared_surface_sector(FS *ctx,int donor,int f,int c,int ft,int ct,
                                 int ceiling_donor,int *extra) {
    *extra=-1;
    if(D64TextureVisible(ct)) {
        *extra=FSCreateSector(ctx,ceiling_donor,f,c,D64_TEXHASH_BLANK,ct);
        ct=D64_TEXHASH_BLANK;
    }
    return FSCreateSector(ctx,donor,f,c,ft,ct);
}
/* Only generated, inert blank sides may use this pool. Sector ownership is
 * part of the key; never merge authored sides or drawable material. */
static int blank_helper_side(FS *ctx,raw_sidedef_t s) {
    int *entry=&ctx->blank_helper_side[s.sector];
    if(*entry){ctx->reused_helper_sides++;return *entry-1;}
    *entry=FSVecAppend(ctx,&ctx->side,&s)+1;
    return *entry-1;
}
/* All generated rendering lines keep the full material record, with
 * sidedness matching their actual sides and no physical BLOCKMAP entry. */
static raw_linedef_t render_line(int a,int b,int two_sided,int noocc,WallMaterial material) {
    raw_linedef_t l={0};
    l.start=a;l.end=b;
    l.flags=((uint16_t)material&~LINEFLAG_TWO_SIDED)|
            (two_sided?LINEFLAG_TWO_SIDED:0)|(noocc?LINEFLAG_NO_OCCLUSION:0);
    l.renderflags=(uint8_t)(material>>16);
    l.textureflags=(uint8_t)(material>>24)|LINEFLAG_NO_BLOCKMAP;
    l.type=(uint8_t)(material>>32);
    l.usetype=(uint8_t)(material>>40);
    l.tag=(uint16_t)(material>>48);
    return l;
}
static raw_sidedef_t blank_side(void) {
    return (raw_sidedef_t){0,0,D64_TEXHASH_BLANK,D64_TEXHASH_BLANK,D64_TEXHASH_MISSING,0};
}
static int newline(FS *ctx,int a,int b,int front,int back,raw_sidedef_t s,int noocc,WallMaterial material) {
    raw_sidedef_t t=blank_side();
    raw_linedef_t l=render_line(a,b,1,noocc,material);
    s.sector=front;t.sector=back;
    /* The generated reverse side has no visible material. Don't share
       sides of lines with native actions, tags or render/scroll flags.
       Keep the front unique, except for the entirely inert ownership
       anchor (identified by its reserved endpoints and identical sides). */
    if(!l.type&&!l.usetype&&!l.tag&&!l.renderflags) {
        if(!material && a==ctx->anchor_v1 && b==ctx->anchor_v2 &&
           front==back && !memcmp(&s,&t,sizeof(s)))
            l.sidedef1=blank_helper_side(ctx,s);
        else l.sidedef1=FSVecAppend(ctx,&ctx->side,&s);
        l.sidedef2=blank_helper_side(ctx,t);
    } else {
        l.sidedef1=FSVecAppend(ctx,&ctx->side,&s);
        l.sidedef2=FSVecAppend(ctx,&ctx->side,&t);
    }
    return FSVecAppend(ctx,&ctx->line,&l);
}
int FSAnchor(FS *ctx,int owner) {
    raw_sidedef_t s=blank_side();
    if(ctx->anchor[owner]<0)
        ctx->anchor[owner]=newline(ctx,ctx->anchor_v1,ctx->anchor_v2,owner,owner,s,
            ctx->paired_cap_sector[owner],0);
    return ctx->anchor[owner];
}
static void register_wall(FS *ctx,int line,int source,int side,int owner,int standalone) {
    Wall w={0};
    w.line=line;w.owner=owner;w.source=source;w.side=side;w.standalone=standalone;
    FSVecAppend(ctx,&ctx->walls,&w);
}
static void addwall(FS *ctx,int li,int side,int owner,int back,raw_sidedef_t s,int noocc,
                    WallMaterial material,int standalone) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    s.mid_index=D64_TEXHASH_MISSING;
    int line=newline(ctx,side?l.end:l.start,side?l.start:l.end,owner,back,s,noocc,material);
    register_wall(ctx,line,li,side,owner,standalone);
}
static void add_one_sided_wall(FS *ctx,int li,int flip,int owner,raw_sidedef_t style,
                               WallMaterial material,int noocc,int standalone) {
    raw_linedef_t src=AT(ctx->line,raw_linedef_t,li);
    raw_linedef_t l=render_line(flip?src.end:src.start,flip?src.start:src.end,0,noocc,material);
    style.sector=owner;
    l.sidedef1=FSVecAppend(ctx,&ctx->side,&style);l.sidedef2=D64_NO_INDEX;
    int line=FSVecAppend(ctx,&ctx->line,&l);
    register_wall(ctx,line,li,flip,owner,standalone);
}
/* A render-only lower wall piece. The receiving room is physical; the
 * vertical limits and style are donated. */
static void add_band(FS *ctx,int li,int flip,int lo,int hi,int ceiling,raw_sidedef_t style,WallMaterial material) {
    int lower,upper;
    if(lo>=hi)return;
    lower=wall_sector(ctx,style.sector,lo,ceiling);
    upper=wall_sector(ctx,style.sector,hi,ceiling);
    style.upper_index=D64_TEXHASH_BLANK;
    addwall(ctx,li,flip,lower,upper,style,1,material,1);
}
/* A standalone middle-slot band uses one render-only front sector. Its
 * floor and ceiling remain independent native action targets. Only the
 * generated line's sidedness is adjusted to match its actual sidedefs. */
static void native_middle_band(FS *ctx,int li,int flip,int lo,int hi,raw_sidedef_t style,WallMaterial material) {
    int local=wall_sector(ctx,style.sector,lo,hi);
    style.upper_index=D64_TEXHASH_BLANK;style.lower_index=D64_TEXHASH_BLANK;
    add_one_sided_wall(ctx,li,flip,local,style,material,1,1);
}
/* Do not rewrite the physical line used by collision or map actions.
 * Its rendering alias preserves sector ownership, but a replaced texture
 * is blanked and the alias does not prematurely occlude the render bands. */
static void blank_physical_slot(FS *ctx,int li,int flip,int slot) {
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
    si=FSVecAppend(ctx,&ctx->side,&sd);
    if(flip)l.sidedef2=si;else l.sidedef1=si;
    l.flags|=LINEFLAG_NO_OCCLUSION;
    l.textureflags|=LINEFLAG_NO_BLOCKMAP;
    /* If the alias shares the original front side, let only the physical
       line advance its offsets. If the front was cloned, animate it too. */
    l.renderflags&=~LINEFLAG_SCROLL_MASK;
    if(l.sidedef1!=AT(ctx->line,raw_linedef_t,li).sidedef1)
        l.renderflags|=native_wall_scroll(ctx,li,0);
    if(alias>=0)AT(ctx->line,raw_linedef_t,alias)=l;
    else ctx->physical_alias[li]=FSVecAppend(ctx,&ctx->line,&l);
}
/* Native backing for independent middle bands. Keep the
 * complete real native wall, with its own floor and ceiling and offsets.
 * Two-sided walls reference the actual adjacent physical sector, so the
 * step/soffit still follows that sector's native movement. This line is
 * itself a render-only alias; the physical original remains intact. */
static void native_band_backing(FS *ctx,int li,int flip,int own,int opp,raw_sidedef_t style) {
    raw_linedef_t src=AT(ctx->line,raw_linedef_t,li);
    raw_sector_t room=AT(ctx->sec,raw_sector_t,own);
    WallMaterial material=native_wall_material(ctx,li,flip);
    if(opp<0) {
        if(!D64TextureVisible(style.mid_index))return;
        native_middle_band(ctx,li,flip,room.floor_h,room.ceil_h,style,material);
        blank_physical_slot(ctx,li,flip,0);
        return;
    }
    if(!D64TextureVisible(style.upper_index)&&!D64TextureVisible(style.lower_index)&&
       !(D64TextureVisible(style.mid_index)&&(material&LINEFLAG_RENDER_MIDDLE)))return;
    {
        int local=wall_sector(ctx,own,room.floor_h,room.ceil_h);
        int line=newline(ctx,flip?src.end:src.start,flip?src.start:src.end,local,opp,style,1,material);
        register_wall(ctx,line,li,flip,local,1);
        /* Render the native side once, in the backing leaf. Retain all
         * original sidedefs, flags, action and tag in the physical map. */
        if(D64TextureVisible(style.lower_index))blank_physical_slot(ctx,li,flip,1);
        if(D64TextureVisible(style.upper_index))blank_physical_slot(ctx,li,flip,2);
        if(D64TextureVisible(style.mid_index)&&(material&LINEFLAG_RENDER_MIDDLE))
            blank_physical_slot(ctx,li,flip,0);
    }
}
/* Keep each affected native solid span continuously textured behind the
 * donated bands. Cutting out the initial band interval leaves a permanent
 * hole when its native tagged action moves it. Emit the backing after the
 * bands in the existing render order, retaining the receiver's own sector
 * properties and linedef material (never the donor's tag or flags).
 * The physical line remains unchanged. */
static void native_span(FS *ctx,int li,int flip,int lo,int hi,int ceiling,int slot,
                        raw_sidedef_t source_side,int first,int last,int force) {
    int j,overlap=force,tex,source_lo=lo,source_hi=hi;
    WallMaterial material=native_wall_material(ctx,li,flip);
    int other=FSSideOwner(ctx,AT(ctx->line,raw_linedef_t,li),1-flip);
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
        int bot=FSSideOwner(ctx,l,0),top=FSSideOwner(ctx,l,1);
        if(AT(ctx->sec,raw_sector_t,bot).floor_h<hi&&
           (top<0?AT(ctx->sec,raw_sector_t,bot).ceil_h:AT(ctx->sec,raw_sector_t,top).floor_h)>lo){overlap=1;break;}
    }
    if(!overlap)return;
    blank_physical_slot(ctx,li,flip,slot);
    {
        raw_sidedef_t style=source_side;
        style.lower_index=tex;
        style.y_offset=(uint16_t)native_wall_y(source_side.y_offset,slot,source_lo,source_hi,
                                               hi,ceiling,material);
        add_band(ctx,li,flip,lo,hi,ceiling,style,material);
    }
}
/* A volume cap touching a solid boundary needs the same independent wall
 * rendering order that fixed false planes on single-sided room walls. */
static void volume_solid_wall(FS *ctx,int li,int flip,int owner) {
    raw_linedef_t l=AT(ctx->line,raw_linedef_t,li);
    int si=flip?l.sidedef2:l.sidedef1,local;
    raw_sidedef_t side=AT(ctx->side,raw_sidedef_t,si);
    raw_sector_t room=AT(ctx->sec,raw_sector_t,owner);
    if(ctx->physical_alias[li]>=0||!D64TextureVisible(side.mid_index))return;
    local=wall_sector(ctx,owner,room.floor_h,room.ceil_h);
    /* This independently drawn alias must not close occlusion columns
     * before the physical backing leaf is visited. */
    add_one_sided_wall(ctx,li,flip,local,side,native_wall_material(ctx,li,flip),1,1);
    blank_physical_slot(ctx,li,flip,0);
}
/* A volume can have independently styled inside/exterior faces. Blank
 * or absent donor sides are valid. An unrelated overlapping donor is
 * a separate band, not a reason to invalidate this volume. */
static int volume_style(FS *ctx,int li,int flip,Volume v,raw_sidedef_t *style,WallMaterial *material,int *middle) {
    int k,pass;
    /* First match the actual cap donor. On older two-control outlines,
     * the other side can have a different sector at the same heights. */
    for(pass=0;pass<2;pass++){
        int found=0,chosen=-1;
        for(k=ctx->wallhead[li];k>=0;k=AT(ctx->wallrefs,WallRef,k).next){
            WallRef *r=&AT(ctx->wallrefs,WallRef,k);
            raw_sidedef_t sd;raw_sector_t range;
            if(!donor_side(ctx,k,flip,&sd))continue;
            range=ctx->author_secs[sd.sector];
            if(pass==0){if(sd.sector!=v.donor)continue;}
            else {
                if(volume_material(ctx,li,sd.sector)||range.floor_h!=v.lo||range.ceil_h!=v.hi)continue;
                /* A companion side can only be consumed once. */
                if(r->handled&(1u<<flip))continue;
            }
            if(v.lo>=v.hi){mark_wall_side(r,flip);continue;}
            found=1;
            int uses_middle=!D64TextureVisible(sd.lower_index);
            if(uses_middle)sd.lower_index=sd.mid_index;
            if(!D64TextureVisible(sd.lower_index)){
                mark_wall_side(r,flip);
                continue;
            }
            if(chosen>=0)continue; /* most recent matching cap-side style wins */
            sd.upper_index=D64_TEXHASH_BLANK;*style=sd;*middle=uses_middle;chosen=k;
        }
        if(chosen>=0){
            WallRef *r=&AT(ctx->wallrefs,WallRef,chosen);
            *material=donor_wall_material(ctx->author_lines[r->donor]);
            mark_wall_side(r,flip);
            return 1;
        }
        if(found)return 0;
    }
    return 0;
}
static void add_volume_wall(FS *ctx,int li,int flip,Volume v,int room_ceiling) {
    raw_sidedef_t sd;
    int middle=0;WallMaterial material=0;
    if(!volume_style(ctx,li,flip,v,&sd,&material,&middle)||v.lo>=v.hi)return;
    /* Keep movable endpoints native. Physical surfaces hide off-room
     * portions; the top cap supplies the wall's upper height. */
    int ceiling=maxheight(room_ceiling,v.hi);
    int low=wall_sector(ctx,sd.sector,v.lo,ceiling);
    sd.y_offset=(uint16_t)(middle?middle_wall_y(sd.y_offset,v.lo,v.hi,v.hi,ceiling,material):
                                 donated_wall_y(sd.y_offset,v.hi,v.hi,material));
    addwall(ctx,li,flip,low,v.top,sd,1,material,1);
}
static void make_volumes(FS *ctx) {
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
            v->top=FSCreateSector(ctx,v->donor,v->hi,maxheight(room.ceil_h,v->hi),
                donor.floor_index==D64_TEXHASH_MISSING?D64_TEXHASH_BLANK:donor.floor_index,D64_TEXHASH_BLANK);
            v->bottom=FSCreateSector(ctx,v->donor,minheight(room.floor_h,v->lo),v->lo,D64_TEXHASH_BLANK,
                donor.ceiling_index==D64_TEXHASH_MISSING?D64_TEXHASH_BLANK:donor.ceiling_index);
        }
    }
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int owners[2]={FSSideOwner(ctx,l,0),FSSideOwner(ctx,l,1)};
        for(flip=0;flip<2;flip++){
            int inside=owners[flip],outside=owners[1-flip];
            VolumeSet *r;
            raw_sector_t room,other;
            if(inside<0)continue;
            if(inside>=ctx->oldsecs||outside>=ctx->oldsecs)FSFail(ctx,"invalid volume boundary sector");
            r=&ctx->volumes[inside];
            if(!r->n)continue;
            room=AT(ctx->sec,raw_sector_t,inside);
            for(j=0;j<r->n;j++){
                Volume v=r->v[j];
                if(FSHasVolume(ctx,outside,v.donor))continue; /* no shared internal wall */
                if(outside<0){
                    /* Nothing on the void side to render. Keep the real
                       wall and the volume caps, without an exterior band. */
                    if(!ctx->mixed_band[i])volume_solid_wall(ctx,i,flip,inside);
                    continue;
                }
                if(!(l.flags&LINEFLAG_TWO_SIDED))
                    FSFail(ctx,"volume receptor has two sidedefs but lacks the two-sided flag");
                other=AT(ctx->sec,raw_sector_t,outside);
                ctx->volume_edge[i]=1;
                add_volume_wall(ctx,i,1-flip,v,other.ceil_h);
                /* Respect an explicitly linked interior side; a one-sided
                   donor instead leaves the inside faces invisible. */
                add_volume_wall(ctx,i,flip,v,room.ceil_h);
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
static void make_bands(FS *ctx) {
    int i,flip,k;
    if(!ctx->wallhead)return;
    for(i=0;i<ctx->oldlines;i++)if(ctx->wallhead[i]>=0){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int f=FSSideOwner(ctx,l,0),b=FSSideOwner(ctx,l,1);
        if(f>=ctx->oldsecs||b>=ctx->oldsecs)FSFail(ctx,"invalid receptor sector");
        if(f>=0&&b>=0&&!(l.flags&LINEFLAG_TWO_SIDED))FSFail(ctx,"receptor has two sidedefs but lacks the two-sided flag");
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
                int lo,hi;
                raw_sidedef_t style;raw_sector_t range;WallMaterial material;
                if(r->handled&(1u<<flip))continue;
                if(!read_donor_side(ctx,k,flip,&style,"invalid standalone wall donor sidedef",
                                    "invalid standalone wall donor sector"))continue;
                range=ctx->author_secs[style.sector];
                if(volume_material(ctx,i,style.sector))continue;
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
                        native_middle_band(ctx,i,flip,range.floor_h,range.ceil_h,style,material);
                        native_middle=1;
                    }
                    continue;
                }
                if(lo>=hi||!D64TextureVisible(style.lower_index))continue;
                style.y_offset=(uint16_t)(middle?middle_wall_y(style.y_offset,range.floor_h,range.ceil_h,
                                                               hi,room.ceil_h,material):
                                                   donated_wall_y(style.y_offset,range.ceil_h,hi,material));
                add_band(ctx,i,flip,lo,hi,room.ceil_h,style,material);
            }
            last=ctx->walls.n;
            if(first==last&&!ctx->mixed_band[i]){
                /* A boundary with wall donors used entirely by volumes
                 * has no standalone band, but its real step/soffit still
                 * needs the same independent backing as an unlinked
                 * volume boundary. Otherwise the physical leaf paints
                 * that wall on top of the volume's horizontal caps. */
                if(opp>=0&&ctx->volumes[own].n&&ctx->membership[own]<0)
                    native_band_backing(ctx,i,flip,own,opp,receiver);
                continue;
            }
            if(native_middle) {
                native_band_backing(ctx,i,flip,own,opp,receiver);
                continue;
            }
            if(opp<0)native_span(ctx,i,flip,room.floor_h,room.ceil_h,room.ceil_h,0,receiver,first,last,ctx->mixed_band[i]);
            else {
                raw_sector_t other=AT(ctx->sec,raw_sector_t,opp);
                int low=other.floor_h<room.ceil_h?other.floor_h:room.ceil_h;
                int high=other.ceil_h>room.floor_h?other.ceil_h:room.floor_h;
                native_span(ctx,i,flip,room.floor_h,low,room.ceil_h,1,receiver,first,last,ctx->mixed_band[i]);
                native_span(ctx,i,flip,high,room.ceil_h,room.ceil_h,2,receiver,first,last,ctx->mixed_band[i]);
            }
        }
    }
    /* Build an adjacency list by physical line for quick edge lookup.
       Preserve insertion order for stable traversal across rebuilds. */
    ctx->bandhead=FSAlloc(ctx,(size_t)ctx->oldlines*sizeof(int));
    ctx->bandnext=FSAlloc(ctx,(size_t)ctx->walls.n*sizeof(int));
    for(i=0;i<ctx->oldlines;i++)ctx->bandhead[i]=-1;
    for(i=ctx->walls.n-1;i>=0;i--){
        Wall w=AT(ctx->walls,Wall,i);
        if(!w.standalone)continue;
        ctx->bandnext[i]=ctx->bandhead[w.source];ctx->bandhead[w.source]=i;
    }
}
static void add_plane_wall(FS *ctx,int li,int flip,int lo,int hi,int owner,int back,
                           raw_sidedef_t side,int noocc) {
    WallMaterial material;
    raw_sidedef_t styled=wall_style(ctx,li,flip,lo,hi,side,&material);
    styled.upper_index=D64_TEXHASH_BLANK;
    addwall(ctx,li,flip,owner,back,styled,noocc,material,0);
}
static void make_donors(FS *ctx) {
    int i,j,k,s;
    for(i=0;i<ctx->ng;i++){
        Group *g=&ctx->groups[i];Plane *p=g->p;int n=g->np;
        if(g->independent){
            g->bottomwall=-1;
            for(j=0;j<n;j++){
                int h=p[j].h;
                int top=FSCreateSector(ctx,p[j].light,h,maxheight(h,g->maxs),p[j].top,D64_TEXHASH_BLANK);
                int bottom=FSCreateSector(ctx,p[j].light,minheight(h,g->mins),h,D64_TEXHASH_BLANK,p[j].bottom);
                g->order[g->no++]=top;g->order[g->no++]=bottom;
            }
            continue;
        }
        g->surfaces[0]=shared_surface_sector(ctx,p[0].light,p[0].h,g->maxs,p[0].top,D64_TEXHASH_BLANK,
            g->template,&g->extra_ceilings[0]);
        for(j=1;j<n;j++)g->surfaces[j]=shared_surface_sector(ctx,p[j].light,p[j].h,p[j-1].h,p[j].top,p[j-1].bottom,
            p[j-1].light,&g->extra_ceilings[j]);
        g->surfaces[n]=FSCreateSector(ctx,p[n-1].light,g->mins,p[n-1].h,D64_TEXHASH_BLANK,p[n-1].bottom);
        for(j=0;j<n-1;j++)g->walls[j]=wall_sector(ctx,p[j].light,p[j+1].h,p[j].h);
        /* A single recessed plane could expose blocks of its submerged
           perimeter when the underside donor also owned that wall.
           KEX test 01-BottomWallFirst confirmed the independent blank-flat
           wall donor before T/U fixes both faces. Apply by topology (not
           by group ID); keep the validated multi-plane order unchanged.
           Emit only on cells that own submerged perimeter segs; the
           perimeter-only variant was also verified in KEX. */
        g->bottomwall=-1;
        if(n==1){
            g->bottomwall=wall_sector(ctx,p[0].light,g->mins,p[0].h);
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
        int owners[2]={FSSideOwner(ctx,l,0),FSSideOwner(ctx,l,1)};
        if(ctx->mixed_band[i])continue; /* native fills plus independent bands */
        for(s=0;s<2;s++){
            int f=owners[s],b=owners[1-s],si=s?l.sidedef2:l.sidedef1,gi;
            raw_sector_t fs,bs;raw_sidedef_t side,clone;Group *g;WallMaterial material=0;
            if(f<0||f>=ctx->oldsecs||ctx->membership[f]<0)continue;
            gi=ctx->membership[f];g=&ctx->groups[gi];
            if(b>=ctx->oldsecs)FSFail(ctx,"invalid back sector");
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
                k=local_wall_owner(ctx,f,fs);
                /* Keep the otherwise unused placeholder sector from the
                   tested 06 layout so its known-good baked output stays
                   identical; the visible wall is genuinely one-sided. */
                if(ctx->solidback[f]<0)
                    ctx->solidback[f]=wall_sector(ctx,f,fs.ceil_h,fs.ceil_h);
                add_one_sided_wall(ctx,i,s,k,side,native_wall_material(ctx,i,s),0,0);
                {
                    raw_linedef_t alias=l;
                    raw_sidedef_t blank=clone;
                    blank.mid_index=D64_TEXHASH_BLANK;
                    alias.flags|=LINEFLAG_NO_OCCLUSION;
                    alias.textureflags|=LINEFLAG_NO_BLOCKMAP;
                    k=FSVecAppend(ctx,&ctx->side,&blank);
                    if(s){alias.sidedef2=k;alias.renderflags&=~LINEFLAG_SCROLL_MASK;}else alias.sidedef1=k;
                    ctx->physical_alias[i]=FSVecAppend(ctx,&ctx->line,&alias);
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
                    k=local_wall_owner(ctx,f,fs);
                    if(!low)side.lower_index=D64_TEXHASH_BLANK;
                    if(!up)side.upper_index=D64_TEXHASH_BLANK;
                    addwall(ctx,i,s,k,b,side,1,native_wall_material(ctx,i,s),0);
                    if(low)clone.lower_index=D64_TEXHASH_BLANK;
                    if(up)clone.upper_index=D64_TEXHASH_BLANK;
                } else if(ctx->membership[b]>=0||g->independent||
                    bs.floor_h<g->p[0].h||bs.ceil_h<g->maxs||
                    fs.floor_h!=g->mins||fs.ceil_h!=g->maxs) {
                    int low=fs.floor_h<bs.floor_h,up=fs.ceil_h>bs.ceil_h;
                    if(!low&&!up)continue;
                    k=local_wall_owner(ctx,f,fs);
                    {
                        raw_sidedef_t lo=side,hi=side;
                        WallMaterial lo_material=native_wall_material(ctx,i,s),hi_material=lo_material;
                        if(low)lo=wall_style(ctx,i,s,fs.floor_h,bs.floor_h,side,&lo_material);
                        if(up)hi=wall_style(ctx,i,s,bs.ceil_h,fs.ceil_h,side,&hi_material);
                        if(low&&up&&(lo.x_offset!=hi.x_offset||lo.y_offset!=hi.y_offset||lo_material!=hi_material)){
                            /* Separate upper span with its own independent owner. */
                            int upperOwner=wall_sector(ctx,f,fs.floor_h,fs.ceil_h);
                            hi.lower_index=D64_TEXHASH_BLANK;
                            addwall(ctx,i,s,upperOwner,b,hi,1,hi_material,1);
                            clone.upper_index=D64_TEXHASH_BLANK;
                            up=0;
                        }
                        side=low?lo:hi;
                        material=low?lo_material:hi_material;
                        if(up)side.upper_index=hi.upper_index;
                    }
                    if(!low)side.lower_index=D64_TEXHASH_BLANK;
                    if(!up)side.upper_index=D64_TEXHASH_BLANK;
                    addwall(ctx,i,s,k,b,side,1,material,0);
                    if(low)clone.lower_index=D64_TEXHASH_BLANK;
                    if(up)clone.upper_index=D64_TEXHASH_BLANK;
                } else {
                    add_plane_wall(ctx,i,s,g->p[0].h,bs.floor_h,g->surfaces[0],b,side,0);
                    for(j=0;j<g->np-1;j++)
                        add_plane_wall(ctx,i,s,g->p[j+1].h,g->p[j].h,g->walls[j],g->surfaces[j],side,1);
                    add_plane_wall(ctx,i,s,g->mins,g->p[g->np-1].h,
                                   g->bottomwall>=0?g->bottomwall:g->surfaces[g->np],g->surfaces[g->np-1],side,1);
                    clone.lower_index=D64_TEXHASH_BLANK;
                }
            }
            /* A physical sidedef may be shared by unrelated lines. Clone it
               before blanking the moved wall, preserving all other fields. */
            k=FSVecAppend(ctx,&ctx->side,&clone);
            if(s)AT(ctx->line,raw_linedef_t,i).sidedef2=k;
            else AT(ctx->line,raw_linedef_t,i).sidedef1=k;
        }
    }
}
static void volume_backing_walls(FS *ctx) {
    int i,flip;
    for(i=0;i<ctx->oldlines;i++){
        raw_linedef_t l=AT(ctx->line,raw_linedef_t,i);
        if(EnhancedNoBsp(LookupLinedef(i)->source_index))continue;
        int f=FSSideOwner(ctx,l,0),b=FSSideOwner(ctx,l,1);
        if(f<0||b<0||ctx->wallhead[i]>=0)continue;
        for(flip=0;flip<2;flip++){
            int own=flip?b:f,opp=flip?f:b;
            raw_sidedef_t style=AT(ctx->side,raw_sidedef_t,flip?l.sidedef2:l.sidedef1);
            if(!ctx->volumes[own].n||ctx->membership[own]>=0)continue;
            native_band_backing(ctx,i,flip,own,opp,style);
        }
    }
}

void FSBuildDonors(FS *ctx) {
    int i,minx=32767,maxx=-32768,miny=32767,maxy=-32768;
    find_mixed_bands(ctx);
    for(i=0;i<ctx->oldverts;i++){
        Point p=FSPoint(ctx,i);
        unsigned slot=vertex_slot(ctx,AT(ctx->vert,raw_vertex_t,i));
        if(!ctx->vertexhash[slot])ctx->vertexhash[slot]=i+1;
        if(floor(p.x)<minx)minx=floor(p.x);
        if(ceil(p.x)>maxx)maxx=ceil(p.x);
        if(floor(p.y)<miny)miny=floor(p.y);
        if(ceil(p.y)>maxy)maxy=ceil(p.y);
    }
    if(maxx>32639||minx<-32640||miny<-32752||maxy>32751)FSFail(ctx,"not enough signed-coordinate space for off-map partitions and anchors");
    if(maxx-minx+128>=32768||maxy-miny>=32768)FSFail(ctx,"map span too large for experimental off-map partitions");
    ctx->split=maxx+128;ctx->ax=minx-112;
    ctx->anchor_v1=FSVertex(ctx,(Point){ctx->ax,-8});ctx->anchor_v2=FSVertex(ctx,(Point){ctx->ax,8});
    make_donors(ctx);
    make_volumes(ctx);
    volume_backing_walls(ctx);
    make_bands(ctx);
}
