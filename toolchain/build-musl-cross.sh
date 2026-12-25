#!/bin/sh
# build-musl-cross.sh -- build Makar's hosted cross toolchain (Docker-first).
#
# Produces i686-makar-{gcc,ld,as,ar,...} and a musl sysroot under
# toolchain/install/.  Takes 10-60 min; musl-cross-make downloads and builds
# binutils, gcc, gmp, mpfr, mpc and musl.  See toolchain/README.md.
#
# Strategy, as in run.sh:
#   1. /.dockerenv present (already in a container) -> build directly
#   2. Docker CLI available                         -> build image + run inside
#   3. otherwise                                    -> host tools
set -e

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
IMAGE="${MAKAR_TOOLCHAIN_IMAGE:-makar-toolchain:local}"
DOCKER_BIN="${DOCKER_BIN:-docker}"
TARGET=i686-makar-linux-musl

# Pinned, so that everyone gets the same compiler.
MCM_URL="https://github.com/richfelker/musl-cross-make"
MCM_REV=33ed1915d66485ac9a5efd5995410bca6cd8ff26
BINUTILS_VER=2.44
GCC_VER=14.2.0
MUSL_VER=1.2.6

# $1 is the toolchain dir: the host path, or /work inside the container.
do_build() {
    WORK="$1"
    SRC="$WORK/musl-cross-make"
    OUT="$WORK/install"
    # One of GCC's files takes 1.4 GB to compile, so memory limits the job count.
    if [ -z "$JOBS" ]; then
        JOBS=$(nproc 2>/dev/null || echo 4)
        MEM_JOBS=$(awk '/^MemTotal/ { print int($2 / 1500000) }' /proc/meminfo 2>/dev/null || echo 4)
        [ "$MEM_JOBS" -ge 1 ] || MEM_JOBS=1
        [ "$JOBS" -le "$MEM_JOBS" ] || JOBS=$MEM_JOBS
    fi

    for t in gcc g++ make wget git; do
        command -v "$t" >/dev/null 2>&1 || { echo "ERROR: missing build tool '$t'"; exit 1; }
    done

    if [ ! -d "$SRC/.git" ]; then
        echo "==> Cloning musl-cross-make ..."
        git clone "$MCM_URL" "$SRC"
    fi
    git -C "$SRC" checkout -q "$MCM_REV"

    # musl-cross-make applies patches/<package>/* after unpacking.
    mkdir -p "$SRC/patches/gcc-$GCC_VER"
    cp "$WORK/patches/gcc-$GCC_VER/"* "$SRC/patches/gcc-$GCC_VER/"

    cat > "$SRC/config.mak" <<EOF
TARGET = $TARGET
OUTPUT = $OUT
BINUTILS_VER = $BINUTILS_VER
GCC_VER = $GCC_VER
MUSL_VER = $MUSL_VER
COMMON_CONFIG += --disable-nls CFLAGS="-O2 -g0" CXXFLAGS="-O2 -g0"
# C only, and none of the parts that need threads or host plugins.
GCC_CONFIG += --enable-languages=c --disable-libquadmath --disable-decimal-float
GCC_CONFIG += --disable-lto --disable-libcc1 --disable-libgomp --disable-plugin
EOF

    echo "==> Building $TARGET (gcc $GCC_VER, binutils $BINUTILS_VER, musl $MUSL_VER) with -j$JOBS ..."
    ( cd "$SRC" && make -j"$JOBS" && make install )
    finish "$OUT"
}

# Short names, and Makar's own system call numbers and structures.
finish() {
    for t in "$1/bin/$TARGET"-*; do
        n=${t##*/}
        ln -sf "$n" "$1/bin/i686-makar-${n#"$TARGET-"}"
    done
    if [ -d "$DIR/../src/kernel/include" ]; then
        mkdir -p "$1/$TARGET/include/makar"
        cp "$DIR/../src/kernel/include/"makar_*.h "$1/$TARGET/include/makar/"
    fi
    echo "==> Installed: $("$1/bin/i686-makar-gcc" --version | head -1)"
}

if [ -f /.dockerenv ]; then
    do_build "$DIR"
    exit 0
fi

if command -v "$DOCKER_BIN" >/dev/null 2>&1; then
    echo "==> Building toolchain image ($IMAGE) ..."
    "$DOCKER_BIN" build -t "$IMAGE" "$DIR"
    "$DOCKER_BIN" run --rm -e JOBS -v "$DIR/..:/repo" -w /repo/toolchain "$IMAGE" \
        sh /repo/toolchain/build-musl-cross.sh
    exit $?
fi

echo "==> Docker not found; building with host tools."
do_build "$DIR"
