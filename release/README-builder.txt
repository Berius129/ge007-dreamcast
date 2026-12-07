GE007 Dreamcast: disc builder
=============================

Builds the Dreamcast disc image of the port from your own GoldenEye 007 (USA) ROM
(.z64, .v64 or .n64). No game data comes with this package: everything is made from your ROM,
on your computer.

1. Install Docker Desktop and start it: https://www.docker.com/products/docker-desktop/
   (on Linux, Docker Engine is enough).
2. Drop your ROM on:
     macOS    Build GE007 Disc.app
              (the first time, right-click the app > Open, because it isn't signed)
     Windows  build-disc.bat
     Linux    build-disc.sh   (or run: ./build-disc.sh /path/to/goldeneye.z64)
3. Wait. The first time, Docker downloads the builder (about 400 MB); building takes a few
   minutes. The disc appears in a "GE007-Dreamcast" folder next to your ROM.
4. Open GE007-Dreamcast/disc.gdi in Flycast: https://github.com/flyinghead/flycast

Work in progress: the intro and the attract demos run; the game isn't playable yet.
The disc image contains your ROM: don't share it.

Source code: https://github.com/Berius129/ge007-dreamcast
