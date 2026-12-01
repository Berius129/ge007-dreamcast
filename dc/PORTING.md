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
- `math_sincos.s` is libultra's `sinf`/`cosf`: the C library's.

### Status

`dc/trial_compile.sh`: **171/171** C files (`src`, `src/game`, `src/inflate`, assets in C)
compile (warnings hidden with `-w` for now).

Undefined symbols left when linking them, with the ROM symbols and the RNG: ~200
- ~120 **libultra** (`os*`, `gu*`, `al*`): the KOS shim, next;
- ~40 **segment symbols** (`__*SegmentRomStart/End`): the port's link;
- ~20 **libgcc/libc** (`__divdi3`, `memcpy`, `sinf`…): resolved by linking newlib/libgcc;
- 14 **demo recordings** (`ramrom_*`): ROM symbols too;
- the rest: RSP microcode symbols, TLB, `getra`, `jump_decompressfile` (N64 boot), stubs.
