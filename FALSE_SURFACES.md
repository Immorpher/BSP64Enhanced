# Experimental false-surface compilation (FS1)

This opt-in prototype bakes non-solid horizontal planes into Doom 64 BSP
geometry. It is not a new gameplay special, a new runtime plane type, or true
3D collision. Maps without either an ENHANCED or legacy FSURFACE lump follow
the existing build path. Doom 64 Remaster playtesting confirmed the native
single-, two- and three-plane and hanging-ceiling fixtures. The two-group
fixture exposed a top seam in its single-plane pool. Independent ownership
of the submerged wall, ordered before the two surface donors, fixed that
seam in the diagnostic variant; this stage incorporates that arrangement
for all single-plane groups. Both the generalized full-grid and the
perimeter-only variants were verified in Doom 64 Remaster on the single
staircase and independent-pool fixtures. The optimized arrangement is now
the default.

## Authoring format

Add an ASCII lump named `ENHANCED` after the map's ordinary lumps, e.g. after
`MACROS`. The metadata belongs to the map, not to the IWAD. `ENHANCED` reserves
a general-purpose map metadata name; the header `FS1` identifies the
current false-surface schema. Future extensions will require a versioned
format change; unrecognized directives are rejected, not silently ignored.
Legacy prototype source lumps named `FSURFACE` are accepted and migrated
to `ENHANCED` in baked output. A map with both lump names is rejected.
Baked markers under either name are refused. Example:

```
FS1
group 101
sector 1
sector 4
plane -24 45900 45900 1
plane -88 9566 9566 1
end
group 202
sector 8
plane -48 45900 45900 8
end
```

- `group` is a positive, map-local false-surface ID, separate from gameplay
  sector tags. Groups may be defined in any order.
- Each `sector` is a zero-based physical SECTORS index. A group can cover
  several sectors (including physically higher platforms or lower ceilings).
  Each sector can belong to one group in FS1. Add the planes to the same group
  if they share the same footprint.
- `plane` fields: world Z height, upward-facing flat texture hash (decimal),
  downward-facing flat texture hash (decimal), physical sector index to copy
  the five color references from. The example hashes match the original test
  room's texture references; no texture data is embedded.
- One plane defines both faces at the same height. Planes are automatically
  sorted highest-first. Heights must be distinct and between the group's
  lowest real floor and highest real ceiling.
- `#` starts a comment. One directive per line. `end` closes a group.
- The editor must update member indices and lighting references whenever
  sectors are renumbered. In an editor UI, a false-surface group can function
  like a separate tag, but it must not overwrite the engine's physical tag.

Use ordinary physical sectors, valid two-sided boundaries and normal upper
and lower wall textures. Do not manually add donor sectors or split geometry
for this pass. Keep the source WAD. Compile to a separate file:

```
BSP64Enhanced.exe -xt input.wad -o input_baked.wad
```

`-xt` is optional; the ordinary trial-build settings and `-n64` remain
available. The output's trailing ENHANCED is replaced with `BAKED 1` so the
patched builder will refuse to nodebuild a compiled result. It is diagnostic
metadata only, not an engine feature. Doom 64 Remaster loaded the original
FSURFACE marker and the renamed ENHANCED seam test maps successfully.
If necessary for another loader, remove it from a
**copy of the compiled WAD** using a lump editor; never nodebuild that copy.
Keep all remaining lump bytes and their ordering intact.

## Compilation

1. Build the normal BSP and BLOCKMAP, then process only subsectors whose
   physical sector is a group member.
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
   Multi-plane groups retain the original tested arrangement.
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

- Static, enclosed pools surrounded by dry sectors: all outside-facing
  group boundaries require the adjacent non-member floor at or above the
  highest false plane, and a ceiling at least as high as the group's real
  maximum. The marked boundary itself must be full depth. Internal floors
  and ceilings may vary. One-sided group boundaries and adjacent distinct
  groups are rejected rather than silently producing broken geometry.
- Multiple disjoint groups are supported (up to 32 groups, up to 8 planes per
  group; only 1–3 planes are tested so far). Separate groups may reuse any
  physical gameplay tags. Sector geometry is not modified dynamically.
- Preserve source wall texture hashes and offsets, but generated lines use
  the tested color-blending and occlusion flag recipe, not every special
  pegging, scrolling, decal, middle-texture or mirror combination. Only the
  moved upper/lower wall is reconstructed. The native visual appearance,
  particularly lighting, needs confirmation.
- Render-only geometry does not create solid floors/ceilings or support
  overlapping physical rooms. Movement macros, floating boxes with separate
  footprints, true 3D collision, arbitrary overlapping groups and special
  effects are not in this first pass.
- Fixed-size 16-bit indices and signed coordinate limits are checked before
  output. The first pass also rejects very wide maps/off-map coordinate
  layouts, source BSP depth exceeding 128, and target leaves with more than
  256 vertices. It is a little-endian host implementation.
- Never edit or rebuild baked WADs; always regenerate from the physical
  source. The ordinary editor and any older node builder do not yet
  understand this metadata.
- The 8-unit grid is not claimed to be suitable for every N64 map or budget.
  Live N64/KEX rendering, motion, unusual lighting and actor/projectile
  behavior require game testing.

## Next integration

Have Doom Builder 64 Classic store and edit FS1 groups, their member sectors,
and the ordered list of plane height/texture/color settings. Display the
authored planes in visual mode without adding mapper-visible helper linedefs.
Export the source metadata to a temporary copy, run the patched node builder
to a separate destination, and playtest the compiled WAD. Keep the external
lump format versioned as more properties (motion tags, grid shape/size,
footprints, lighting settings) are introduced.
