#!/bin/sh
# build-musl-demos.sh -- compile the musl test programs with i686-makar-gcc and
# stage them, with musl's libc.so, into isodir/ so the ISO ships them.
#
# Separate from the kernel build, which uses i686-elf-gcc and the in-tree libc.a.
# run.sh calls this before packaging the ISO; without the toolchain it does
# nothing, and the musl tests in shell-smoke.sh are skipped.
set -e

DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$DIR"

if [ ! -e toolchain/install/bin/i686-makar-gcc ]; then
    echo "==> i686-makar-gcc not built; skipping the musl programs (run toolchain/build-musl-cross.sh)"
    exit 0
fi

CC="toolchain/cc.sh -O2 -Wall"
SYSLIB=toolchain/install/i686-makar-linux-musl/lib
mkdir -p isodir/apps isodir/lib

# No hyphens in the names, like the in-tree apps.
for t in hello posix; do
    $CC -static "toolchain/test/$t.c" -o "isodir/apps/musl$t.elf"
    $CC -pie -fPIE "toolchain/test/$t.c" -o "isodir/apps/musl${t}dyn.elf"
done

# PT_INTERP names /lib/ld-musl-i386.so.1, which is libc.so itself.  Two copies
# rather than a link, because the VFS has no symlinks.
cp "$SYSLIB/libc.so" isodir/lib/libc.so
cp "$SYSLIB/libc.so" isodir/lib/ld-musl-i386.so.1
echo "==> staged musl{hello,posix}{,dyn}.elf and libc.so"
