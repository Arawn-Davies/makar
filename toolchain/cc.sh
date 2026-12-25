#!/bin/sh
# cc.sh -- run i686-makar-gcc, inside the toolchain container if need be.  The
# compiler is a Linux x86-64 program, so macOS and Windows can't run it directly.
#
# Usage:
#   toolchain/cc.sh -O2 -static hello.c -o hello.elf
# The current directory is mounted at /src, so use relative paths.
set -e

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
IMAGE="${MAKAR_TOOLCHAIN_IMAGE:-makar-toolchain:local}"
DOCKER_BIN="${DOCKER_BIN:-docker}"
GCC=install/bin/i686-makar-gcc

if [ ! -e "$DIR/$GCC" ]; then
    echo "ERROR: toolchain not built -- run ./toolchain/build-musl-cross.sh first." >&2
    exit 1
fi

if "$DIR/$GCC" --version >/dev/null 2>&1; then
    exec "$DIR/$GCC" "$@"
fi

exec "$DOCKER_BIN" run --rm \
    -v "$DIR:/work" -v "$PWD:/src" -w /src \
    "$IMAGE" "/work/$GCC" "$@"
