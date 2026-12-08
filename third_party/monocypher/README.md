# Monocypher 4.0.2 (vendored)

Ed25519 (RFC 8032, `crypto_ed25519_check`) and SHA-512 for the provider's check of the Leia
conversion runtime's signature on Linux (`src/leia_neurd_sig.c`). Only these files of the
release are kept, unmodified:

| | |
|---|---|
| Source | <https://monocypher.org/download/monocypher-4.0.2.tar.gz> |
| SHA-256 | `38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c` |
| SHA-512 | as published next to the tarball on monocypher.org |
| Licence | BSD-2-Clause or CC0-1.0, at your choice: [`LICENCE.md`](LICENCE.md) |

`scripts/vendor-monocypher.sh --check` re-downloads the tarball, checks the hash and compares the
files byte for byte (the Linux CI's `Pure` job runs it). The Linux `.deb` installs `LICENCE.md`
under `/usr/share/doc/displayxr-leia-conversion/third_party/monocypher/`. The Windows provider
does not contain Monocypher (it checks Authenticode instead).
