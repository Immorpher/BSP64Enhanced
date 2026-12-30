# BSP64 Enhanced

BSP64 Enhanced is a multithreaded nodebuilder for Doom 64 featuring blockmap compression, sidedef compression, REJECT optimization, BSP tree optimization, Nintendo 64 rendering safeguards, and support for the Doom 64 Enhanced map format.

It originates from Diema's [DMA-BSP64](https://github.com/darkhaven3/dma-bsp64), which incorporates features from [ZokumBSP](https://doomwiki.org/wiki/ZokumBSP) into Kaiser's [D64BSP](https://github.com/MP2E/d64bsp), itself based on [glBSP](https://doomwiki.org/wiki/GlBSP) and ultimately the original [BSP](https://doomwiki.org/wiki/BSP_(node_builder)) nodebuilder. Various AI agents have been used in feature planning, code cleanup, and debugging.


## Installation

BSP64 Enhanced is designed to work with Doom Builder 64 and its derivatives. Copy `BSP64Enhanced.cfg` and `BSP64Enhanced.exe` into the `Compilers\Nodebuilders` folder of your Doom Builder 64 installation. Open Doom Builder 64 and select your preferred BSP64 Enhanced configuration under Tools → Nodebuilder.


## Usage

BSP64 Enhanced automatically reduces the size of compiled map data, allowing mappers to create larger and more complex maps while minimizing changes to gameplay.

- **BLOCKMAP:** Redundant linedefs are automatically excluded based on their flags, specials, tags, and adjacent sector heights. Identical and overlapping block lists are compressed, and alternative blockmap origins are evaluated to reduce lump size and remain within the engine's signed 16-bit offset limits.
- **SIDEDEFS:** Identical sidedefs are merged while preserving those involved in actions, texture scrolling, and switches. Unused texture offsets are also disregarded when merging fully untextured sidedefs.
- **REJECT:** A multithreaded geometric line-of-sight algorithm identifies sector pairs that cannot see each other. Two-sided openings are conservatively treated as potentially open to accommodate moving sectors. This can improve runtime performance in maps with many idle enemies.
- **VERTEXES, SEGS, SSECTORS, NODES and LEAFS:** Optimized BSP partition scoring minimizes unnecessary segment splits and sector subdivisions. Maps with up to 4000 linedefs evaluate four partition presets and select the one producing the smallest combined geometry lumps. Larger maps use the best all-round preset to reduce compilation time.

### Normal Mode

Linedefs can be manually omitted from the blockmap using the **No Blockmap** (`0x10000000`) flag or by combining the Always Show on Automap and Never Show on Automap flags. Besides reducing blockmap size, this allows for unconventional collision and traversal effects. Removing a linedef from the blockmap may also prevent its actions from being triggered.

Linedefs of the same tag can be forced to merge their sidedefs using the **Merge Sides** (`0x20000000`) flag. This can increase texture scrolling speeds and allow multiple switches to activate together. Care should be taken when merging sidedefs across different sectors.

The sector special 999 (**Blind to Monsters**) prevents monsters from seeing between that sector and other sectors through the REJECT table.

### Compress Edges Mode

Use `-compedge` (or `-e`) to enable more aggressive blockmap compression. Eligible linedefs bordering sectors with floor height differences of 16 units or less and at least 64 units of vertical clearance are omitted. Additional safeguards preserve geometry necessary for traversing small steps and gaps.

This mode can improve monster navigation but may occasionally allow players to approach walls more closely. Linedefs with actions, tags, switch properties, collision flags, or differing adjacent sector tags are protected from automatic edge compression.

### N64 Mode

Use `-n64` (or `-n`) to reduce rendering artifacts caused by the Nintendo 64's texture coordinate and geometry limitations. BSP64 Enhanced checks subsectors for excessive coordinate ranges, subdivides large polygons exceeding 512 map units along either axis, and checks compacted leaf polygons for convexity.

Additional partition geometry is hidden from the automap and excluded from the blockmap.

### Enhanced Format

Doom 64 Enhanced is an extended map format that uses an additional `ENHANCED` lump to provide advanced mapping features:

- False flats for effects such as deep water, floating surfaces, and fake ceilings.
- Floating sectors and wall bands for layered architectural detail.
- Independent top and bottom clipping grid densities for sprite and surface sorting.
- Invisible collision geometry using **No BSP** linedefs, and hidden sector planes using **No Flats**.
- Additional controls for blockmap inclusion, sidedef merging, **Blind to Monsters**, and custom sector and linedef labels.

BSP64 Enhanced compiles these features into native Doom 64 map data without requiring engine modifications. Generated geometry is optimized to minimize unnecessary lump sizes, while the original editable map data is preserved for subsequent editing.

### Command-line Options

These options can be added to `BSP64Enhanced.cfg` or used when running the nodebuilder from the command line.

**General Options**

| Option | Description |
|---|---|
| `-q` `-quiet` | Quieter output without level statistics |
| `-f` `-fast` | Faster compilation using the original node-building approach |
| `-w` `-warn` | Show additional warning messages |
| `-xr` `-noreject` | Preserve the existing REJECT lump |
| `-e` `-compedge` | Enable aggressive blockmap compression |
| `-n` `-n64` | Subdivide subsectors to prevent N64 rendering distortion |
| `-nb` `-noblockrem` | Disable automatic blockmap line removal |
| `-unbake` | Restore editable Enhanced maps without nodebuilding |

**Advanced Options**

| Option | Description |
|---|---|
| `-m` `-mergevert` | Merge duplicate vertices |
| `-b` `-maxblock ###` | Set the blockmap truncation limit |
| `-c` `-factor ###` | Set the cost assigned to SEG splits |
| `-xp` `-noprog` | Disable the progress indicator |
| `-xu` `-noprune` | Disable linedef and sidedef pruning |
| `-s` `-skipselfref` | Ignore self-referencing lines |
| `-xt` `-notrials` | Build the BSP tree once using classic partition scoring |
| `-xo` `-noorigin` | Disable blockmap origin optimization |


## Building

### Installing MSYS2

First you will need the command-line software building package for Windows called MSYS2 here: https://www.msys2.org/

For this example, MSYS2 is installed into this directory: "C:\msys64"

After installation, msys64 will open up automatically, otherwise go to "C:\msys64" and run "msys2.exe".

In the "msys64" command window, check for updates with the command "pacman -Syu".
Enter "Y" to proceed with updates if it finds updates to apply. The command window may close after updates, run "msys2.exe" again if this happens. Keep checking for updates with "pacman -Syu" until all updates are done it will say "there is nothing to do".

### Installing the Compiler

In the MSYS2 folder, "C:\msys64\" in this example, open "mingw32.exe".

Install make function with the command "pacman -S make".

Install the GCC toolchain with "pacman -S mingw-w64-i686-toolchain", choose option "3) mingw-w64-i686-gcc", and enter "Y" to proceed with the installation.

Check the GCC version with "gcc --version" and if it shows the GCC version, then the installation has worked. Otherwise perhaps the wrong option was chosen in the previous step.

### Compiling BSP64 Enhanced

Clone this repository to a subdirectory of the "msys64" folder, which in this case is "C:\msys64\BSP64Enhanced".

In the "mingw32.exe" command window, move to the BSP64 Enhanced directory, which in this case is done with the "cd 'C:\msys64\BSP64Enhanced'" command.

Compile BSP64 Enhanced with the command "make".

In the "bin" folder of the "BSP64Enhanced" directory you will now have the nodebuilder executables.

## Experimental false surfaces

See [FALSE_SURFACES.md](FALSE_SURFACES.md) for the opt-in ENHANCED (FS2) false surfaces, trimmed walls and floating volumes.
