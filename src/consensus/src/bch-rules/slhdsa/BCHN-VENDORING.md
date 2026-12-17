# Vendored slhdsa-c (NIST FIPS 205 SLH-DSA-SHA2-128s)

Vendored SHA-2 subset of `slhdsa-c` (portable C90/C99 implementation of **NIST FIPS 205**).

- Upstream: https://github.com/pq-code-package/slhdsa-c
- Pinned commit: `dbfe42e6b0268ba31d568166550ee5bffa3be67d` (vendored 2026-12-03)
- License: `Apache-2.0 OR ISC OR MIT` (see `LICENSE`)

Vendored sources: `slh_dsa.c`, `slh_sha2.c`, `sha2_256.c`, `sha2_512.c`, and their headers. Excluded from upstream: SHA-3/SHAKE backend (`sha3_*.c`, `slh_shake.c`), HashSLH (`slh_prehash.*`), CBMC harnesses (`proofs/`), Nix/CI configs, and upstream `test/`.

BCHN additions (not in upstream): `CMakeLists.txt`, `BCHN-VENDORING.md`, `BCHN-CHANGES.patch`, and `slhdsa-tool.c` (test-only CLI for functional tests). Every modification to upstream files is summarized and recorded verbatim in [`BCHN-CHANGES.patch`](BCHN-CHANGES.patch).

## Auditing against upstream

Verify byte-for-byte parity against a pristine checkout of `pq-code-package/slhdsa-c` at `dbfe42e6b0268ba31d568166550ee5bffa3be67d`:

```sh
# 1. Verify BCHN-CHANGES.patch applies cleanly in reverse to src/slhdsa/:
git apply --check --reverse --directory=src/slhdsa src/slhdsa/BCHN-CHANGES.patch

# 2. In a pristine upstream checkout at dbfe42e6b0268ba31d568166550ee5bffa3be67d:
git apply /path/to/src/slhdsa/BCHN-CHANGES.patch
for f in LICENSE cbmc.h plat_local.h sha2_256.c sha2_512.c sha2_api.h \
         slh_adrs.h slh_dsa.c slh_dsa.h slh_param.h slh_sha2.c slh_sys.h slh_var.h; do
    cmp -s "$f" "/path/to/src/slhdsa/$f" || echo "MISMATCH: $f"
done
```

## Consensus boundary

Parameters (`SLH-DSA-SHA2-128s`: 32 B pubkey, 64 B seckey, 7,856 B sig, 48 B seed, pure FIPS 205 Algorithm 24 `ctx = ""`) are defined in `src/slhdsa.h` and `doc/sig-schemes.md`. Consensus executes **verification only** (`slh_verify`), which is SHA-256-only, deterministic, allocation-free, reentrant, and RNG-free; hedged signing randomness in `src/slhdsa.cpp` uses `GetStrongRandBytes()`.
