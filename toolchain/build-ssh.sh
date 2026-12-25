#!/bin/sh
# build-ssh.sh -- compile Dropbear (vendor/dropbear) with i686-makar-gcc and stage
# its programs into isodir/apps under OpenSSH's names.
#
# run.sh calls this before packaging the ISO; without the toolchain it does
# nothing.  Only what changed is compiled again.
set -e

DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IMAGE="${MAKAR_TOOLCHAIN_IMAGE:-makar-toolchain:local}"
DOCKER_BIN="${DOCKER_BIN:-docker}"
BIN="$DIR/toolchain/install/bin"
cd "$DIR"

if [ ! -e "$BIN/i686-makar-gcc" ]; then
    echo "==> i686-makar-gcc not built; skipping ssh (run toolchain/build-musl-cross.sh)"
    exit 0
fi
if ! "$BIN/i686-makar-gcc" --version >/dev/null 2>&1; then
    if [ -n "$MAKAR_IN_TOOLCHAIN" ]; then
        echo "ERROR: i686-makar-gcc does not run in $IMAGE" >&2
        exit 1
    fi
    mkdir -p isodir
    exec "$DOCKER_BIN" run --rm -e MAKAR_IN_TOOLCHAIN=1 -v "$DIR:/makar" -w /makar \
        "$IMAGE" sh toolchain/build-ssh.sh
fi

export PATH="$BIN:$PATH"
BUILD=toolchain/build/dropbear
mkdir -p "$BUILD" isodir/apps
cmp -s toolchain/dropbear/localoptions.h "$BUILD/localoptions.h" ||
    cp toolchain/dropbear/localoptions.h "$BUILD/localoptions.h"
cd "$BUILD"

if [ ! -e Makefile ]; then
    ../../../vendor/dropbear/configure --host=i686-makar-linux-musl CC=i686-makar-gcc \
        CFLAGS="-O2 -pipe" --enable-static --disable-harden --disable-zlib \
        --disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx \
        --disable-pututline --disable-pututxline > configure.log 2>&1 ||
        { tail -20 configure.log; exit 1; }
fi
make PROGRAMS="dbclient dropbear dropbearkey scp" > make.log 2>&1 ||
    { grep -n "error" make.log || tail -20 make.log; exit 1; }

stage() { i686-makar-strip -o "$DIR/isodir/apps/$2" "$1"; }
stage dbclient    ssh.elf
stage scp         scp.elf
echo "==> staged ssh.elf, scp.elf"
