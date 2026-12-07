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

# KallistiOS at a fixed commit, so every build (and the Docker builder) uses the same one
KOS_COMMIT="${KOS_COMMIT:-9cb0ce9eb1da814d55d7a069c77188daee61be72}"
if [ ! -d "$KOS" ]; then
    git init -q "$KOS"
    git -C "$KOS" fetch -q --depth 1 https://github.com/KallistiOS/KallistiOS.git "$KOS_COMMIT"
    git -C "$KOS" checkout -q FETCH_HEAD
fi

# Without texinfo installed, newlib's manuals (libgloss/doc) stop the build: a makeinfo that
# writes empty .info files stands in for it (only the compiler and libraries matter here)
if ! command -v makeinfo >/dev/null 2>&1; then
    mkdir -p "$DC/hostbin"
    cat > "$DC/hostbin/makeinfo" <<'EOF'
#!/bin/sh
# Stub: empty manuals (see toolchain/build-dc.sh)
case "$1" in --version) echo "makeinfo (GNU texinfo) 7.1"; exit 0 ;; esac
while [ $# -gt 0 ]; do
    case "$1" in -o) shift; : > "$1" ;; esac
    shift
done
exit 0
EOF
    chmod +x "$DC/hostbin/makeinfo"
    export PATH="$DC/hostbin:$PATH"
fi

# 1. The compiler, into toolchain/dc/sh-elf (not /opt)
# (skipped once built: its last stage installs libstdc++)
if [ ! -f "$DC/sh-elf/sh-elf/lib/libstdc++.a" ]; then
    cd "$KOS/utils/kos-chain"
    sed -e "s|^toolchain_path=.*|toolchain_path=$DC/sh-elf|" \
        -e "s|^makejobs=.*|makejobs=$JOBS|" \
        -e "s|^#force_downloader=.*|force_downloader=curl|" \
        Makefile.dreamcast.cfg > Makefile.cfg
    make
fi

# 2. KallistiOS, built with it
sed -e "s|^export KOS_BASE=.*|export KOS_BASE=\"$KOS\"|" \
    -e "s|^export KOS_CC_BASE=.*|export KOS_CC_BASE=\"$DC/sh-elf\"|" \
    -e "s|^export DC_TOOLS_BASE=.*|export DC_TOOLS_BASE=\"$DC/bin\"|" \
    "$KOS/doc/environ.sh.sample" > "$HERE/environ.sh"
# KOS's environment scripts read variables they may leave unset (KOS_SUBARCH)
set +u
# shellcheck disable=SC1091
source "$HERE/environ.sh"
set -u
cd "$KOS"
# Host tools: kmgenc, dcbumpgen and makeip need libjpeg/libpng, so without them they are left
# out (makeip makes the disc's IP.BIN: only needed for CDI images, not to run an .elf)
make -C utils -k -j"$JOBS" || echo "AVISO: algunas utilidades no se compilaron (faltan libjpeg/libpng)"
# The Dreamcast libraries: these must build
make -C kernel -j"$JOBS"
make -C addons -j"$JOBS"

echo
echo "Listo. Antes de compilar: source toolchain/environ.sh"
