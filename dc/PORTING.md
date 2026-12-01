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

### libultra on KallistiOS (dc/src/ultra)

| File | What |
|---|---|
| `thread.c` | N64 threads → KOS threads (priorities mapped, inverted scale); message queues keep the N64 fields (the game reads them), one mutex + condition variable; events (`osSetEventMesg`); `osSetIntMask(OS_IM_NONE)` disables interrupts (as on the N64, it stops preemption); `osGetCount`/`osGetTime` at the N64's 46.875 MHz; timers as threads |
| `pi.c` | the cartridge: the user's ROM on the disc (`/cd/GE007.Z64`, or `/pc/` through dcload), read at the offsets the game asks for; `osPiStartDma` is done at once and posts its message |
| `vi.c` | the retrace message from the Dreamcast's vblank (interrupt → semaphore → thread, sending blocks); frame buffers only recorded |
| `cont.c` | pads through maple (provisional mapping in the file); EEPROM 4 Kbit in RAM (VMU later); no Controller Pak |
| `gu.c` | the matrix helpers from the standard formulas; `Mtx` written as native words (16.16, integer halves then fractions). `guAlignF` **to check** |
| `audio.c` | the audio library silent (no voices, no events), with a real heap and link lists; AI with no output |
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
- `guAlignF`;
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
  ADPCM loops and books, raw loops.

### Status

The boot works:
- KOS starts and the ROM is found and read from the GD-ROM (header `80371240`);
- the game's 6 threads start: main 3, idle 1, rmon 0, scheduler 2, audio 5, controllers 4;
- the 60 Hz retrace arrives;
- the scheduler sends RSP tasks, so far only audio tasks (type 2), no graphics yet.

After about 20 s (1200 retraces) Flycast stops on "SH4 exception when blocked": an
exception while the CPU blocks them (`SR.BL`), i.e. inside an interrupt handler or a
context switch. Next: find where:
- try without the audio thread;
- check the thread stacks (64 KB);
- see where the main thread is (no graphics task yet).
