# ENHANCED: False surfaces and floating volumes (FS2)

This opt-in prototype bakes non-solid horizontal planes, trimmed walls and
closed visual volumes into Doom 64 BSP geometry. It is not a gameplay special,
a new runtime plane type, or true 3D collision. Ordinary maps without
ENHANCED follow the existing build path. Doom 64 Remaster playtesting confirmed the native
single-, two- and three-plane and hanging-ceiling fixtures. The two-group
fixture exposed a top seam in its single-plane pool. Independent ownership
of the submerged wall, ordered before the two surface donors, fixed that
seam in the diagnostic variant; this stage incorporates that arrangement
for all single-plane groups. Both the generalized full-grid and the
perimeter-only variants were verified in Doom 64 Remaster on the single
staircase and independent-pool fixtures. The optimized arrangement is now
the default.

## Build and recovery

Add an ASCII lump named `ENHANCED` after the map's ordinary lumps, e.g. after
`MACROS`. The metadata belongs to the map, not the IWAD. The `FS2` header
identifies the direct-association authoring format. The superseded FS1 parser
and legacy FSURFACE compilation have been removed. The old lump name is
recognized solely to report an error rather than silently ignore it.

Use normal physical receptor geometry and small, editable Surface Sectors
and Surface Linedefs as controls. Do not manually add the generated BSP donor
helpers. Keep the source WAD. Compile to a separate file:

```
BSP64Enhanced.exe -xt input.wad -o input_baked.wad
```

`-xt` is optional. Reversible compilation is automatic when the input
contains FS2 metadata. The output contains ordinary playable map lumps and
an ENHANCED recovery envelope (BAKED 2). Run the same command on an already
baked WAD to restore its original source in memory and compile it again:

```
BSP64Enhanced.exe -xt input_baked.wad -o input_rebuilt.wad
BSP64Enhanced.exe -unbake input_baked.wad -o input_editable.wad
```

Use a separate destination. The second command restores authoring data without
building nodes; it is not necessarily a playable map if the original nodes
were empty. In an archive containing multiple maps, ordinary maps pass through
unchanged in -unbake mode. An unchanged FS2 source is also passed through.

The envelope preserves the exact source bytes of the geometry and BSP lumps,
including those which were absent, so pruning, duplicate-sidedef removal,
and synthetic geometry do not alter source indices on reopening. For Stage 6 FS2 fixtures, the whole compiled WAD is unchanged by Stage 7. A CRC-32 over the
envelope and separate CRCs over each baked geometry/BSP lump and LIGHTS
reject ordinary accidental corruption and conflicting changes. THINGS and
MACROS are not rewritten by the false-surface compiler and are retained as
currently stored; use the recovered map for all geometry/lighting edits.
The recovery envelope is editor/tool metadata, not a new engine feature.
Doom 64 Remaster playtesting confirmed the BAKED 2 envelopes and Stage 6
FS2 wall variants. Stage 7 volumes still require runtime testing. Keep a backup, and do not
strip ENHANCED from the only copy or run older node builders on baked WADs.

## Direct authoring format (FS2)

FS2 stores direct relationships between **original authored** records, not
sector tags or output indices. Use one directive per line; comments start
with `#`. For example:

```
FS2
# Receptors 1 and 4 share two planes from one Surface Sector.
surface 1 12 floor
surface 4 12 floor
surface 1 12 ceiling
surface 4 12 ceiling
# Two Surface Linedefs apply to receptor line 84.
wall 84 105
wall 84 106
```

The example indices are illustrative and must refer to records in your WAD.
No group directive, second tag, or side selector is required.

### Surface Sectors

- `surface <receptor-sector> <surface-sector> [floor|ceiling]`: indices
  are zero-based source SECTORS indices. `floor` is the default.
- The selected donor floor/ceiling height supplies the plane Z. The donor's
  floor texture is always the top face; its ceiling texture is always the
  underside. Its five lighting color references supply rendering colors.
  Shared intermediate donors between two levels retain the established pool
  lighting recipe (the lower plane's color references).
- A sector can supply several receptors and each receptor can receive
  several surfaces. A single donor sector can also provide two distinct
  planes by linking its floor and ceiling. That is not a closed floating
  volume; there are no automatically generated enclosing sides.
- A Surface Sector can be a small normal disconnected control sector in the
  void, with any convenient valid XY shape. Its outline need not resemble the
  recipient. The recipe generates render-only records using receptor XY
  geometry. The authored control geometry itself remains in the map.
- The compiler groups adjacent receptors with identical donor/height-selector
  sets; disjoint regions remain independent even when sharing a donor.
  False-plane footprints may include one-sided boundaries, open two-sided
  boundaries with equal physical heights, and two-sided height changes.
  Adjacent receptors with different sets, duplicates, self-links, donor
  sectors that are also receptors, and coincident plane heights are rejected.
  Limit: eight distinct planes per receptor, 32 connected groups.

### Surface Linedefs

- `wall <receptor-linedef> <surface-linedef>`: zero-based original
  LINEDEFS indices. Front supplies front and back supplies back. If either
  corresponding side is absent, no donation occurs on that side.
- On a false-surface boundary or internal physical height difference,
  the corresponding donor side's sector floor/ceiling define a height
  interval. The interval must fully contain the wall band it supplies.
  Non-overlapping intervals let a single receptor receive several donors.
  Donated upper/lower textures and X/Y offsets replace the original style
  for that band. An unmatched band keeps its original style. Two intervals
  competing for the same band, or a partial overlap, are rejected. Internal
  upper/lower donations on the same side must use matching offsets when
  both wall parts share the generated sidedef.
- Outside a false-plane group, a relationship can create a standalone
  trimmed wall with blank caps. The receptor must be two-sided, have blank
  middle textures and have equal physical floor and ceiling on its two
  sides. The donor side's sector sets the exact lower and upper extents;
  the lower texture is used, or the middle texture if lower is blank. The
  donor X/Y offsets are used. Missing back sides do not produce reverse
  walls. Multiple non-overlapping wall bands are permitted. These are
  visual walls, not additional collision.
- Wall geometry is regenerated at the recipient, using the established
  renderer flag recipe. This does not copy ordinary gameplay flags, tags,
  actions, arbitrary rendering flags, or all pegging behaviors.
- Donor information is read from the original source snapshot. Recipient
  indices are explicitly mapped through ordinary node-builder pruning.
  References to removed zero-length lines fail instead of targeting the
  wrong record. Unused wall links produce a warning.

FS2 is recognized automatically. Use the same commands above
to build, rebuild and recover a map. Source sector tags and specials are
preserved, as are source linedef actions and collision properties; generated
render helpers have no gameplay tags or actions. This is **static**
compilation. A macro moving the authored Surface Sector does not automatically
move every generated helper yet.

The original pool/plane and standalone wall renderers are unchanged. Stage 6
fixtures remain byte-for-byte identical after compilation with Stage 7.

## Floating volumes (Stage 7)

A `volume` relationship is a closed visual slab, distinct from a pair of
infinitely thin false planes.

```
FS2
volume 5 21
wall 84 105
wall 85 105
wall 86 105
wall 87 105
```

This example assumes receptor sector 5 has four perimeter lines 84–87,
the exterior facing front on each line. Sector 21 supplies the caps, and
line 105 is a Surface Linedef with an exterior/front sidedef at the
matching height interval. The exact indices must come from the source WAD.

- `volume <receptor-sector> <surface-sector>` reads the donor floor height
  as the bottom of the volume and the donor ceiling height as its top.
  As with the established Surface Sector convention, the donor floor
  texture is the upward-facing top cap and its ceiling texture is the
  downward-facing underside. Both must be nonblank. Colors come from the
  donor's five color references.
- The compiler generates only outward-facing cap polygons over the XY
  footprint of the recipient. It automatically supplies the additional
  sectors, sidedefs, anchor lines, and coincident BSP leaves to render them.
  Source geometry need not match the donor's size or shape.
- To close the perimeter, connect every exposed receptor linedef to a
  Surface Linedef with a corresponding exterior side (front-to-front,
  back-to-back). The donor side sector's floor and ceiling must match the
  volume bounds exactly. The lower texture, or middle if the lower is
  blank, supplies that wall. Offsets and lighting follow the wall donor.
  Missing or blank exterior donations cause an error; interior donations
  are optional. The compiler does not invent a missing back side.
- Up to eight vertically separated volumes may occupy the same receptor.
  They must have positive thickness, lie strictly inside its physical
  floor/ceiling, and not overlap or touch. They may use different materials.
  Multiple independent receptors may reference the same donor. Neighboring
  sectors referencing the same volume keep a continuous cap and suppress the
  shared interior boundary wall.
- Perimeters must be genuine two-sided receptor lines, with blank physical
  middle textures. On each exposed perimeter, the physical heights and
  false-plane stack must match on both sides. The volume may be wholly
  under, above, or across a false plane if those conditions hold. A plane
  exactly coplanar with a cap is rejected. Different overlapping volumes
  in adjacent sectors are rejected. Crossing water is experimental and
  requires game testing; no transparency or collision behavior is added.
- Any ordinary gameplay tags and specials remain on the authored controls
  and receptors. All generated render helpers use zero tags/actions. The
  compiler does not synchronize moving controls to the generated helpers.
- The physical BSP branch and BLOCKMAP remain normal. A volume is not
  solid: the player may walk through or fall through it. Its exposed wall
  records must have complete BSP edge coverage or the build fails.

The tests cover rectangular and concave/diagonal footprints, independently
stacked volumes, connected receptors and disjoint receivers, optional
inside surfaces, a submerged volume, and a volume crossing false water.
The normal fixed 8-unit grid is still used; wall leaves are emitted only
at actual visible boundary cells.

## BAKED 2 recovery format

The following is a binary, little-endian envelope. All numbers are unsigned
32-bit values. Offsets are from the start of the ENHANCED lump:

| Offset | Contents |
|---:|---|
| 0 | 8 ASCII bytes, BAKED 2 followed by LF |
| 8 | CRC-32 (standard IEEE/zlib) of bytes 12 through the end |
| 12 | Original FS2 text length in bytes |
| 16 | Number of anchor records |
| 20 | Four pre-overlay record counts: VERTEXES, LINEDEFS, SIDEDEFS, SECTORS |
| 36 | Eleven pairs of baked lump length and CRC-32 in the order below |
| 124 | Ten original lump lengths in the same order, excluding LIGHTS |
| 164 | Exact original FS2 bytes (no terminating NUL added) |
| variable | Original lump payloads in order, excluding absent/empty payloads |
| variable | Anchor records: generated LINEDEFS index, owning SECTORS index |

Lump order: VERTEXES, LINEDEFS, SIDEDEFS, SECTORS, SEGS, SSECTORS, LEAFS,
NODES, BLOCKMAP, REJECT, LIGHTS. Length 0xffffffff means absent; its CRC is
zero. Length zero means present but empty. The original FS2 bytes and
snapshots are authoritative for restoring the map. The four pre-overlay
counts and explicit anchors identify generated suffixes and anchor ownership
for diagnostics; they are not source-to-baked index mappings. The normal
builder may have pruned/reindexed ordinary records before the overlay stage.
The editor must restore the snapshots, not just delete compiled suffixes.
The envelope layout is unchanged in Stage 7. Its embedded FS2 text
includes all surface, volume and wall associations.

## Compilation

1. Build the normal BSP and BLOCKMAP, then process subsectors associated
   with a false-plane group, volume footprint, or render-only wall.
2. Clip each marked convex subsector into cells on the 8-unit Cartesian grid.
   Each cell retains a genuine physical leaf. A render-only leaf uses the
   same polygon coordinates but different sector/seg ownership.
3. Above the topmost plane, a donor floor shows its top face. Below the lowest
   plane, a donor ceiling shows its underside. A shared donor between two
   planes renders the lower top and upper underside.
4. Independently owned wall bands draw the actual rim textures between the
   planes. Internal physical height differences (raised floors, hanging
   ceilings) get separate full-height wall donors on the relevant side.
   Only the corresponding physical upper/lower wall texture is blanked.
   Existing sidedefs are cloned when needed, not overwritten globally.
5. Synthetic nodes use a partition at X beyond the original map, with
   coincident child bounds. The gameplay branch remains the physical leaf.
   The other branch is a render-only leaf, whose real SEG establishes the
   donor sector. A blank off-map self-referencing anchor supplies an owner
   for cells without wall edges. Donors are ordered: local independent
   walls, intermediate outer wall bands, top donor, bottom donor, shared
   horizontal donors from low to high. For a single-plane group only, the
   independent submerged wall donor precedes the top and underside donors,
   with both its flats blank. The top donor retains its rim wall; the
   underside donor renders only its horizontal face. The order is local
   independent walls, submerged wall, top, underside, physical leaf.
   Multi-plane groups retain the original tested arrangement. Stage 7
   adds volume cap leaves only over the receptor footprint, in descending
   height order (top then underside), traversed before the blanket planes.
   Independent volume walls use blank-flat owners and refer to the actual
   top cap as the back sector. Their leaves precede the cap/plane leaves.
6. Preserve original physical sector records, actions, collision flags and
   original BLOCKMAP. Append render-only sector and line records; new lines
   have no actions and no BLOCKMAP entries. Remap REJECT bits for the original
   physical sectors; donor relationships are conservatively not rejected.

Grid cells add leaf/seg/vertex costs proportional to footprint and number of
planes. A single-plane group emits three leaves per ordinary cell (physical,
top and underside), plus a submerged wall donor leaf only when the cell
contains a boundary edge assigned to it. Local independent wall leaves
for physical height differences are added where needed. Perimeter-only
wall ownership retains every real wall SEG and the tested traversal order.
It reduced the single staircase fixture from 3224 to 2548 subsectors and
the independent-pool fixture from 3607 to 3283; both looked the same as
the full-grid reference in Doom 64 Remaster. This stage still uses a fixed
8-unit grid; no grid CLI option is introduced yet.

## Scope and limitations

- Static false planes can now terminate at open boundaries, including
  equal-height neighboring sectors, or meet one-sided physical walls.
  Planes must have distinct heights strictly within the physical group's
  overall vertical bounds. Adjacent distinct plane stacks remain unsupported.
  The one-sided route moves the physical middle texture onto an independent
  full-height render wall, blanks the cloned physical sidedef, and retains
  original line flags, blockmap and gameplay BSP ownership. Open boundaries
  with no height change need no overlay wall. Other height changes use the
  established independent wall route. Previously validated recessed boundaries
  retain their original rendering order and output. These extended boundary
  variants have structural/recovery tests but need Remaster visual testing.
- Multiple disjoint groups are supported (up to 32 groups, up to 8 planes per
  group; only 1–3 planes are tested so far). Separate groups may reuse any
  physical gameplay tags. Sector geometry is not modified dynamically.
- Preserve source wall texture hashes and offsets, but generated lines use
  the tested color-blending and occlusion flag recipe, not every special
  pegging, scrolling, decal, middle-texture or mirror combination. Moved
  one-sided middle textures are reconstructed as lower walls; their exact
  alignment, lighting and special flags may need additional work. The native visual appearance,
  particularly lighting, needs confirmation.
- Render-only geometry does not create solid floors/ceilings or support
  overlapping physical rooms. Movement synchronization, true 3D collision,
  arbitrary overlapping groups and special effects remain out of scope.
- Fixed-size 16-bit indices and signed coordinate limits are checked before
  output. The first pass also rejects very wide maps/off-map coordinate
  layouts, source BSP depth exceeding 128, and target leaves with more than
  256 vertices. It is a little-endian host implementation.
- Rebuild with this version, or restore first with -unbake before editing.
  The ordinary editor and older node builders do not understand BAKED 2.
- The 8-unit grid is not claimed to be suitable for every N64 map or budget.
  Stage 7 closed volumes, motion and unusual lighting require game testing. N64 and projectile behavior are outside this stage.

## Next integration

Have Doom Builder 64 Classic validate and restore BAKED 2 on load. It
should never expose generated anchors, donors or pruned geometry to the
mapper. Load the FS2 direct associations; maintain original indices when
editing/renumbering geometry, show linked Surface Sectors and Surface
Linedefs, and serialize the updated links. The editor can present a Create
Surface operation without a second tag system. It should save to a
temporary WAD and replace the map only after successful compilation.
Per-surface grid options, additional ENHANCED preprocessing flags, moving
surfaces, and editor visual-mode preview remain later stages. FS1 does not
need to be supported by the editor.

## Donor lighting and middle-texture pegging

Generated native wall fragments now retain the physical linedef's gradient,
mirror and pegging bits instead of forcing color blending. The original
physical line is still unchanged. Reconstructed upper/lower/middle spans
translate their source texture anchor into the synthetic lower-wall slot.

Standalone bands and cap-owned floating-volume walls with a **middle-slot**
donor use the normal middle texture rules: default = authored ceiling/top;
Lower Unpegged = authored floor/bottom; Upper Unpegged = world Z; Lower
Unpegged takes priority if both are set. These anchors refer to the original
donor range, not the clipped display range. Legacy lower/upper material slots
retain their previous native step pegging. The conversion is static: moving
the donor with a macro does not move its generated render helpers. The
builder does not have texture dimensions; bottom pegging uses the equivalent
repeating-texture anchor, subject to native offset wrap and mirror behavior.

A generated visible plane, standalone band or floating-volume wall forwards
only local lighting sector specials 1, 2, 3, 8, 9, 11, 17, 202, 204, 206 and
208, plus the authored Sync Specials flag for those effects. Two visible
faces from different donors with lighting effects use distinct render
owners, even when they could share scrolling controls. Sector tags, secret,
damage/crushing and other gameplay flags remain on the original sectors.
Sequence Starter (205) is not forwarded because it requires a real sector
sequence. The original sector special is still present on the authored
control. A copied random/strobe thinker can have a different phase from
other generated owners of the same donor; Sync Specials retains the native
global thinker-family semantics rather than providing donor-specific sync.
Legacy false-plane step walls may share cap owners and are not independently
animated by their texture-style donor in this version.

## Physical wall sliding

The Doom 64 loader obtains each linedef's sliding angle from a SEG
beginning at that linedef's original first vertex. ENHANCED wall aliases
and grid clipping can remove this SEG while the original collidable
linedef remains in the BLOCKMAP. Without the original angle, movement
along vertical or diagonal walls can stick even with correct collision
geometry.

After generating all BSP leaves, the compiler preserves any missing
or changed native angle initializer by appending its original SEG to
the end of SEGS, outside every SSECTORS and LEAFS range. These records
initialize the physical linedef at load time without drawing duplicate
walls or affecting the BSP. The original BLOCKMAP is unchanged; generated
render lines and ownership anchors remain excluded. BAKED 2 checksums
include the complete SEGS lump, including these loader-only records.
