#!/usr/bin/env bash
# Builds the Dreamcast toolchain (sh-elf GCC + newlib) and KallistiOS inside this repo:
#   toolchain/kos        KallistiOS (cloned here if missing)
#   toolchain/dc/sh-elf  the SH-4 cross compiler
#   toolchain/environ.sh source it before building the port
# No Homebrew needed: kos-chain downloads with curl and GCC fetches gmp/mpfr/mpc itself.
# Takes from several minutes to an hour; the log goes to toolchain/build.log.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
KOS="$HERE/kos"
DC="$HERE/dc"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"

if [ ! -d "$KOS" ]; then
    git clone --depth 1 https://github.com/KallistiOS/KallistiOS.git "$KOS"
fi

# 1. The compiler, into toolchain/dc/sh-elf (not /opt)
cd "$KOS/utils/kos-chain"
sed -e "s|^toolchain_path=.*|toolchain_path=$DC/sh-elf|" \
    -e "s|^makejobs=.*|makejobs=-j$JOBS|" \
    -e "s|^#force_downloader=.*|force_downloader=curl|" \
    Makefile.dreamcast.cfg > Makefile.cfg
make

# 2. KallistiOS, built with it
sed -e "s|^export KOS_BASE=.*|export KOS_BASE=\"$KOS\"|" \
    -e "s|^export KOS_CC_BASE=.*|export KOS_CC_BASE=\"$DC/sh-elf\"|" \
    -e "s|^export DC_TOOLS_BASE=.*|export DC_TOOLS_BASE=\"$DC/bin\"|" \
    "$KOS/doc/environ.sh.sample" > "$HERE/environ.sh"
# shellcheck disable=SC1091
source "$HERE/environ.sh"
cd "$KOS"
make -j"$JOBS"

echo
echo "Listo. Antes de compilar: source toolchain/environ.sh"
