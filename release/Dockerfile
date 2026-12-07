# Builder for GE007 Dreamcast: the toolchain and the port's source, no game data.
# The user's ROM is mounted at run time (release/build-disc.sh); nothing from it stays in the image.
#
#   docker build -f release/Dockerfile -t ghcr.io/berius129/ge007-dreamcast-builder:<version> .
FROM debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential git curl ca-certificates python3 bzip2 xz-utils patch gawk \
        texinfo bison flex libelf-dev libpng-dev libjpeg-dev pkg-config cmake file \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/ge007-dreamcast

# 1. The SH-4 toolchain and KallistiOS (the slow part; cached while the scripts don't change)
COPY toolchain/build-dc.sh toolchain/
RUN JOBS=4 toolchain/build-dc.sh > /tmp/toolchain.log 2>&1 || (tail -60 /tmp/toolchain.log; exit 1); \
    rm -rf toolchain/kos/utils/kos-chain/binutils-* toolchain/kos/utils/kos-chain/gcc-* \
           toolchain/kos/utils/kos-chain/newlib-* toolchain/kos/utils/kos-chain/*.tar.* \
           toolchain/kos/.git /tmp/toolchain.log

# 2. The port and the decomp's source, IDO's preprocessor, makeip
COPY . .
RUN dc/build_ido.sh && dc/tools/build_makeip.sh && chmod +x release/*.sh release/*.py

ENTRYPOINT ["/opt/ge007-dreamcast/release/container-build.sh"]
