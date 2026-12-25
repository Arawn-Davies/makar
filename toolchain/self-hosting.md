# Full self-hosting: porting musl + a real toolchain to run *on* Makar

What would it take to build hosted C programs **on Makar itself** — eventually
running GCC + musl in-OS, not just cross-compiling for Makar from a dev box?

Honest answer up front: **a lot, in three very different tiers.** Tier 1 is
bounded and worth doing. Tier 3 (GCC on Makar) is a different universe and
needs the kernel to grow up substantially. The pragmatic self-host story stays
**TCC** (already working) for a long time.

---

## Two goals people conflate

1. **Run cross-built musl programs on Makar.** Done; see [`README.md`](README.md).
2. **Run the *toolchain* on Makar** — compile + link hosted programs in-OS
   against a real libc. This page is about #2. It's the "awful lot."

---

## Where we are today

- **TCC** compiles C to ELF in-OS and rebuilds our apps *and the kernel*. That
  is the working self-host path.
- **`i686-makar-gcc`** on a development machine builds programs against
  **musl**, static or dynamic, and they run on Makar.
- In-OS, TCC still links against our own small `libc.a`, not musl.
- Kernel: the Linux i386 calls musl needs for single-threaded programs
  (`docs/syscalls.md`), copy-on-write `fork`, TLS, file-backed `mmap`, a dynamic
  loader, anonymous memory filled in on first use. **No** threads or swap, and
  program files are read in whole.

---

## Tier 1: musl as the system libc

The kernel side is done, and cross-built programs use it. What is left is using
musl from *inside* Makar: ship its headers and `libc.a` next to ours, and teach
TCC to link against them. TCC's own support for musl's headers and i386 inline
assembly is untested here.

---

## Tier 2 — binutils (`as`, `ld`) on Makar

GCC's driver shells out to a real assembler and linker. To run GCC in-OS you
also need **GNU as + ld** running in-OS (or accept TCC's integrated codegen,
which means you're not running GCC). Porting binutils:

- Needs Tier-1 musl (they're hosted C programs) + lots of file I/O + meaningful
  RAM (ld linking can use 100s of MB).
- They `fork`/`exec` little themselves, so the process model is OK — it's the
  **memory and libc surface** that bites.
- Bounded but large; gated entirely on Tier 1.

---

## Tier 3 — GCC on Makar (the "awful lot")

This is where the kernel has to grow up. GCC compiling one non-trivial file:

- **Memory**: `cc1` routinely uses **100 MiB – 1 GiB**. Makar identity-maps
  256 MiB and a ring-3 process is capped well below that. This needs: a much
  larger user address space, **demand paging** (don't map eagerly), likely
  **swap**, and realistically **x86-64** (4 GiB+ address space) — a 32-bit
  `cc1` constantly fights the 3 GiB user limit on big translation units.
- **GCC's build deps**: `gmp`, `mpfr`, `mpc` (bignum + arbitrary-precision
  float). GMP/MPC are integer; **MPFR** is software arbitrary-precision float
  (doesn't strictly need the x87) but is large. All three are hosted C libs →
  gated on Tier 1.
- **Process model**: the GCC *driver* forks `cc1`/`as`/`ld`. We have
  `fork`+`exec`+`wait4`, but running 3–4 large processes concurrently in tens of
  MiB is not viable — see memory above.
- **Floating point + `<math.h>`**: libgcc and parts of the build want real FP.
  x87 is now armed + saved; a libc `<math.h>` still needs writing/porting.
- **Filesystem**: GCC writes lots of temp files (`/tmp`), reads a big sysroot.
  Our tmpfs is 16 files × 512 KiB — far too small; needs a real writable rootfs
  with space.
- **Build time**: compiling GCC itself is hours on fast hardware; under TCG with
  a 32-bit hobby kernel it's impractical without a lot of the above first.

**Verdict:** GCC-on-Makar is a long-horizon aspiration, not a port you "just
do." It effectively requires: Tier 1 + Tier 2 + demand paging + much more RAM +
probably an **x86-64 kernel** + a real writable FS + a `<math.h>`. Each of those
is itself a project. This is the "awful lot" — correctly intuited.

---

## Recommended path (most value per unit pain)

1. **Port programs with the cross compiler**, and add the calls they turn out
   to need.
2. **Tier 1: let TCC link against musl in-OS.**
3. **Keep TCC as the in-OS compiler.** It already self-hosts the kernel; pair it
   with musl and you can build serious C in-OS without GCC.
4. **Tier 2 (binutils) only if a specific need demands GNU `as`/`ld`.**
5. **Tier 3 (GCC) / x86-64** — track as long-term direction. The honest move
   toward "GCC on Makar" is **start an `arch/x86_64/` kernel + demand paging**
   first; the userspace (VFS, shell, libc) ports with minimal changes.

Bottom line: **TCC + a ported musl is the realistic "fully self-hosting hosted
toolchain" for Makar.** Running GCC itself is a 64-bit, demand-paged,
much-bigger-RAM future — worth naming, not worth starting before Tier 1.
