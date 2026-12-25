---
title: auth
parent: Kernel subsystems
grand_parent: Reference
---

# auth - login and `/etc/shadow`

**Header:** `kernel/include/kernel/auth.h`
**Source:** `arch/i386/auth/{shadow,login,microhash_ng}.c`, `vendor/microhash-ng/`

## Entry format

```text
username:$mhng$<16-hex-salt>$<16-hex-hash>:::::::
```

The hash is microhash-ng over the 16 salt characters followed by the password
(at most 256 bytes of it). `shadow_format_entry()` is the only code that builds
an entry; the installer uses it too. The live CD's `root`/`root` and
`user`/`user` entries are precomputed in `iso.sh`.

## Upgrading from `$mh$` entries

Earlier builds used the original microhash, tagged `$mh$`. It ignores bytes
16-31 of every 32-byte block, which is where the password sat, so every password
of 11 characters or fewer had the same hash. Those entries are now rejected: the
account is treated as missing. On an installed system, boot the rescue entry and
run `passwd <user>` for each account to write a `$mhng$` entry.

## Limits

microhash-ng is fast, 64-bit and **not cryptographic**; upstream advises against
using it for passwords. It makes login check the password properly, but anyone
who can read `/etc/shadow` can brute-force it cheaply. If the file cannot be
read at all, `shadow_verify` accepts `root` with an empty password (first-boot
mode).

Covered by the `auth` ktest suite.
