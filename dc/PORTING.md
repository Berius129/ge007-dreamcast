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

### Status

`dc/trial_compile.sh`: **162/162** C files in `src`, `src/game` and `src/inflate` compile
(warnings hidden with `-w` for now).

Undefined symbols left when linking them (~1000):
- ~575 **assets**: models (`C…Z`, `P…Z`, `G…Z`), animations (`ANIM_DATA_*`), text banks
  (`L…E/J`), obseg;
- ~120 **libultra** (`os*`, `gu*`, `al*`): to be replaced by a KOS shim;
- ~25 **linker segment symbols**;
- the rest: the game's assembly (`math_sincos.s`, `random.s`, `getra.s`…), RSP microcode,
  data.

Next:
- the assets as C/objects;
- the libultra shim;
- C versions of the game's assembly;
- a first link with KOS.
