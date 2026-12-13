# Porting notes

## Phase 1: the decomp's C code compiling for the SH-4

### How it compiles

The decomp only builds with IDO 5.3 (byte-matching), and its headers depend on IDO's
preprocessor: macros called with fewer arguments than they take, `##` pastes that do not
form a token, comment tricks (`BITFLAG`, `_AI_CMD`, `CPPLib.h`). GCC's preprocessor rejects
all of that, and the non-IDO branches (`#ifndef __sgi`) are empty stubs for editors. So the
build has two stages:

1. **IDO preprocesses** (`cc -E`), recompiled as a native program from the IRIX binaries the
   decomp ships (`dc/build_ido.sh`).
2. **GCC compiles** the result (`sh-elf-gcc -ml -m4-single -std=gnu89 -funsigned-char
   -fms-extensions -fpermissive`).

Before stage 1, `dc/tools/strip_line_comments.py` mirrors `src`, `include` and `assets` into
`build/src-nolc` without `//` comments. In `-E` mode IDO reads an apostrophe in one ("Don't")
as an open character constant, and the directives on the next lines get lost. Line breaks
are kept, so line numbers match the decomp.

Then `dc/tools/fixups.py` applies the source changes GCC needs to that mirror. The submodule
stays untouched.

Between the stages, the `.i` gets three edits:
- `#pragma region`/`endregion` (editor folding) become blank lines;
- line markers indented by IDO move to column 1;
- `#pragma pack(0)` becomes `#pragma pack()`.

`dc/include` comes first in the include path and holds:
- `PR/ultratypes.h`: the N64 types. The decomp's non-N64 branch has indented `#include`
  lines that IDO does not process.
- `stdint.h` and `stddef.h`: types for SH-4 ILP32, the same widths as the N64.
- `stdarg.h`: GCC's builtins, not the MIPS convention.

`TARGET_N64` is left undefined (`TARGET_DC` instead); `platform_info.h` gets the byte order
from `__BYTE_ORDER__`: little-endian.

### Decisions

- **Endianness.** The Dreamcast's SH-4 runs little-endian. Display lists stay as two native
  `u32` words per `Gfx` (the N64's big-endian data will be converted word by word when it
  loads). The bitfield views the game reads (`Gfx.dma`, `Gfx.loadtile`) get little-endian
  versions with their fields in reverse order within each word. Byte views (`Tri.v[]`)
  become shifts of `w1`.
- **`char` is unsigned**, as in IDO (`-funsigned-char`).

### Fixups (dc/tools/fixups.py)

| File | IDO took | GCC fix |
|---|---|---|
| `bondtypes.h` | `game/chrobjdata.h` (arrays of `ItemModelFileRecord`…) before the structs are defined | included at the end |
| `bondtypes.h`, `prop.c` | `CCTVRecord` with two `pad` (inherited `s16` + own `s32`) | the own one is `lookpad`, the one `setupCctv` reads (**to check against the ROM**: a word load, not a halfword) |
| `gbi.h`, `lightfixture.c` | `Gfx` bitfields only big-endian | `GdmaLE`/`GloadtileLE`; `tri.tri.v[n]` → `w1` shifts |
| `audi.c`, `crash.c`, `chraction.c` | a local array initialized from a global one | declaration + `__builtin_memcpy` |
| `bg.c` | `specialportalarray`: structs with an initialized flexible member, walked as bytes up to `&g_BgCurrentRoom` (its N64 neighbour) | a flat byte array, walked up to its own end |
| `ob.c` | `fileGetIndex(u8 *)` vs `(char *)` in `ob.h` | the header's type |

### Assets

- **obseg files** (models `C…Z`/`P…Z`/`G…Z`, levels `bg_*_seg`, text `L…E/J`, setups,
  stan): the game copies them from ROM with `romCopy`, at the address in
  `file_resource_table` (`hw_address`), and takes a file's size as the distance to the next
  one. They stay where they are: `dc/tools/gen_romsyms.py` turns every symbol `ob_seg.s`
  would place into an absolute symbol equal to the file's offset in the US ROM (from
  `scripts/filelist.u.csv`, plus `end_<name>`), 1431 symbols. On the Dreamcast, `romCopy`
  will read the user's ROM on the disc at those offsets. (The `L…P` text banks are PAL only.)
- **Assets in C** (`animationtable_*`, `font_*`, `oddtextures`, `rarewarelogo`,
  `assets/font/*.c`): compiled by GCC like the game, so their data is already in the
  SH-4's byte order. All 9 compile.
- Loaded files are still big-endian N64 data: converting them after decompression, per
  structure type (models, rooms, setups), is phase 2/3 work.

### The game's assembly

- `random.s`, `chrObjRandom.s` → `dc/src/dc_random.c`: the same 64-bit generator in C,
  checked against a literal transcription of the MIPS shifts over 1,000,000 steps (demos and
  AI depend on the exact sequence).
- `math_sincos.s` → `dc/src/dc_math.c`: the game's own `sinf`/`cosf`, single precision
  (polynomial, reduction by n·π with `round.w.s`, `cosf(x)` = `sinf(x + π/2)`), transcribed
  operation by operation with no fused multiply-add. They are strong symbols, so on the N64
  they replace libultra's weak `sinf`/`cosf` for every caller (libultra's `gu` functions
  included); libultra's double precision versions remain only as `fsin`/`fcos`. With
  libultra's in their place, a guard's path around an obstacle came out one ulp off
  (`sub_GAME_7F03130C`), his patrol drifted, and the Dam demo's seed check failed at block 217.

### libultra on KallistiOS (dc/src/ultra)

| File | What |
|---|---|
| `thread.c` | N64 threads → KOS threads (priorities mapped, inverted scale); message queues keep the N64 fields (the game reads them), one mutex + condition variable; events (`osSetEventMesg`); `osSetIntMask(OS_IM_NONE)` disables interrupts (as on the N64, it stops preemption); `osGetCount`/`osGetTime` at the N64's 46.875 MHz; timers as threads |
| `pi.c` | the cartridge: the user's ROM on the disc (`/cd/GE007.Z64`, or `/pc/` through dcload), read at the offsets the game asks for; `osPiStartDma` is done at once and posts its message |
| `vi.c` | the retrace message from the Dreamcast's vblank (interrupt → semaphore → thread, sending blocks); frame buffers only recorded |
| `cont.c` | pads through maple (provisional mapping in the file); EEPROM 4 Kbit in RAM (VMU later); no Controller Pak |
| (gu) | not the port's own: libultra's `src/libultra/gu` sources (`align.c`, `rotate.c`, `scale.c`, `translate.c`, `perspective.c`, `ortho.c`, `lookat.c`, `lookatref.c`, `normalize.c`, `mtxutil.c`) compiled as they are, so every matrix gets the N64's float operations, in the N64's order, through the game's `sinf`/`cosf`. `mtxutil.c` writes `Mtx` as native words (16.16, integer halves then fractions), as the port's own `gu.c` did. That `gu.c` is gone: its `guAlignF` took the length of x and z before normalising the direction, so a thrown grenade's matrix came out huge |
| `audio.c` | `alBnkfNew` (the banks made native); the AI: the output buffers to an AICA stream (see Sound) |
| `aspmain.c` | the RSP's audio microcode: the audio task's command list run in C (see Sound) |
| `misc.c` | caches and TLB do nothing; RSP/RDP tasks "done" at once (SP/DP events); FPU control register; crash handler internals |

Compiled by `dc/shim_cc.sh` (KOS/newlib headers first, the decomp's after; libultra's
`bcopy`/`bcmp`/`bzero` declarations renamed in the shim, newlib's are the ones linked).

### Segments and the link

- `gen_romsyms.py` also gives every other segment the game copies from ROM its US ROM
  offset: fonts, animations, Rare logo, image table, images, sound banks, demo recordings
  (`ramrom_*`), `unknown2`. Every use takes the size as `End - Start`, so `Start` = 0 and
  `End` = the size. **All data loaded with `romCopy` arrives as in the N64's memory
  (big-endian)**; conversion happens in one place per data type when it loads (phase 2/3).
  The assets compiled in C serve only what the code reads directly by symbol (e.g.
  `dlBasicGeometry`).
- The game's memory: a 4 MB arena (`dc_main.c`). `_bssSegmentEnd` points at it (boss.c
  hands memory out from there), and a fixup in `tlb_manage.c` ends the N64's TLB area at its
  end. The Dreamcast's P1 is `0x80000000 + physical`, like MIPS KSEG0, so the game's
  `PHYS_TO_K0`/`K0_TO_PHYS` round-trip correctly.
- `dc/ld/dc_syms.ld`: the remaining symbols from the N64 link (code segment for the crash
  handler, microcode, boot and TLB as 0).
- More fixups:
  - `xldtob.c`/`xprintf.c`: a double's 16-bit halves in little-endian order;
  - `xstdio.h`: `_Printf` with `char *`;
  - `str.c`: newlib's `strtol`;
  - `tlb_manage.c`: the end of the arena.

### Status: phase 1 done

`dc/build.sh` builds `build/dc/ge007.elf` from scratch: the 174 C files of the game (plus
libultra's printf core), the port's C, and the link with KallistiOS. **No undefined
symbols.**

| | Size |
|---|---|
| Code | 930 KB |
| Data | 235 KB |
| BSS (4 MB arena included) | 4.7 MB |
| **Total** | **~6 MB of the 16 MB** |

Phase 2 (running):
- a disc image with the ELF and the ROM (needs `makeip`, i.e. libpng), or the ELF in an
  emulator with the ROM reachable;
- seeing the boot run up to `mainproc` and its threads, with debug output;
- converting the loaded data (big-endian) per type.

Known points to check:
- `CCTVRecord.lookpad`;
- `guAlignF` (done: libultra's own, see the table above);
- the alignment of 8-byte types (sh-elf aligns `double`/`long long` to 4, MIPS to 8) in
  structures read from data;
- warnings hidden with `-w`, to go through.

## Phase 2: running

### The disc

`dc/make_disc.sh` builds `build/dc/disc/disc.gdi` for Flycast:
- **IP.BIN:** from KOS's `makeip`, built without libpng (`dc/tools/build_makeip.sh`: its
  logo module replaced, the port uses no logo).
- **The image:** `dc/tools/mkgdi.py` is our own ISO 9660 writer (no `mkisofs` needed). Track 3
  at LBA 45000 holds IP.BIN, `1ST_READ.BIN` (the ELF as a binary) and the user's ROM as
  `GE007.Z64`.

KOS's `/cd` only mounts the low-density area (track 1). So `pi.c` reads the ROM from the
high-density area itself: it takes the high-density TOC, finds `GE007.Z64` in track 3's
root directory, and reads its sectors with a 512 KB cache (16 chunks of 32 KB, LRU).
`/cd` and `/pc` (dcload) remain as fallbacks.

Testing: Flycast 2.7 (`toolchain/flycast`, downloaded from its releases) with its HLE BIOS
(reios: no Sega BIOS needed) and `-config config:Debug.SerialConsoleEnabled=yes`, which
prints the debug output (KOS's `printf`). Flycast now and then fails while starting itself
("Verify Failed ... driver.cpp"): launch it again.

### Data from ROM made native (dc/src/dc_endian.c, alBnkfNew)

- **The music sequence table** (`music.c`): its count and entries, after each read.
- **The sound banks** (`.ctl`): `alBnkfNew` relocates the offsets as libultra's does and
  converts the whole tree once each: banks, instruments, sounds, envelopes, wave tables,
  ADPCM loops and books, raw loops (and a raw wave's 16-bit samples, in the RAM copy).
- **A compact MIDI sequence's header** (`cseq.c`, a fixup): its track offsets and division
  are read from the file in place, byte-swapped.

### The crashes, and what caused them

All three came from the decomp relying on the N64's memory layout or byte order, or from
code GCC treats as undefined:

| Symptom | Cause | Fix |
|---|---|---|
| main thread stuck in `texLoadFromDisplayList` for 20 s, then "SH4 exception when blocked" | the global image table (`oddtextures.c`) is segment 2 on the N64: the game adds its copy's address to segment offsets; our symbols are absolute addresses, so it walked random memory. It also read commands byte by byte in N64 order | the table used in place (`globalbank_rdram_offset = 0`); display list byte reads at `k ^ 3` (`image.c`, `bg.c`, `lightfixture.c`, `propobj.c`; halfwords at `k ^ 1`) |
| silent reboots (a jump to 0 runs the BIOS) | `texLoad` read `g_Textures` entries as raw memory in N64 layout (`word & 0xFFFFFF`), but the table is compiled in C with GCC's little-endian bitfield layout: wrong ROM offsets, a `romCopy` past a stack buffer, a smashed return address | those reads go through the fields (`.dataoffset`, `.hitTexture`) in `image.c`, `chrprop.c`, `propobj.c` |
| (latent) | `&ptr_texture_alloc_start` used as a whole `struct texpool`: on the N64 the next variables were its fields | real storage (`dc_texpool_storage`, aliased in `dc_syms.ld`) |
| (latent) | `validationGroupCursors[-3] = groups;` (`initpathtablelinks.c`), an IDO stack-layout trick: GCC turns the out-of-bounds write into `abort()` | dropped; `abort()` now prints its caller and stops instead of rebooting |

Also:
- **Shim fixes:**
  - `osSetIntMask` has no shared state now: the previous mask comes back from the calling
    thread's own SR;
  - a thread whose function returns is forgotten.
- **GCC flags against optimizations that assume well-defined code:** `-fwrapv`,
  `-fno-aggressive-loop-optimizations`, `-fno-isolate-erroneous-paths-dereference`,
  `-fno-delete-null-pointer-checks`.

### Debugging aids

- **`DC_TRACE=1 dc/build.sh`:** `-finstrument-functions` on the game; `dc/src/dc_trace.c`.
  - Prints each function's first call (`> fn from site`).
  - Prints every call from a chosen function on (`sTraceAllFrom`).
  - Every frame, prints the last function each thread entered (`L tid fn site`).
  - Decode the addresses with `sh-elf-addr2line -f -e build/dc/ge007.elf`.
- **`DC_THREAD_REPORT=1`** (`vi.c`): each game thread's saved PC, PR and stack pointer every
  second, with a `!` if the stack pointer is outside its stack.
- **`dc_log` writes straight to the debug port** (`dbgio`): stdio's buffer delayed lines
  and lost the last ones at a crash.

### Graphics tasks: what held them, what broke after

| Symptom | Cause | Fix |
|---|---|---|
| no graphics task, ever | the VI shim moved "current" frame buffer on every swap, so current != next forever, and the scheduler (`__scTaskReady`) waits for them to match | as on the N64: the swap names the next buffer, the retrace makes it current (`vi.c`) |
| main loop asleep for good | `initModelHitEntryFreeList` writes a ModelHitEntry[600] pool from `g_ModelHitEntries`, declared as `char[0xC]` + 30 placeholder variables (contiguous on the N64): it wrote links over `gfxFrameMsgQ`'s capacity, so every retrace message was dropped | one real 600-entry table; `g_ModelHitEntriesPenultimate` = entry 598 (`dc_syms.ld`) |
| KOS panic, thread list corrupt (~4 s) | zlib's Huffman tables (up to 1440 entries, 0x2D00 bytes) in 0x2100-byte buffers, or in `music.c` a single `struct huft`: the excess went past the main thread's stack into KOS's thread structures | every Huffman buffer gets the maximum (`ob.c`, `bg.c`, `music.c`, `image.c`); texture decode buffers too |
| crashes only with `DC_TRACE` | the game's own `str.c` and `sprintf` replaced newlib's for KallistiOS, which then ran instrumented game code | `str.c` dropped (newlib's), the game's `sprintf` renamed `dc_game_sprintf` |

Also:
- **Stacks:** game threads run on our own stacks (`thread.c`, 64 KB each), between 4 KB
  guard zones; an overflow lands in a guard, not in KOS's heap.
- **Build flags:** `-fno-toplevel-reorder -fno-common` keep the decomp's declaration order,
  so placeholder blocks stay contiguous.
- **Finished threads** sleep instead of exiting (KOS reused their memory while the game
  could still name them).
- **`abort()` inside an interrupt** stops without sleeping (that turned one assert into a
  double fault).

More debugging aids:
- **`DC_TRACE_QUIET=1`:** the hook only records, nothing prints (no thread waits on the
  debug port).
- **`DC_TRACE_WATCH*`:**
  - `_STACKS`: a write into a stack guard;
  - `_THREADS`: a broken KOS thread structure;
  - `DC_TRACE_WATCH`: a watched variable changed.
- **`DC_SSP=1 dc/build.sh`:** `-fstack-protector-all` on the game: a function that wrote past
  its locals stops the game on return with `stack smashed: … %08x` (an address in it, for
  `sh-elf-addr2line`). Remember `dc/make_disc.sh` after `dc/build.sh`: the disc is not rebuilt
  by it.
- **`DC_MQ_DEBUG=1`:** the first send to, and block on, each message queue.
- **`DC_CFLAGS`:** passes such flags to the port's C.

### The 18-second assert: an RLE fill of 2 MB

`sem_signal` asserted in the vblank interrupt on the VI shim's semaphore, which held
`0xFFFFFFFF`. It was one stray fill, about 1.9 MB of `0xFF`: from 132 KB below the end of the
game's arena, through its guard, the ROM cache and the thread stacks, into `cfb_16`.

The interrupted thread's saved context (printed by `abort()`) named it: `rle_expand_8bit`,
called by `sub_GAME_7F008DE4` on the `unknown2` block from ROM. `rle.c` read each image's
width and height as native `u16` from big-endian data, so `w * h` exploded. Fix: the three
RLE readers take the header in the data's byte order.

`abort()` now reports what is useful after a crash in an interrupt:
- the interrupted thread's PC, PR and stack return addresses;
- the semaphores involved;
- the extent of a `0xFFFFFFFF` fill.

### The gun barrel intro: animations

`initializeGunBarrelIntro` looped for good in `while (startframe < 0) startframe +=
animation->unk04;`: `animation` was `ptr_animation_table + &ANIM_DATA_bond_eye_walk`. On the
N64 the animation data is a segment linked at 0, so its symbols are offsets; ours were the
addresses of the C arrays.

- **Symbols as offsets:** `dc/tools/gen_animsyms.py` makes every `ANIM_DATA_*` an absolute
  symbol equal to its segment offset, read from the compiled object. `dc/build.sh` first checks
  that the object's `.data` is the ROM block word for word (it is: 59,360 bytes, 0 words
  differ). The compiled copy is not linked; the data comes from ROM as on the N64.
- **Headers:** right after the copy, `dc_swap_anim_table` makes each header native, before
  the game relocates its offsets. `ANIM_DATA_empty` (offset 0) is not a header: it is the
  idle animation's descriptors and bitstream. Swapped as one, the word at +8 turned the idle's
  root height (`valueOffset` 0x043B) into 0x5090, so Bond's `standheight` was 2114.4 instead
  of 160.3. That height was computed once per stage, which started the camera about 1954
  units too high, changed the portal clipping and broke the demos' sync.
- **Descriptors:** the 6-byte u16/u8/u16 records stay big-endian, and `model.c` reads their
  two `u16` with `dc_be16`.
- **Bitstream:** read byte by byte, as on the N64.

The general rule for N64 data, as this showed:
- it arrives as in the N64's memory and is made native once per type, or read big-endian
  where its layout does not fit 32-bit words;
- where the decomp places a segment at 0, its symbols stay offsets.

### Status

- **Stable:** the game runs its title sequence and the gun barrel intro without stopping,
  60 s and more, with no crash, panic or assert.
- **Graphics:** a graphics task every frame, 60 a second.
- **Not drawn yet:** the display list interpreter is phase 3.
- **Next:** draw (phase 3); go through the warnings hidden with `-w`; check the data each scene
  loads (models: obseg files, rooms, setups) as it is reached.

Points to check:
- `gunfire.c:800` writes `((f32 *) stackpad2)[-8]` (a stack-layout trick);
- other "first piece + placeholders" blocks, and buffers sized by IDO's frame layout.

## Phase 3: drawing

### The renderer (dc/src/gfx/dc_gfx.c)

- **The lists:** GoldenEye's display lists use Fast3D's encoding plus Rare's `G_TRI4` (0xB1:
  four triangles; 4-bit vertex indices, X and Y of each in `w1`, Z in `w0`; an all-zero
  triangle is skipped). Walking the first frames' lists showed them followable, with 0
  invalid addresses.
- **Frames:** each graphics task (`osSpTaskStartGo`) is one PowerVR frame (KOS's `pvr_*`).
- **On the CPU, what the RSP did:**
  - the projection and modelview stack (`G_MTX`/`G_POPMTX`, from N64 16.16);
  - the 16-vertex buffer in clip space (`G_VTX`);
  - the viewport (`G_MOVEMEM`).
- **Triangles:** `G_TRI1`/`G_TRI4` with depth 1/w, scaled from 320x240 to 640x480.
- **Background:** a fill of the colour buffer over the screen (`G_FILLRECT`).
- **Textures (`dc_tex.c`):**
  - **RDP state:** `G_SETTIMG`, `G_SETTILE`, `G_SETTILESIZE`, `G_LOADBLOCK`/`G_LOADTILE`
    (what each TMEM address was loaded from), `G_LOADTLUT` (palettes), `G_TEXTURE` (scale and
    tile; `s`/`t` scaled at vertex load as the RSP does, the tile's shift and origin applied
    per triangle).
  - **Formats:**

    | N64 | PVR |
    |---|---|
    | RGBA16 | ARGB1555 |
    | RGBA32, IA4/8/16, I4/8 | ARGB4444 |
    | CI4/CI8 | ARGB1555, through their palette |

    Power-of-two sizes, the extra filled from the edge; mipmapped up to 256 (below).
  - **Cache:** in VRAM, keyed by source, format and size, emptied at the next frame when full.
  - **Modes:** wrap/mirror/clamp map to the PVR's repeat/flip/clamp; texels are modulated by
    the vertex colour.
  - **Texel layout, two kinds, told apart by address:**
    - decompressed by the game (its pool): native u16/u32 elements, bytes in order;
    - compiled in C as u32 arrays (in `.data`, `_etext`..`_edata`: the Rare logo...): the
      N64 word layout, 16-bit element i at `[i ^ 1]`, byte i at `[i ^ 3]`.
  - First result: the Rare logo, textured and in perspective.
- **Lighting (F3D):**
  - lights from `G_MOVEMEM` (`G_MV_L0`…: colour bytes 0-2, signed direction bytes 8-10)
    and their count from `G_MOVEWORD`/`G_MW_NUMLIGHT`; the ambient is the light after the
    directional ones;
  - the vertex normal (`cn`, signed) goes into eye space with the modelview and is
    normalized; colour = ambient + Σ light · max(0, n·L), clamped, alpha from the vertex.
- **Texture generation (`G_TEXTURE_GEN`):** reflection mapping. `s`/`t` come from the eye-space
  normal against the lookat axes (`G_MV_LOOKATX/Y`), from -1..1 to the range of `G_TEXTURE`'s
  scale.
- **Combiner (first reading):**
  - `G_SETCOMBINE`, cycle 1 RGB `(a - b) * c + d`, decides whether the texture is used and
    where the colour comes from (shade, primitive, environment or white);
  - the texture is modulated by that colour;
  - the Rare logo, for one, is TEXEL0 × PRIMITIVE, with lighting only driving its reflection
    mapping.
- **Result:** the Rare logo lit, with relief and reflections, its lettering readable.
- **The three PowerVR lists:**
  - triangles are buffered per list while the list is walked, then sent opaque, punch-through,
    translucent (the PVR sorts the last per pixel);
  - the RDP render mode picks the list: `ZMODE_XLU` → translucent, `CVG_X_ALPHA` or alpha
    compare → punch-through, blended without depth writes → translucent, else opaque;
  - depth compares with `G_ZBUFFER` + `Z_CMP` and writes with `Z_UPD`;
  - alpha from the colour source and the texture (`MODULATEALPHA`) outside the opaque list,
    the texture's alpha ignored (`PVR_TXRALPHA_DISABLE`) when the combiner's alpha reads no
    texel. A destroyed crate (Train, demo 13) is `TEX_EDGE` (`CVG_X_ALPHA`: punch-through)
    with alpha = shade + environment. Multiplied by its texture's alpha, the PowerVR cut all
    of it, and only its lettering (an opaque decal) stayed, floating over the wall behind it;
  - `G_SETOTHERMODE_L/H` tracked.
- **2D:**
  - `G_TEXRECT` (+ `G_RDPHALF_2` s/t, `G_RDPHALF_CONT` dsdx/dtdy) → a screen quad (copy mode:
    a quarter of dsdx, inclusive right edge);
  - `G_FILLRECT` not over the Z buffer: the background colour if it covers the screen, else a
    quad (fill mode: the fill colour, inclusive edges).
- **Row-by-row images:** title screens draw an image as one one-row texture rectangle per
  row, each row with its own primitive colour (a gradient). Consecutive rows of the same
  image (next row in memory, same x and width) are gathered into one quad over one texture of
  the block, with the top and bottom rows' colours at its edges (the PVR's interpolation is
  the game's gradient). One conversion, cached, instead of 300 512x8 textures a frame (they
  filled VRAM and halved the frame rate).
- **Addresses:** the game also passes physical addresses (its `K0_TO_PHYS`: `0x0C...`, DC RAM);
  `resolve()` takes them when segment 12 is unset.
- **Resolution:** the title screens use a 440-wide frame buffer; N64 pixels scale by
  640 / the width `G_SETCIMG` gives.
- **Result:** the gun barrel screen's full-screen image with its gradient, and translucent 2D
  over it.
- **Models from ROM (`dc_model.c`):** `load_object_fill_header` decompresses a model file and
  the game turns its offsets into pointers. `dc_swap_model` runs first and makes the file
  native:
  - the switch and texture tables;
  - the node tree (24 opcodes, each record with its own layout), following every field that
    names a node;
  - vertices (collision ones with a pointer at 8);
  - display lists word by word.

  Shared structures are converted once.
- **Model textures:**
  - **The rewriter:** the game rewrites a model's display lists when it loads them
    (`texLoadFromGdl` in `tex.c`, also used for rooms), expanding its texture references into
    load commands. It dispatched on each command's byte 0 in N64 order, so it recognized
    none; with byte 3 of the native word, the textures come out as CI with their palettes,
    as the game sets them.
  - **TLUT mode:** with it on (other mode H, `TT_RGBA16`/`TT_IA16`), 4- and 8-bit textures
    are palette indices whatever their format says; IA16 palettes convert as
    intensity/alpha.
  - **Odd rows:** textures the game decompresses have their odd rows pre-swapped for TMEM
    (`texSwapAltRowBytes`). It reports each region, and the conversion undoes the swap there.
- **Still to do:**
  - clipping (triangles behind the eye are dropped);
  - translucency and the combiner;
  - texture rectangles (2D: text, HUD, logos);
  - model data loaded from ROM, still big-endian.

First image: the intro's first 3D object (about 18 s) in perspective, in the right place
(the lit surfaces flat grey, vertex colours where unlit).

Colours and 2D, second pass:

- **Blender:** without `FORCE_BL` (or the translucent Z mode) the RDP blends only at polygon
  edges (anti-aliasing, e.g. `G_RM_AA_OPA_SURF`), so those polygons go in the opaque list.
- **Palettes:** `LOADTLUT` reads from the image at `(uls, ult)` like a tile load; GoldenEye
  keeps a texture's palette in the same image, after its texels and smaller levels. The
  palettes the game decompresses are big-endian bytes (`image.c`).
- **Texels inside model files** (display lists pointing into the file) stay big-endian:
  `dc_swap_model` reports each such `SETTIMG` to `dc_tex.c`.
- **Text:** the fonts (kerning table and glyph records) and the language banks' offset
  tables come from ROM big-endian (fixups in `textrelated.c` and `language.c`).
- **SP/DP events:** a long frame (many new textures) can fill the scheduler's queue with
  retraces; the SP/DP completions it refuses are sent again at the next retrace, else the
  game waits forever for the frame to finish.

Intro sequence and stability:

- **Blood animation:** `die_blood_image_end` marks the end of the blood data by its address;
  GCC put it (a variable set to zero) in `.bss`, so the animation never ended. A fixup keeps
  it in `.data`, right after the images.
- **Signed enums:** IDO's enums are signed ints. GCC makes an enum unsigned without negative
  values (or with constants past `INT_MAX`): the end of the intro cast table (`body < 0`) was
  never seen. `BODIES` and `HEADS` are made signed by fixups.
- **Model converter bounds:** `dc_swap_model` gets the file's size as loaded and touches
  nothing past it; headers whose tables do not fit are left alone (logged).
- **Texture pool reuse:** before the game decompresses a texture into its pool, what
  `dc_tex.c` noted or converted in the pool's free space is dropped (`dc_tex_forget`).
- **Small textures:** a power-of-two texture under the PVR's minimum size (8) is repeated,
  not padded with its edge, so tiled textures keep their period.
- **Mipmaps** (`dc_tex.c`, "Mipmaps"): textures of up to 256 a side, drawn in 3D, are
  mipmapped: far ground and walls no longer shimmer and crawl as the view moves. The N64's
  sampler read the full-size texture at any distance.
  - The PVR mipmaps only square, twiddled textures. A non-square one (most of GoldenEye's:
    the ground at Dam is 64x32) fills the square along its shorter side as the tile reads
    past that edge (`stretch_axis`): repeated, its last texel repeated (clamped), or
    mirrored copies in turn (an even number: the PVR's own flip at the square's edge goes on
    with them). The coordinates are then for the square (`DcTex.w`, `h`: u = s / side reads
    the same texels), and the levels are those of the texture as drawn. Clamped and mirrored
    both: stretched, interpolated linearly, the coordinates those of w x h. The key's `edge`
    bits (clamped, mirrored, by axis) keep apart the same texels read in different ways.
  - Each level is the average of four texels of the one above, weighted by their alpha (a
    transparent texel's colour does not darken a cut-out's edge); ARGB1555's one bit of
    alpha is kept where the average reaches a half, so cut-outs keep their coverage.
  - Layout: the levels from 1x1 up, the 1x1 at 6 bytes in; the header's mode 3 bit 31 (in
    the format word: KOS ORs it in). `DcTex` gives the size the coordinates are for (`w`,
    `h`) and the size in VRAM for the header (`vw`, `vh`).
  - Not mipmapped: 2D rectangles and row-by-row images (drawn at their size or larger),
    textures over 256.
  - **The upload is rounded up to 32 bytes:** `pvr_txr_load` copies whole store-queue blocks
    and drops the rest. A 64x64 chain is 10928 bytes: its last 16 (the bottom right corner of
    the top level, in twiddled order) kept what VRAM held before, a freed texture's texels,
    and the tiled ground showed dark spots.
  - Cost: Dam's frame rate the same (29.6-29.7 fps); a third more VRAM a texture, twice for
    a 2:1 one. A new texture's conversion takes about twice as long as unmipmapped (the
    image is read once as before, then the square and the levels: about as long again).
    At first it took seven times as long, a hitch as new textures came into view (8-50 ms
    for a 64x32 or 128x32, 15 fps for a moment): the non-square ones were all stretched
    (four texels interpolated a texel), the channels converted with integer divisions (in
    software on the SH-4) and floats. Now by tables and fixed point, the alphas' weighted
    average by one float reciprocal, and filled rather than stretched.
- **Self-hangs:** the game's empty endless loops on bad data (`ob.c`, `zlib.c`, `image.c`)
  call `dc_hang`, which logs where and sleeps instead of starving every thread.
- **Console log:** `run_and_shoot.sh` runs Flycast under a pseudo-terminal
  (`dc/tools/shots/pty_log.py`), so nothing is lost in its buffer when the machine stops.

- **Texel layout per load:** the sampler reads odd rows with the halves of each 64-bit word
  swapped; `LOADBLOCK` swaps word *i* while loading when `(i * dxt >> 11) & 1`; `LOADTILE`
  loads rows as they are. `dc_tex.c` follows that per texel (`texel_offset`), for every
  source, instead of guessing which textures the game pre-swapped.
- **Dynamic textures:** textures outside the program's data, model files and the texture
  pool (e.g. the blood animation, decoded each frame into dynamic memory at the same
  addresses) are checked by content once a frame and converted again when they change.
- **The ammo icon:** `ammo_related[].IconImage` (`gun.c`) holds segment 2 addresses
  (`0x02000C84`: the 9mm icon's offset in the global image table), which the HUD adds the
  table's copy to. With the table used in place (`globalbank_rdram_offset = 0`) it read from
  `0x02000C84` itself and the bullet between the two ammo counts never showed. The compiled
  section has the N64's layout (the same offsets: checked against the ROM's segment), so a
  fixup adds its start instead (`gunfire.c`, the hands' counts and the watch's).
- **The stop after the cast credits (~64 s):** at the next level start `texReset` ran again
  on the global image table (`assets/oddtextures.c`), compiled in C and used in place. On
  the N64 it is copied fresh from ROM each time; here the previous loads had already
  replaced its texture numbers with the loaded textures' addresses, so `texLoad` read
  addresses as texture numbers, got sizes from outside the texture table and copied
  hundreds of KB from ROM into its 4000-byte stack buffer, over every thread's stack (jumps
  into data, "SH4 exception when blocked", silent resets). The table is now in a section of
  its own (`dc_globalimages`, by a fixup), kept pristine at start-up and restored at each
  `texReset` (`dc/src/dc_segments.c`). `dc_main.c` also reports CPU exceptions with the
  whole context (KallistiOS prints only the PC). Note: GCC's soft-gUSA atomics leave a
  small negative value in r15 for a few instructions; a saved context with r15 near
  0xFFFFFFF8 is legitimate.
- **Level files (`dc/src/dc_level.c`, calls inserted into `bg.c`):** the stand file
  (clipping tiles: a u16, two bytes left, two halves, then x/y/z/link halves per point; a
  tile's point count is the top nibble of its tail half, which a fixup reads that way in
  `stan.c` since GCC puts the first bit field at the bottom); the background file's
  directory (header, rooms, environment data, portals and their points, up to the first
  room's data, the same layout in every level); each room's vertices and display lists once
  decompressed. The level after the credits now loads completely (`lvlStageLoad`).
- **The reset at the level's first frame:** `stanTileDistanceRelated` clears 16 words of
  the one 4-word record it is given; on the N64 the caller's padding after the record took
  the rest, here the saved return address was zeroed and the return went to address 0 (the
  boot ROM: Flycast restarts, no exception). A fixup clears one record.
- **Clipping as the RSP clips:** against the near plane (z >= -w) and the edges of the RDP's
  scissor (`G_SETSCISSOR`) as planes in clip space, plane after plane (Sutherland-Hodgman:
  position, texture coordinates and colour interpolated), the polygon left (up to 8 vertices)
  sent as one zigzag strip; 2D rectangles are cut to the scissor too. A first version clipped
  at w = 0.01 only: vertices just in front of the eye projected to enormous screen coordinates
  (whole-screen triangles over the logos and the cast). A guard band of twice the screen came
  next; the scissor replaced it when the demos showed the level spilling over the letterbox
  bars of their 440x330 frame (the view is the 180 lines from y = 30).
- **Combiner as colour plus offset:** the combiner is evaluated per vertex twice, with the texel
  inputs at 1 and at 0. The PowerVR draws texel * colour + offset colour (on textured
  polygons), so the result at 0 is the offset and the difference the colour: exact for
  formulas linear in the texel. The sky's lerp from the environment colour (the fog blue) to
  the shade colour by the cloud texel needs it; with the texel as a plain factor the sky came
  out as the cloud colour.
- **Fog:** `G_FOG` puts the RSP's fog factor in the shade alpha (z/w times the `G_MW_FOG`
  multiplier plus its offset, 0-255); a blender whose first cycle is fog colour by shade alpha
  (`G_RM_FOG_SHADE_A`) mixes the fog colour (`G_SETFOGCOLOR`) in. Folded into the two colours:
  both scaled by 1 - f, the fog colour times f added to the offset.
- **Raw RDP triangles (the sky):** `sky.c` works out its triangles' edges and colour and
  texture gradients itself and sends the RDP command through the RSP, a double word at a time
  (`G_RDPHALF_1` high word, `G_RDPHALF_CONT` low word, `G_RDPHALF_2` for the last). Decoded:
  the corners from the edges (XH/XM on the top vertex's scanline; with XM apart from XH, a
  flat-topped trapezoid, so up to five corners), colour and S/T/W at each from the gradients.
  The RDP interpolates colour linearly on the screen, the PowerVR with perspective from the
  same 1/w as the texture: over a sky whose W falls twentyfold to the horizon the top corner's
  colour covered nearly all of it, so each piece is cut into an 8x8 grid of triangles.
- **Decals:** polygons in the decal Z mode (`ZMODE_DEC`: the arrows painted on the dam's road,
  the monitors' screens on their cases) lie on the surface they mark. The RDP lets them through
  at equal depth; here they are drawn with 1/w scaled by 1.0005 and an equal-or-nearer test, or
  the two fought over each pixel (flickering arrows, monitors showing their grey case).
- **Two textures multiplied (explosions):** the explosion frames combine TEXEL0 * TEXEL1 in
  their first cycle (`G_CC_INTERFERENCE`): a 56x56 IA8 smoke image by a 16x14 RGBA16 fire
  colour image on the next tile, read four times slower (its shift 2) and clamped. The
  PowerVR takes one texture, so the cache makes their product (`DcTexKey`'s second texture:
  read through the tiles' shifts and origins, bilinear like the RDP's sampler); drawn with the
  smoke alone they were white clouds, and with the fire read texel by texel, blocks.
- **Overlays and the PowerVR's list order:** the first-person gun is drawn last and without
  the depth test, over whatever the RDP had drawn. The PowerVR draws its opaque list before the
  punch-through and translucent ones, whatever the order they were sent in, so the railings
  (punch-through) came out over the gun; and the gun's own pieces are in different lists (the
  KF7's wooden handguard is a translucent surface, drawn on the N64 over a black block it
  hides, the receiver over it). What is drawn without the depth test after a depth-tested
  triangle of the frame (an overlay: the gun, the HUD) gets a depth in front of the scene that
  grows with the order it is drawn in, and an equal-or-nearer test: the N64's order, whatever
  the list. What comes before the world (the sky, backgrounds) still writes none. Such
  triangles are held back until it is known what follows them: when depth-tested ones come
  next, they were part of the scene and go as they are (untested, at their own depth). Dam's
  mountains are drawn without depth through the fence's portal (its scissor their outline),
  the fence after them; as overlays they covered the fence (a blue patch over it).
- **RGBA4 and RGBA8 textures:** the RDP has no such texel formats and reads them as I4 and
  I8. The shadow under Bond in the gun barrel intro is one: `texSelect` looks for its texture
  in the global pool, the intro loaded it into its own, and the image entry's format (RGBA,
  8 bits) is used. Decoded as an unknown format (opaque white) it was a light quad at his feet,
  drawn translucent over the soles (the shoes flickered as he walked).
- **The depth buffer's clear:** the game sets the colour image to the depth buffer as a
  physical address (`0x0C...`) where the depth image is virtual: compared as written, the clear
  (`0xFFFC`) became a white background (the white sky behind the level, white frames between
  scenes).
- **Background plane depth:** KallistiOS puts it at 1/w = 0.0001; the N64's w runs far larger
  than a Dreamcast game's (1/w down to 1e-8), so it is set to 0 (`pvr_set_zclip`).
- **Stage setup files (`dc/src/dc_setup.c`):** converted section by section as the game walks
  them (waypoints and groups, intro commands, object records, patrol paths, AI lists, pads,
  bound pads, pad names). Each structure's layout comes from GCC itself:
  `dc/tools/gen_layouts.py` compiles a probe with -g and reads every scalar's offset and size
  from its DWARF; `dc/tools/gen_setup_layouts.py` builds `build/dc/setup_layouts.c` (object
  records by type as the game's sizepropdef sizes them, intro commands by type). Checked
  offline against all 34 setup files in the ROM. A demo's header (ramromreplay.c) is
  converted the same way (its recorded input is bytes): its stage was read byte-swapped.
  Two record types the decomp declares only as placeholders were converted as words, but
  the game reads them by halves and bytes: an objective (`objective_entry`: the text id the
  half at 0xA, the minimum difficulty the byte at 0xF, a flag at 0xE) and a watch briefing
  page (`watchMenuObjectiveText`: the text id at 0xA). Swapped as words, the text ids read 0
  and every difficulty 0: the watch's objectives page listed A to D, all of them on any
  difficulty, with no text, the letters drawn over each other; its briefing pages had none.
  `gen_setup_layouts.py` lays both out by those fields.
- **`init_path_table_links`:** the waypoint group loop walked through
  `validationGroupCursors[-3]`, outside a local array (an IDO stack layout trick); GCC made
  it a trap (abort). The cursor is `validationGroup` itself.
- **Undefined behaviour from the PC port's findings:** github.com/jkdansereau/goldeneye-pc-port
  (MIT) hit the same classes on GCC; its fixes that are not about 64-bit pointers are applied
  by `UB_FIXES` in `dc/tools/fixups.py` (arrays too small for what is written, writes and reads
  past arrays, uninitialised reads, a missing return), each tagged with its decision id. Also:
  `tileStack[64]` (the walk checks its limit of 41 only after a whole tile's neighbours, so it
  reaches 40 + pointCount: 41 was still short, and the dam returned into the arena from a
  smashed return address), `chrpropsRenderPass`'s room list of 8, the demo header advanced by its N64
  size (232: u64 alignment 8). (libultra's double precision `sinf`/`cosf`, now only `fsin`/`fcos`: their double constants,
  `du` in `guint.h`, are two words most significant first, and the SH-4 keeps a double's least
  significant word first; with them unswapped every coefficient and pi were garbage and the
  intro's logos and cast broke. The game itself uses its own single precision `sinf`/`cosf`:
  see "The game's assembly".)
- **Floating point as IDO's:** `-ffp-contract=off` on the game: GCC fused `a*b+c` into the
  SH-4's `fmac` (one rounding where the R4300 rounds twice).
- **Demo desync (fixed):** a demo replays recorded pad input and checks the random seed's low
  byte at every block (`ramrom_replay_handler`); a mismatch fades to the title. The Dam's demo
  now plays to its end, cycle after cycle. Four causes, found one after the other against an
  N64 reference (below):
  - `ANIM_DATA_empty` converted as an animation header (`standheight` 2114.4 instead of
    160.3): fixed in `gen_animsyms.py`, see "Headers";
  - libultra's double precision `__cosf` in place of the game's single precision `cosf`: a
    guard's path one ulp off, his patrol drifting (block 217): `dc_math.c`;
  - the port's own `guAlignF` (a thrown grenade's matrix huge): libultra's `gu` sources;
  - bullets never hit an object's triangles, nor a room's: `bgTestHitOnObj` (`propobj.c`)
    and its room twin in `bg.c` read the command through `*((s8 *) gdl)` and the texture's
    `G_SETTIMG` through `*((u8 *) tcmd)` (N64 byte 0, here byte 3), and `G_TRI4`'s vertex
    numbers through `((u16 *) gdl)[k]` (N64 halfword k, here k ^ 1): `gfx_command_reads` in
    `fixups.py`. At block 354 Bond's shot hit an object (type 0x3F) on the N64 (`objHit`,
    which ends the shot); on the port it went through to the wall behind, whose impact drew
    228 more random numbers.
- **The other demos** (`DC_DEMO=n`, one log line `demo: out of sync at block N` when one
  fades out: `demo_sync_log` in `fixups.py`):
  - `WeaponStats.b44[4]` (recoil timings) shares a union with `s32 RecoilSpeed`, which the
    stats table initialises (`0x04080300`): here the word is little-endian, so N64 byte k is
    `b44[k ^ 3]` (`recoil_bytes`). Read as written, the PP7 left its recoil after 3 ticks
    instead of 12 and fired again a frame early (Facility's second demo, block 36);
    with it Frigate 1 and Train came into sync too;
  - Dam 2 fades out at block 68 on the N64 as well (ares: the seed check fails there, df
    against a recorded cc, after an explosion's random draw): the port matches it call for
    call (600 random numbers compared), fade included. The recording does not replay to its
    end on the N64 either;
  - Facility 3 (block 103; the first difference at block 97): a windowed door's opaque
    distance is read as one s32 over `CullDist`, `soundType` and `fadeTime60` (offset 0xC4),
    600 on the N64; read natively it was huge, so the glass never turned opaque and its
    portal (71, rooms 55 and 56) stayed open. The port drew the rooms behind it, marked two
    guards there as seen (`CHRFLAG_HAS_BEEN_ON_SCREEN`), and so never cloned them as the N64
    did (`glass_door_distance` in `fixups.py`). Found by comparing, at block starts, the guard
    table (`g_ChrSlots` 0x8002CC64, 476 bytes each), the drawn room list (0x8007FFA0, count
    at 0x8004483C) and the portals (`g_BgPortals` pointer at 0x8007FF80, 8 bytes each);
  - Runway 1 (block 365; first difference at block 364, an explosion damaging one object
    fewer): `vtxstore_allocate` took each pool's entry count as halfword 1 of an s32, the low
    half on the N64 and the high half (0) here, so no request for a deformed object's
    vertices ever found room, and an object already deformed was removed instead
    (`RUNTIMEBITFLAG_REMOVE`, propobj.c) at block 362 (`vtxstore_counts` in `fixups.py`).
    Found from the RNG callers (one fewer draw in the explosion's object loop), then the
    objects' damage at block starts (`g_Props` 0x80069C38, 52 bytes each), then which
    code freed the object;
  - Bunker 2 (block 618; first difference at block 617, a shot light shedding 134 glass
    shards against the N64's 106): extract_vertex_indices_from_triangle reads the packed
    triangle commands by halfwords as well as bytes, and the halfwords were still in
    native order (N64 halfword k is at k ^ 1), so the light's hit triangle took other
    vertices and other edge lengths (`lightfixture_bytes` in `fixups.py`);
  - with these fixes every demo replays as on the N64: 13 to their end, and Dam 2 to its
    block 68, where the N64 fades out as well.
  - N64 addresses used for the gun: `gunTickHandState` 0x7F064B28,
    `g_CurrentPlayer` at 0x8007A0B0 (hands at +2160, 936 bytes each, as here).
- **The N64 reference: ares (nightly) and its GDB server.** `toolchain/ares-nightly/` (not in
  git), started with `--setting Developer/DebugServerEnabled=true` (port 9123, IPv4),
  `Boot/AwaitGDBClient=true` and `Input/Defocus=Block`, and given the focus back to the app
  that had it at once: a key that reaches ares opens its menus or unloads the game. Driven
  from Python by a minimal remote serial protocol client:
  - let it boot freely 15 s before the first breakpoint (the game's code pages are mapped
    by the TLB on the way);
  - stop at `select_ramrom_to_play` (0x7F0C0970) and write a seed into `g_randomSeed`
    (0x80024460) that picks the demo wanted;
  - number blocks by `address_demo_loaded` (0x8008C5F4: the ROM address of the next
    block), walked from the ROM, rather than by counting breakpoint stops: until near the
    block of interest, halt every 0.3 s and read it, with no breakpoint set. Hundreds of
    stops left the game hung (a still frame at 60 VPS);
  - get past a breakpoint with a breakpoint on the next instruction and a continue, not a
    single step: ares stepping into an exception left the game at 0x80000180 for good;
  - a breakpoint on `randomGetNext` (0x7000A450) logs each call's return address and seed.
    It misses calls, but the seeds alone line the N64's calls up with the port's
    (`dc_random.c` can log the same), and the first one whose caller differs is the place.
  - N64 function addresses: the decomp's `Address:` comments; the game segment's code is
    uncompressed in the ROM at 0x34B30 + (address − 0x7F000000).
- **`DC_DEMO=n`** (`DC_CFLAGS="-DDC_DEMO=n" dc/build.sh`): the attract mode always plays demo n
  of `ramrom_table` (the random number is still drawn).
- **Flycast on macOS 27:** v2.7 fails at start when given a disc on its command line (flycast
  issue 2611); `run_and_shoot.sh` uses a master build in `toolchain/flycast-master` when present
  (or `$FLYCAST`).
- **Pad names:** a setup file's pad name tables are shorter than the pads (the dam: 205 names
  for 367 pads) and the AI lists follow them: converting one name per pad word-swapped the
  start of the AI lists (the dam hung in its AI). Names are converted up to a NULL one.
- **The first-person gun:** `gunRenderFirstPersonGunModels` copies its `ModelRenderData`
  template from `&D_80035CC0`, a lone word that on the N64 sits right before gun.c's
  `D_80035CC4[]` (the rest of it: z-buffer on, flags 3). The two land apart here, so the
  flags read 0 and `subdraw` walked the gun's nodes without emitting a display list. A
  fixup assembles the template from both.
- **`dc_log` is serialised:** KallistiOS's serial writer turns the port off for good when it
  waits too long for room in the FIFO, which two threads writing at once can cause (logs
  that stopped mid-run while the game went on).

### Frame rate

Every 120 frames the log reports the frame period and its parts (`gfx time`: the display
list's interpretation, the sending thread's wait and its submission: "A steady 30 fps"
below). Built with
`DC_CFLAGS=-DDC_PERF_DETAIL=1`, it also splits the display list (texture lookups, colours,
emission, vertices, raw RDP triangles, rectangles: the timers themselves cost a few ms).
The screen's top left corner shows the frames a second over the last half second
(`fps_overlay`, a 3x5 pixel font as untextured rectangles in the translucent list, at a
depth in front of everything; green from 29.5, yellow from 20, red below);
`DC_CFLAGS=-DDC_FPS=0` removes it.
The PowerVR never held a frame up: the time went to the display list, on the CPU. On Dam's
opening flyover (2,000-3,400 triangles) it took 90-200 ms a frame (4-9 fps), menus and the
gun barrel 15-25 ms; the game's own frame ~15-18 ms.

- **Colours:** the combiner was decoded per vertex, twice (texels at 1 and 0), through
  switches. It is compiled into input slots once per state (`combine_compile`), and the
  results are kept by shade colour and a hash of the state (`vertex_colors`: 4096 entries; a
  level's lit vertex colours come back each frame, materials alternate).
- **Texture lookups:** each textured triangle searched the cache linearly (512 keys of 56
  bytes) and the big-endian and decompressed regions (up to 1024 each). Now: the tile's last
  answer while no texture command came in between (`sTexState`) and the cache stays the same
  (`dc_tex_generation`); a 64-entry memo by key; a hash table of the entries.
- **Dynamic textures' checksum** by words.
- **Clipping:** each vertex's outcode once per clip state (scissor, viewport): a triangle
  wholly inside is drawn without clipping, wholly outside one plane dropped.
- **The sky's raw RDP triangles:** each grid point was evaluated for every grid triangle
  touching it (576 colour and S/T/W evaluations a triangle, gradients decoded each time):
  now the 45 points of each piece once, the gradients once.
- **Result** (demo 0): menus and the intro 50-58 fps, Dam's gameplay 50-56, its flyover
  18 fps at its heaviest (display list 35 ms for ~2,000 triangles).

**Sampling profiler.** Built with `DC_CFLAGS=-DDC_PROF=1`, `dc/src/dc_prof.c` samples the
program counter 2000 times a second (timer unit 1) and every 240 frames logs the busiest
16-byte buckets; `dc/tools/prof_report.py build/dc/ge007.elf <flycast.log> [report]` sums
them by function (keep a copy of the ELF the disc was built from). Lines:
`toolchain/dc/sh-elf/bin/sh-elf-addr2line -f -i -e <elf> 0x<bucket>`. The game's idle
thread (`idleproc`, labelled `piStatusRegReset`: it has no symbol of its own) is the time
left over. `DC_GAME_OPT=-O2` builds the game's code at -O2 (default -O1): no measurable gain.
What it found, and what was done:

- **The arena guard** (`dc_arena_guard_check`, 64 KB scanned at every retrace) took ~3% of
  the CPU: now once a second.
- **Submission** called `pvr_prim` for each 32-byte block (6 ms a frame on the flyover):
  each list now goes in one store-queue copy (0.5 ms).
- **`emit`** copied each block with libc's `memcpy`: eight word copies now, through a
  `may_alias` type. Plain `u32` reads of a vertex just written as floats may be moved ahead
  of the writes (strict aliasing), and the PowerVR then gets garbage: the screen stayed
  empty.
- **Vertices** are transformed by the SH4's matrix unit (`mat_load` once per vertex command,
  `ftrv` per vertex).
- **The combiner's evaluation** (which inputs it reads) was redone after every
  `SETCOMBINE`: now only when the combine words differ. Its compilation and the colour
  state's hash compare their state only after a write to it (`sStateGen`).
- **Fogged colours:** the shade alpha holds the fog's factor, different at nearly every
  vertex, so the colour memo missed. Unless the combiner reads the shade's alpha, the memo
  holds the combiner's output for the shade's RGB and the fog is mixed in after it. The
  sky's raw RDP triangles use the memo too.
- **Culling** takes the winding's sign from det(x y w) times w0 w1 w2, without the six
  divisions to the screen; outcodes are written out instead of a switch per plane.
- **Polygon setup** (list, header, texture and its coordinates' factors) is kept in `sPoly`
  while no state command (`sStateGen`), texture command (`sTexState`) or texture cache change
  came in between: a mesh's triangles share it. 5-9% off the heaviest display lists.
- **Result** (demo 0): gameplay and menus ~17 ms a frame (58-60 fps; 20-24 ms before), the
  opening flyover 25-50 ms (45-63 ms before), its display list 28-32 ms at the heaviest.

**Rooms recorded and replayed** (`room_call` in `dc_gfx.c`). A room's two display lists
(opaque, translucent) are the same every frame while it stays loaded. `bg.c` tags each one
(a `G_NOOP` with `0xC0DC0000` in its first word, the room and which list in its second:
`fixups.py`, `bg_room_replay`). The first time, the list is walked while its triangles are
recorded. Each corner is kept as a room vertex plus what poly_setup made for it (header,
texture key, coordinates, colours; under fog, the colours before the fog). After that the
list is not walked: its vertices are transformed and its triangles tested and sent from the
recording, and the state it leaves (modes, tiles, TMEM, the vertex buffer) is set as it left
it.
- **Chunks:** the triangles go in runs of 32, each with a box around its vertices. A box
  wholly outside the scissor drops the run unseen, and one wholly inside spares its
  triangles' clip tests.
- **Culling** uses each triangle's plane against the eye (det(x y w) = plane · minors of the
  matrix), before its vertices are touched. Its sign alone, as draw_poly culls after
  clipping: multiplied by the corners' w it flipped for triangles crossing the near plane,
  and floors under the camera vanished.
- **Dependencies:** only the state a list reads before writing it (mode bits, the constant
  colours its combiner reads, the tiles and TMEM entries it uses without loading them, the
  segments it resolves) is compared before a replay. A difference records the list again.
- **What makes a list unrecordable:** a matrix, light, scissor, rectangle or raw RDP
  triangle inside it, or lighting.
- **Forgetting:** a recording is dropped when its room is loaded or unloaded, or a vertex of
  it darkened (a light shot: `dc_gfx_room_forget`).
- **Checks:** one recording's vertices are checksummed each frame. `DC_ROOM_LOG` (in
  `dc_gfx.c`) logs why lists are not recorded or replayed. `-DDC_ROOM_VERIFY` walks each
  replayed list too, from the same state, and logs any vertex that differs.
- **Result** (Dam, Flycast): the frozen benchmark frame 19.4 → 15.4 ms, gameplay 21-23 →
  28 fps.

**A steady 30 fps.** With Bond walking around Dam, the frame rate swung between 60 and 20
(10-55 ms frames) and the CPU was idle a quarter to a third of the time. Three changes:

- **The graphics task starts at once** (`fixups.py`: `sched_task_now`, `rsp_task_now`). The
  game's scheduler (`sched.c`) takes new tasks only at a retrace; on the N64 the RSP and RDP
  ran beside the CPU and the wait cost nothing. Here the display list is interpreted on the
  CPU, so a frame whose logic and display list passed two retraces sent its task after the
  second and sat idle until the third: 20 fps. `rspGfxTaskStart` now also sends the
  scheduler a message of the port's own (670), on which it takes the task as its retrace
  handler would, without counting a frame, polling the pads or sending retrace messages.
- **Frames last two retraces** (`boss_frame_limit`): the main loop's limit is two retraces
  instead of one (`DC_FRAME_TICKS` in the game's flags; the test is against half a retrace
  less, as the game's own, so a frame started a little late still counts two). The logic
  steps by the retraces counted (`updateFrameCounters`), always two now.
- **An even pace** (`send_thread` in `dc_gfx.c`). Each scene was sent as soon as its display
  list was interpreted, and the PowerVR flips it in at the retrace after it is drawn. With
  frames ending either side of a retrace, a fifth to a third of the scenes were shown for
  one retrace and the next for three, which looks worse than a lower rate. Now a thread of
  its own sends them: once the last one has been flipped in and shown for
  `DC_FRAME_VBLANKS` - 1 retraces, and at a retrace's start, so it is drawn before the next.
  A vblank handler counts the flips (KOS's `frame_count`); it wakes the thread with
  `genwait_wake_all` and `thd_schedule(true)` (as `pvr_irq.c` does: without it the thread
  ran at its 20 ms timeout, mostly too late). Two sets of lists: the next frame's are made
  while the last ones wait. Waiting on the scheduler's thread instead held up the game's
  retrace messages and its next task, and a third of the frames came out late.
  - Textures about to be freed (`dc_tex_frees_pending`: a cache flush, stale entries) wait
    for the last scene to be sent and flipped in, as it may still read them.
- **Result** (Dam, walking, Flycast): 99% of the frames shown for two retraces (2,319 of
  2,341; before, 20-60 fps). Menus are at 30 too.

**Benchmark.** `DC_CFLAGS="-DDC_AUTOPAD=11 -DDC_BENCH"` freezes Dam's frame 45 s into the
mission and walks its display list 30 times with interrupts off: first with the rooms
walked, then replayed. It logs each pass's time (`bench: frozen frame`), the time inside
room lists, and a comparison of the two passes' PowerVR vertices (same count, identical,
moved, colours off by more than 2). `-DDC_ROOMS_OFF` turns the replay off.

## Sound

- **The library:** the decomp's audio library (`src/libultra/audio`, all but `bnkf.c`) and
  Rare's parts (`src/libultrare/audio`: the envelope mixer, the reverb, the effects setup)
  compiled as they are: the synthesizer, the compact sequence player, the event queue.
- **Two ways to play it.** By default the AICA's own channels play the voices and its DSP the
  reverb ("The voices on the AICA" and "The reverb on the AICA's DSP" below): the SH-4 mixes
  nothing. Built with `DC_CFLAGS=-DDC_AUDIO_RSP`, the SH-4 mixes them as the RSP did, with the
  reverb: the microcode, the AI and the cost below.
- **The microcode** (`dc/src/ultra/aspmain.c`): the audio task's Acmd list (ABI 1) run in C
  over a DMEM of its own: ADPCM, resampling, the envelope mixer, mixing, the pole filter,
  interleaving, loads and saves. DRAM addresses are the pointers themselves or `K0_TO_PHYS`'s
  (`0x0C...`). The states kept between frames are in a layout of its own, but the ADPCM
  loop state comes from the bank, native.
  - Rare's envelope mixer ramps linearly (`env.c`'s `_getRate`: a 16.16 step per 8 samples),
    not exponentially as libultra's. A rate of `0x7FFFFFFF` means "at once": the step is
    added in 64 bits, or the volume wrapped negative and the output clipped.
  - The resampler interpolates with a cubic (Catmull-Rom, a table of 256 phases) instead
    of the microcode's filter table.
- **The task runs on the audio thread** (`audi.c`, a fixup): at once, with the reply the
  scheduler sends when a task is done. Through the scheduler it waited for the graphics
  task, run on the scheduler's thread (up to 25 ms a frame in the mission intros): the audio
  thread made 20 buffers a second, not 30.
- **The samples** (the effects' and the instruments' `.tbl`, 1.2 MB) are read from the disc
  once at start (`dc_rom_preload`): the library DMAs a few hundred bytes at a time from all
  over them every audio frame.
- **The AI** (`dc/src/ultra/audio.c`): each buffer goes to a ring that a KOS stream (an AICA
  channel per side, 1024 frames) reads from a thread of its own. `osAiGetLength` reports
  what is queued (the ring and what the AICA still holds) beyond 1536 frames and the buffer
  just given, so the game's next buffer (`audi.c` sizes it by that) grows when the ring runs
  low and shrinks when it fills. A clock of its own instead lost the time of every late
  audio frame while the AICA played on, and the ring drained. About 100 ms from the game to
  the speaker.
- **Cost:** about 12% of the CPU in demo 0 (8-20% by scene), the microcode built with `-O3`
  and unrolled loops. Per audio task (a 33 ms frame, title music), 6.1 ms before the
  optimisations below and 4.5 ms after:
  - the saturation to s16 is one unsigned compare; in the mixes, the resampler and ADPCM
    the range of 4 (8) results is checked at once and the slow path taken only when one is
    out of range (GCC's two compares a sample took a branch on the usual path, twice);
  - the buffers are `restrict`: one sample's loads need not wait for the last one's store;
  - the envelope mixer works 8 samples at a time only while a volume ramps, then the rest of
    the call at once, its four gains worked out once and the outputs they leave unchanged
    skipped;
  - the resampler's 4 taps are `mac.w` (multiply-accumulate from memory);
  - the pole filter has one pole (the table's first half is zero): one multiply less.
  What is left (per task): the reverb's mixes 1.0 ms (95 a task: Rare's reverb sections),
  the envelope mixer 0.9 ms, ADPCM 0.8 ms, the resampler 0.75 ms, the pole filter 0.4 ms,
  the reverb's delay line loads and saves 0.4 ms.
- `DC_CFLAGS=-DDC_AUDIO_LOG=1`: every 30 buffers, the output's peak, the clipped samples and
  what is queued (`ai:`); every 30 tasks, the microseconds a task by command type, and how
  many (`asp:`; the clock's own reads add about 0.4 us a command).

### The voices on the AICA

`dc/src/ultra/aica.c` and the ARM7's program `dc/aica/arm.c` (sound RAM's layout and the
commands: `dc/aica/aica_iface.h`).
- **The synthesizer runs as before:** the players' callbacks, the updates each voice's envelope
  mixer gets, the voices' allocation. `alAudioFrame` (synthesizer.c's is renamed
  `alAudioFrameRsp`: `fixups.py`, `synthesizer`) walks each voice's updates as env.c's
  `alEnvmixerPull` does, in the same 160-sample chunks and with the same volume arithmetic, and
  makes timed commands instead of a command list: start a sample (with its pitch), pitch,
  volumes, stop. The audio task the game still sends is empty.
- **The ARM** runs each command when its tick comes. Its clock is timer A's interrupt every 16
  samples at 44100 Hz, 8 at the synthesizer's 22050: one step of the RSP's envelope mixer, so
  the volumes ramp as there (the 16.16 rate a step, clamped at the target). A voice is two
  channels panned hard left and right, each with its own level (TL, 1/16 octave): the
  equal-power pan and the separate left and right ramps are kept. The pitch is
  OCT/FNS (22050 x the resampler's ratio, clipped and quantized as `alResamplePull` does).
- **The samples:** each wave is decoded (aspmain.c's ADPCM decoder, `dc_adpcm_decode`) to
  16-bit PCM the first time it plays and kept in sound RAM from 128 KB to the end, allocated
  round the area as a ring; the waves in the way are dropped unless a voice still uses them or
  stopped less than a second ago. A loop's end is exclusive and the sample after it is the
  loop's start (the AICA interpolates with it); a sound played once ends in 32 samples of
  silence looped, so the channel stays keyed on until the synthesizer stops it (KYONEX keys on
  again every channel in release whose KYONB is set). The banks hold no wave over 65535
  samples (the AICA's loop registers are 16 bits) and loop only for ever; decoded they are
  4.2 MB, so the cache matters: a new wave costs about 2 ms of the audio thread (Dam: 8 at
  the start, 180 KB).
- **The time:** a frame's commands wait until the game gives its buffer to the AI
  (`osAiSetNextBuffer`, a frame later). The buffer is then queued after the last one in the
  AICA's time, and each command is due at its sample's tick. `osAiGetLength` reports what is
  queued beyond 1024 samples and the buffer just given, so the game sizes its frames to keep
  that much ahead: about 90 ms from the synthesizer to the speaker.
- **What differs:** the AICA interpolates linearly: against the mix without reverb (measured
  before the DSP played it), recorded from Flycast over the menus
  and Dam, the same within 0.5 dB up to 2 kHz, 2 dB more at 2-4 kHz, 2-5 dB less at 6-10 kHz,
  far less of the images above 11 kHz; the pitches the same (the spectrum's peaks within 1 Hz)
  and the loudness over time as close as two runs of the mix are to each other.
- **Result** (Dam, Flycast): the audio's 8-20% of the CPU gone; gameplay 29.6 fps (the game's
  30 cap) where the mix gave 25-29.
- **The ARM's program** is kept built in `dc/src/ultra/aica_arm.h`: `dc/aica/build.sh` makes it
  again (clang for the ARM7TDMI, Apple's has the target; `armlink.py` lays the object out at 0,
  as Apple's clang has no ARM linker).
- `DC_CFLAGS=-DDC_AUDIO_LOG=1`: every 60 buffers, the commands, the cache's misses (their KB
  and time), commands dropped, underruns, commands the ARM ran late, and what is queued
  (`ai:`); at the start, the DSP's program (`dsp`, `madrs`).

### The reverb on the AICA's DSP

The effects bus of the N64 mix (each voice's wet amount, `env.c`) went through Rare's reverb
(`reverb.c`'s `alFxPull`, GE's own parameters: six sections over a delay line of 6400 samples).
`dsp_build` (`aica.c`) writes the same reverb as a program for the AICA's DSP, set up once,
when the synthesizer's first frame finds the effect.
- **The sends:** a voice's volumes are scaled by the larger of its dry and wet amounts (the
  ARM's TL); the dry path's level is DISDL and the DSP's IMXL, both in steps of 3 dB, so the
  wet amount is also given by the input bus (ISEL 0-3), which the program scales by 0, 0.75,
  1.5 or 2.25 dB less: the wet level to 0.75 dB.
- **The program** (63 of the 128 steps, 10 of the 64 ring addresses): the four buses into
  the delay line (x 0.707, as `alFxPull`'s L + R mix), then each section as `alFxPull` does
  it, a sample at a time: `y = z + ff x`, `x + fb y` stored back at the section's input,
  `y` through the low-pass and stored at its output, `gain y` to the output, EFREG 0 (both
  sides, 0 dB). The DSP runs at 44100 Hz: the delays are doubled and each low-pass's pole is
  the square root of the N64's (the same time constant). The chorus of the last section
  (+-0.3 samples) is left out: its output is not used and the modulation is not heard. The
  ring (16384 words, 32 KB) is at the end of sound RAM (`AI_RING`); the samples' cache stops
  before it.
- **What the builder minds:** an MRD's value reaches MEMS two steps on (IWT) and can be read
  a step after that, so the taps a sample needs are all read first; memory is touched only on
  odd steps; a value is stored (TEMP, the ring, EFREG) by the step after the one that makes it
  (SHIFTED is the last step's ACC), and a TEMP index moves a sample on each sample (what is
  written at k is read at k + 1 a sample later: each low-pass's state is written at one index
  and read at the next); a step of four zero words is not a no-op (it changes ACC).
- **RBP and RBL first:** the DSP runs whatever program it holds as it is written, and until
  RBP/RBL are set its ring is sound RAM's start, the ARM's program: the first stores of a half
  written program overwrote the ARM's code there (the FIQ handler among it) and the sound
  stopped. `dsp_setup` sets the ring, clears it (`0x6000`: the float format's zero), then the
  addresses, the coefficients, the program, and the output's level last.
- **Checked:** the program run through a Python copy of Flycast's DSP interpreter (the
  logged program) against `alFxPull`'s sections a sample at a time: the same to -39 dB at
  44100 (the coefficients' 13 bits, the ring's float format); against the N64's rate, the
  tail's level within 0.2 dB over its first second. Recorded from Flycast (Dam), what the
  reverb adds to each band is what it adds to the SH-4's mix, within 0.3 dB (+1.2 dB at
  250 Hz up to +2.6 at 2 kHz, +0.5 at 6 kHz).
- **Cost:** none on the SH-4 (Dam 29.6-29.7 fps, as without the reverb).
- **Flycast runs the DSP only with `aica.DSPEnabled = yes`** (Settings, Audio, "Enable DSP";
  off by default): without it there is no reverb, the rest plays the same. The Dreamcast always
  runs it. `run_and_shoot.sh` turns it on.

### Screenshots

`dc/tools/shots/run_and_shoot.sh <seconds> <dir> <second>...` runs the disc in Flycast and
captures **only Flycast's window** (`screencapture -l`, the window found by
`dc/tools/shots/flycast_window.swift`, built into `build/dc/flycast_window` with
`swiftc -O dc/tools/shots/flycast_window.swift -o build/dc/flycast_window`). It starts Flycast
again when it fails while starting itself.

## Menus

The front end now runs from the title to a mission: folder select, mode select, mission
select, difficulty, briefing, and the mission itself (`MENU_RUN_STAGE`). Four things stood in
the way:

| Symptom | Cause | Fix |
|---|---|---|
| folder select frozen (black, no graphics task; the VI kept running) | `fileGetHighestStageDifficultyCompletedForFolder` (`file2.c`) counts levels down, `stageid >= SP_LEVEL_DAM` (0). GCC makes an enum with no negative member unsigned, so the test always held and the loop never ended | every named game enum without a negative member gets `<NAME>_DC_SIGNED = -1`: signed `int`, as IDO's (`signed_enums_all` in `fixups.py`). Enums with constants past `INT_MAX` (flags) are left alone: a -1 would make them 64-bit |
| no folder could be picked | the hit test hands `projectRectCornersTo2D` `&xmin` and `&ymin` as `coord2d` pairs: xmax and ymax were the next words of IDO's stack frame, not GCC's | real pairs (`folder_hit_box`) |
| (undefined, worked by luck) | `constructor_menu07_missionsel`, `constructor_menu0D_missioncomplete` and gunfire.c's `set_rgba_redirect_generate_microcode` end without `return`: on the N64 the last call's display list was still in v0 | `return` added (`menu_constructor_returns`, `ammo_redirect_return`) |
| the folder tabs' text missing (START, NEXT, PREVIOUS) | rotated text is `G_TEXRECTFLIP` (0xE5), which the renderer dropped | drawn as `G_TEXRECT` with the texture transposed (`sRectFlip` in `dc_gfx.c`) |

The demos stay in sync with the signed enums (Dam 1 and Facility 3 checked).

**Driving the menus unattended:** `DC_CFLAGS=-DDC_AUTOPAD=n` (`cont.c`) presses through the
front end on pad 1 until menu `n` (`MENU_*`): Start on the title and the briefing, A on the
folder, mode, mission (Dam) and difficulty (Agent) screens. 7 stops at mission select, 11 runs
the mission. Every menu change is logged (`menu: n`).

Two more, once the menus led into a mission:

| Symptom | Cause | Fix |
|---|---|---|
| the briefing's objectives: only "a.", no text, objectives missing | the briefing file (`Ubrief*Z`, all `u16`: the pages' text ids, then each objective's text id and first difficulty) is used as loaded, in the N64's byte order | its halfwords made native after loading (`briefing_native`, `dc_swap_halves`) |
| Dam started from the menus: Flycast's dynarec stopped about 3 s in (`Verify Failed: bm_GetCode(block->addr) == ngen_FailedToFindBlock`); its interpreter rebooted the console instead | `playerTick` (`bondview2.c`) multiplies Bond's body matrix into `f32 mtx[15]` when his body is on screen (the mission's intro; the demos skip it): the 16th float, m[3][3] = 1.0f, overwrote playerTick's return address, and the game jumped to 0x3F800000. Found from `DC_THREAD_REPORT` (the game thread at `pc 3fb3be06 pr 3f800000`), then `DC_SSP=1` (`stack smashed` in playerTick) | `mtx[16]` (`player_tick_matrix`). No other array under 16 words in the decomp is used as a matrix |

With them, a mission started from the menus plays its intro (the cameras, "Nine years ago") and
goes into first person, about 20 fps in Flycast. `DC_AUTOPAD` also skips the intro (Start on
the logos and the gun barrel).

### The pad's buttons

A, B and Start never reached the game from a real pad (the menus had been driven with
`DC_AUTOPAD`, which sets N64 bits directly): `cont.c` tested `cont_state_t.buttons` with
`CONT_A`, `CONT_B` and `CONT_START`, which KOS defines as the maple bits (0x04, 0x02, 0x08) but
the N64's `os.h`, included after it, redefines as its own (0x8000, 0x4000, 0x1000); `-w` hid the
redefinition. The D-pad, X and Y worked (no N64 names for them). The maple bits are now spelled
out (`MAPLE_*`). `DC_CFLAGS=-DDC_PADLOG=1` logs every change of pad 1: the maple buttons, the
triggers and the N64 buttons they became (`pad: maple 00000004 lt 0 rt 0 -> n64 8000`).
