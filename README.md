# ge007-dreamcast

Experimental port of GoldenEye 007 to the Sega Dreamcast, built on the
[n64decomp/007](https://github.com/n64decomp/007) decompilation (included as the `ge007`
submodule) and [KallistiOS](https://github.com/KallistiOS/KallistiOS). As with
[mk64-saturn](https://github.com/Berius129/mk64-saturn), the game's own code is compiled for
the target CPU (here the SH-4), and its N64 display lists are translated for the target GPU
(here the PowerVR2).

**No Nintendo or Rare copyrighted material is included.** You need your own GoldenEye 007
(USA) ROM to extract the assets.

## Status

Phase 2: the game runs on the Dreamcast (Flycast): it boots from a GD-ROM image with the
user's ROM, runs its threads, loads data from the ROM, and plays its title sequence and gun
barrel intro, sending a graphics task every frame (60 a second). Nothing is drawn yet: that
is phase 3. See [dc/PORTING.md](dc/PORTING.md).

- [x] Phase 0 – environment (decomp submodule, asset extraction, SH-4 toolchain + KallistiOS)
- [x] Phase 1 – the decomp's C code compiling for the SH-4 (libultra shim, stubs)
- [x] Phase 2 – game logic running on the Dreamcast (boot, a level loaded, debug text)
- [ ] Phase 3 – F3DEX display lists on the PowerVR2 (textures, fog, translucency)
- [ ] Phase 4 – Dam playable (controls, camera, weapons, HUD)
- [ ] Phase 5 – audio (AICA), menus, the other levels, saves to the VMU, performance

## Why the Dreamcast suits it

| | Nintendo 64 | Dreamcast |
|---|---|---|
| CPU | VR4300, 93.75 MHz | SH-4, 200 MHz, single-precision FPU and 4x4 matrix ops |
| GPU | RCP (F3DEX microcode + RDP) | PowerVR2: hardware 3D, bilinear filtering, fog, translucency sorted per pixel |
| RAM | 4 MB (8 MB with the Expansion Pak) | 16 MB main + 8 MB video + 2 MB audio |
| Game | 4 MB is enough (no Expansion Pak) | everything fits in RAM, levels streamed from the GD-ROM or CD |

The decomp only builds byte-matching with IDO (`-DBYTEMATCH`), so phase 1 will mean making
it build with GCC: endianness (the N64 data is big-endian, the Dreamcast's SH-4 runs
little-endian), segmented addresses, Rare's `inflate` decompressor and the obseg (level
object) format.

## Setup

Requires macOS or Linux with Xcode command line tools / a host GCC, `git`, `curl`, `python3`.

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
dc/make_disc.sh                                   # -> build/dc/disc/disc.gdi (Flycast)
```

Testing: [Flycast](https://github.com/flyinghead/flycast) in an emulator; on hardware, a
GDEMU (or similar optical drive emulator) with a CDI/GDI image.
