# Makar toolchain

`i686-makar-gcc` is a cross compiler for Makar programs: GCC 14.2.0, binutils
2.44 and the musl 1.2.6 C library. It runs on a Linux x86-64 host and produces
i386 programs that use Makar's Linux-compatible system calls.

It is separate from the kernel build. The kernel uses `i686-elf-gcc`, and the
programs in `src/userspace/` use the small in-tree `libc.a`; neither needs
anything from this directory. Inside Makar the compiler is TCC
([`docs/tcc.md`](../docs/tcc.md)).

## Build it

```sh
./toolchain/build-musl-cross.sh
```

This takes 10 to 60 minutes or more, depending on memory: it runs one job per
1.5 GB unless you set `JOBS`. It builds a small Docker image and runs
[musl-cross-make](https://github.com/richfelker/musl-cross-make) inside it, or
uses the host's `gcc`, `make`, `wget` and `git` when there is no Docker. All
versions are pinned in the script. The result is in `toolchain/install/`, which
git ignores:

| Path | What |
|---|---|
| `install/bin/i686-makar-{gcc,ld,as,ar,...}` | the tools (links to `i686-makar-linux-musl-*`) |
| `install/i686-makar-linux-musl/` | musl's headers and libraries |
| `install/i686-makar-linux-musl/include/makar/` | Makar's own call numbers and structures (`makar_*.h`) |

## Use it

```sh
toolchain/cc.sh -O2 -static hello.c -o hello.elf        # one self-contained file
toolchain/cc.sh -O2 -fPIE -pie hello.c -o hello.elf     # uses /lib/libc.so
```

`cc.sh` runs the compiler directly on Linux and through Docker elsewhere. On
Linux you can also put `toolchain/install/bin` on `PATH` and call
`i686-makar-gcc` yourself. To port a package, use
`./configure --host=i686-makar-linux-musl CC=i686-makar-gcc`.

Copy the program to `/apps` (`isodir/apps` before the ISO is packaged) and run
it by name.

## What makes it a Makar compiler

The target name is `i686-makar-linux-musl`. The `linux-musl` part is there on
purpose: Makar follows the Linux i386 system call ABI, so packages' `configure`
scripts and GCC's own configuration already know how to build for it.
`patches/gcc-14.2.0/9000-makar.diff` changes two things:

- it defines `__makar__`, for code that needs to tell Makar from Linux;
- it links fixed-address programs at `0x40000000`. Linux's `0x08048000` is
  inside the kernel's low memory window, and `elf_exec` refuses it.

C only: there is no C++, LTO or OpenMP.

## Tests

`build-musl-demos.sh` compiles `test/hello.c` and `test/posix.c`, each static and
dynamic, and stages them with `libc.so`. `./run.sh` calls it when packaging an
ISO; without the toolchain it does nothing. `shell-smoke.sh` runs the four
programs as `musl-static`, `musl-dynamic`, `musl-posix` and
`musl-posix-dynamic`, and reports SKIP if they are not on the ISO. CI does not
build the toolchain, so there they are skipped.

`posix.c` covers files, directories, signals, processes, `posix_spawn`, `popen`,
`poll`, time, random numbers and floating point. Add a check there when a
port turns up a missing call. [`docs/posix.md`](../docs/posix.md) lists known gaps;
the largest is threads.

`build-ssh.sh` builds Dropbear, which is a good example of porting a package:
an out-of-tree `configure` and `make`.

## Compiling on Makar with GCC

See [`self-hosting.md`](self-hosting.md).
