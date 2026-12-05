# Vendored slhdsa-c (NIST FIPS 205, SLH-DSA-SHA2-128s)

The SHA-2 subset of [`pq-code-package/slhdsa-c`](https://github.com/pq-code-package/slhdsa-c),
a portable C implementation of NIST FIPS 205, exactly as the BCHN prototype of
CHIP-2026-06 ("Post-Quantum and Hybrid Signatures") vendors it:

- Upstream commit: `dbfe42e6b0268ba31d568166550ee5bffa3be67d`
- Taken from: `mainnet-pat/bitcoin-cash-node`, branch `generic_sig` at `08527635`,
  directory `src/slhdsa/` (byte for byte, minus its `CMakeLists.txt` and the
  test-only `slhdsa-tool.c`)
- License: `Apache-2.0 OR ISC OR MIT` (see `LICENSE`)

`BCHN-VENDORING.md` and `BCHN-CHANGES.patch` are BCHN's own record of what it
changed relative to upstream and how to audit that; they are kept unmodified so
the same audit applies here (use `src/domain/src/machine/slhdsa` as the directory).

The files are compiled into the `domain` library (`src/domain/CMakeLists.txt`).
The only caller is `src/domain/src/machine/slhdsa128s.cpp`, and consensus code
uses verification only (`slh_verify`): SHA-256 only, deterministic, no
allocation, no randomness. Key generation and signing are reached from the unit
tests alone (`src/domain/test/machine/sig_schemes.cpp`).

BCHN's optional `sha2_256_set_transform()` accelerator hook is left unset: the
portable SHA-256 compression function of slhdsa-c is used.
