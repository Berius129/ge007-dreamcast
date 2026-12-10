# ge007-dreamcast

**Work in progress.** This is an experimental, native port of GoldenEye 007 to the Sega
Dreamcast, built on the [n64decomp/007](https://github.com/n64decomp/007) decompilation
(included as the `ge007` submodule) and [KallistiOS](https://github.com/KallistiOS/KallistiOS).

This is not N64 emulation. The game's own C code is compiled for the Dreamcast's SH-4. Its
N64 display lists are translated for the PowerVR2, and its audio library runs with the N64
audio microcode rewritten in C, playing through the AICA. The same approach is used in
[mk64-saturn](https://github.com/Berius129/mk64-saturn).

**No Nintendo or Rare copyrighted material is included.** You need your own GoldenEye 007
(USA) ROM. The game reads its data from it, so the disc image you build contains your ROM:
**don't share the built image.**

## Status

The game boots and plays its intro, title sequence and attract-mode demos, with graphics and
sound, in [Flycast](https://github.com/flyinghead/flycast). **It isn't playable yet, and it
hasn't been tested on real Dreamcast hardware yet.**

| | State |
|---|---|
| Boot, intro, gun barrel, title and cast sequence | works |
| Attract-mode demos (14 recorded missions: Dam, Facility, Runway, Bunker, Silo, Frigate, Train) | all replay as on the N64: the same random numbers and the same outcomes. 13 play to their end, and Dam 2 fades out at the same point the N64's does |
| Graphics | levels, characters, sky, fog, translucency, decals, the first-person gun and the HUD |
| Frame rate (Flycast) | gameplay and menus 58–60 fps; the heaviest scenes, such as Dam's opening flyover, 20–40 fps |
| Sound | music and effects: the game's audio library and sequences, the audio microcode in C, AICA output |
| Menus | title, folder select, mode select, mission select, difficulty and briefing work; a mission started from them stops Flycast a few seconds in (under investigation) |
| Controls | Dreamcast pads read through maple with a provisional mapping; **not playable yet** |
| Saves | kept in RAM for now (no VMU yet) |
| Real hardware | **not tested yet** |

- [x] Phase 0 – environment (decomp submodule, asset extraction, SH-4 toolchain + KallistiOS)
- [x] Phase 1 – the decomp's C code compiling for the SH-4 with GCC (libultra shim, fixups)
- [x] Phase 2 – game logic running on the Dreamcast (boot, levels loaded, demos in sync)
- [x] Phase 3 – F3DEX display lists on the PowerVR2 (textures, fog, translucency, sky, gun, HUD)
- [x] Audio – the decomp's audio library, the audio microcode in C, AICA output
- [ ] Phase 4 – Dam playable (controls, camera, weapons)
- [ ] Phase 5 – menus, the other levels, saves to the VMU, performance, real hardware

The details, including every bug found and why, are in [dc/PORTING.md](dc/PORTING.md).

## Why the Dreamcast suits it

| | Nintendo 64 | Dreamcast |
|---|---|---|
| CPU | VR4300, 93.75 MHz | SH-4, 200 MHz, single-precision FPU and 4x4 matrix ops |
| GPU | RCP (F3DEX microcode + RDP) | PowerVR2: hardware 3D, bilinear filtering, fog, translucency sorted per pixel |
| RAM | 4 MB (8 MB with the Expansion Pak) | 16 MB main + 8 MB video + 2 MB audio |
| Game | 4 MB is enough (no Expansion Pak) | everything fits in RAM, levels streamed from the GD-ROM or CD |

The decomp only builds byte-matching with IDO (`-DBYTEMATCH`). The port builds it with
GCC, which meant handling endianness (the N64 data is big-endian; the SH-4 runs
little-endian), segmented addresses, Rare's `inflate` decompressor, and the level formats.
The fixes are applied to the decomp's sources at build time by
[dc/tools/fixups.py](dc/tools/fixups.py); the submodule itself is unchanged.

## Quick start: build the disc from your ROM

No toolchain needed. Download `GE007-Dreamcast-Builder-<version>.zip` from
[Releases](https://github.com/Berius129/ge007-dreamcast/releases), install and start
[Docker Desktop](https://www.docker.com/products/docker-desktop/), then drop your GoldenEye 007
(USA) ROM (`.z64`, `.v64` or `.n64`) on:

| System | Drop the ROM on |
|---|---|
| macOS | `Build GE007 Disc.app` (the first time: right-click > Open, it isn't signed) |
| Windows | `build-disc.bat` |
| Linux | `build-disc.sh`, or run `./build-disc.sh /path/to/goldeneye.z64` |

The first run downloads the builder image (about 400 MB, from
`ghcr.io/berius129/ge007-dreamcast-builder`); the build takes a few minutes. The disc appears
in a `GE007-Dreamcast` folder next to the ROM: open `disc.gdi` in Flycast. The image holds the
toolchain and this source only. Your ROM is checked (SHA1) and never leaves your computer; the
disc image contains it, so don't share the disc.

## Setup (build from source)

Requires macOS or Linux with Xcode command line tools or a host GCC, plus `git`, `curl` and
`python3`.

```sh
git clone --recurse-submodules git@github.com:Berius129/ge007-dreamcast.git
cd ge007-dreamcast

# 1. Assets: copy your ROM (SHA1 abe01e4aeb033b6c0836819f549c791b26cfde83)
cp /path/to/goldeneye.z64 ge007/baserom.u.z64
(cd ge007 && bash scripts/extract_baserom.u.sh)   # -> ge007/assets

# 2. Toolchain: sh-elf GCC into toolchain/dc, KallistiOS into toolchain/kos (long)
toolchain/build-dc.sh 2>&1 | tee toolchain/build.log
source toolchain/environ.sh

# 3. IDO's preprocessor (from the decomp's IRIX binaries), then the build
dc/build_ido.sh
dc/build.sh                                       # -> build/dc/ge007.elf
dc/make_disc.sh                                   # -> build/dc/disc/disc.gdi (with your ROM)
```

Build options (`DC_CFLAGS="..." dc/build.sh`):

| Flag | Effect |
|---|---|
| `-DDC_DEMO=n` | the attract mode always plays demo `n` (0–13: Dam 1–2, Facility 1–3, Runway 1–2, Bunker 1–2, Silo 1–2, Frigate 1–2, Train) |
| `-DDC_PROF=1` | sampling profiler; report with `dc/tools/prof_report.py` |
| `-DDC_PERF_DETAIL=1` | a breakdown of the frame time in the log |
| `-DDC_AUDIO_LOG=1` | audio output levels, buffering and the microcode's time per command |
| `-DDC_AUTOPAD=n` | presses through the menus on its own until menu `n` (7: mission select, 11: the mission), for testing unattended |

## Testing

- **Emulator:** [Flycast](https://github.com/flyinghead/flycast). Open
  `build/dc/disc/disc.gdi`. On macOS 27, Flycast 2.7 fails at start when given a disc on its
  command line; a build from its master branch works.
  `dc/tools/shots/run_and_shoot.sh <seconds> <dir> <second>...` runs the disc and takes
  screenshots of Flycast's window.
- **Hardware:** not tested yet. An optical drive emulator (GDEMU or similar) with the GDI
  should be the way. Reports are welcome.

## AI use

This project is developed with AI assistance ([Claude Code](https://claude.com/claude-code)).

## Credits

- [n64decomp/007](https://github.com/n64decomp/007): the decompilation this port is built on
- [KallistiOS](https://github.com/KallistiOS/KallistiOS): the Dreamcast SDK
- [Flycast](https://github.com/flyinghead/flycast): testing; [ares](https://ares-emu.net/):
  the N64 reference for keeping the demos in sync
- [goldeneye-pc-port](https://github.com/jkdansereau/goldeneye-pc-port) (MIT): its fixes for
  undefined behaviour under GCC

GoldenEye 007 © Nintendo / Rare. James Bond © Danjaq / Eon / MGM. This is an unofficial,
non-commercial fan project, not affiliated with or endorsed by any of them.
