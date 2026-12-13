# Monocypher (vendored, unmodified)

Used only by the Linux self-updater (`runtime/updater/`) to **verify** Ed25519 signatures on releases. No cryptographic primitive in this repository is written from scratch.

| | |
|---|---|
| Project | Monocypher by Loup Vaillant, https://monocypher.org |
| Version | 4.0.2 |
| Git tag / commit | `4.0.2` / `0d85f98c9d9b0227e42cf795cb527dff372b40a4` (https://github.com/LoupVaillant/Monocypher) |
| Source archive | `https://github.com/LoupVaillant/Monocypher/archive/refs/tags/4.0.2.tar.gz`, SHA-256 `bc1ca30b1b2654e4e7daf2492c0d204200e55137f23fda6b7142fd7d523bd6b4` |
| License | 2-clause BSD or CC0 1.0, your choice (`LICENCE.md`) |
| Files | `src/monocypher.{c,h}` and `src/optional/monocypher-ed25519.{c,h}` of the archive, copied byte for byte |

SHA-256 of the vendored files (check with `sha256sum` from this folder; `tests/platform/updater_test.cpp` additionally checks the code against the RFC 8032 vectors):

```
02174117935699d418443c75a558a287deb06ef8cf7c1adced61d9047d2f323d  monocypher.c
fcaf6ed771358bb4f40fba016f6518ae86ec02b1b877d2cc35ad92d3a26fd7b3  monocypher.h
97d581639dfa72be08a6d57deb7d79b736be001cb416819cab196d22559d242b  monocypher-ed25519.c
3a3035181f991a158d0e1c7567258f0bae8ba0f1f23c5512b4a1db1b3c9730ce  monocypher-ed25519.h
a5781770269d2516e52ba4863f790c10a16da4089a1e81823aee19ff1e9026b0  LICENCE.md
```

Ed25519 here is the standard RFC 8032 scheme (SHA-512), from the `monocypher-ed25519` optional files. The default Monocypher EdDSA (BLAKE2b) is **not** used: it would not interoperate with OpenSSL, which signs the releases.

To update: fetch the new archive, compare against the project's tag, replace the files, update this table and rerun `ctest -R updater`.
