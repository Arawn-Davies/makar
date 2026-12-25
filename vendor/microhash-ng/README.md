# Vendored microhash-ng

- Source: https://github.com/Arawn-Davies/microhash (`src/microhash-ng/`)
- Version: the upstream commit in [`VERSION`](VERSION)
- Licence: MIT ([`LICENSE.txt`](LICENSE.txt))

| File | Origin |
|---|---|
| `microhash_ng.hpp` | upstream C++ reference, unmodified |
| `microhash_ng.h` | C version used by Makar: the plain-C core of upstream's Ruby extension, Ruby glue removed, names prefixed |
| `parity_test.cpp` | Makar-only host check that the two agree |

Used by the kernel's `/etc/shadow` code (`auth/microhash_ng.c`) and by
`microhash.elf`. It is **not** a cryptographic hash; see
[`docs/kernel/auth.md`](../../docs/kernel/auth.md).

To update: copy the `.hpp` over, port any change into the `.h`, update
`VERSION`, then run the parity test. A digest change also needs a new shadow
tag and new live-CD entries in `iso.sh`.
