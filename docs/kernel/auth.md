---
title: auth
parent: Kernel subsystems
grand_parent: Reference
---

# auth - login, users and `/etc/shadow`

**Headers:** `kernel/include/kernel/{auth,cred}.h`
**Source:** `arch/i386/auth/{shadow,login,microhash_ng}.c`, `arch/i386/proc/cred.c`,
`vendor/microhash-ng/`

## Users

Every name in `/etc/shadow` is a user. `root` has uid 0 and home `/root`; the
others get uid 1000, 1001, … in the order of the file, home `/home/<name>` and a
group of their own. `/etc/passwd` and `/etc/group` always show `/proc/passwd` and
`/proc/group`, which are made from this. Changing a password keeps the line where
it is; reordering or removing lines by hand changes uids.

Logging in on the machine itself, in a text console or the GUI, still gives a root
session, whatever the user. Only programs that call `setuid` run with less. The SSH
server does (`docs/networking.md`): it checks the password with
`toolchain/dropbear/crypt.c`, which must agree with `shadow_verify()`.

## What a user other than root may do

Files have no owners on disk, so `cred.c` decides by path:

| Path | Read | Write |
|---|---|---|
| own `/home/<name>`, `/tmp` | yes | yes |
| `/dev/null`, `zero`, `random`, `urandom`, `tty`, `ptmx`, own `pts/N` | yes | yes |
| other devices, `/root`, other homes, `/mnt/*`, `/log`, `/etc/shadow` | no | no |
| everything else | yes | no |

- Makar's own system calls (1000 and up) are refused, except a short list in
  `cred_check_syscall()`. A new call is refused until it is added there.
- The calls that draw on the screen or read keys work only on a pty or a pipe.
- Signals reach only the user's own tasks. Ports below 1024 can't be bound.

Not covered: files in `/tmp` belong to everyone, and nothing limits how much
memory, disk space or how many tasks a user takes.

Tested by `linuxtest` ("limits of an ordinary user").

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
