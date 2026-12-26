# Dropbear in Makar

Dropbear 2026.95, https://github.com/mkj/dropbear, tag `DROPBEAR_2026.95`
(c83774d6d8271172def0d430af521b4605133e0d). The tests, fuzzers, packaging and
documentation Makar does not need were left out.

Built by `toolchain/build-ssh.sh` with the settings in
`toolchain/dropbear/localoptions.h`.

## Changes

- `src/common-session.c`: the client could wait for hours after the last channel
  closed, when whatever read its output was slower than the server. It happens on
  Linux too:
  `dbclient host 'head -c 75000 /dev/zero' | (sleep 2; md5sum)`.
- `src/svr-runopts.c`: `-g` (no password login for root) and `-R` (create host
  keys as they are needed) are always on.
