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
changed relative to upstream and how to audit that; they are kept unmodified.
The audit for this repository is below.

The files are compiled into the `domain` library (`src/domain/CMakeLists.txt`).
The only caller is `src/domain/src/machine/slhdsa128s.cpp`, and consensus code
uses verification only (`slh_verify`): SHA-256 only, deterministic, no
allocation, no randomness. Key generation and signing are reached from the unit
tests alone (`src/domain/test/machine/sig_schemes.cpp`).

BCHN's optional `sha2_256_set_transform()` accelerator hook is left unset: the
portable SHA-256 compression function of slhdsa-c is used.

## Auditing

Two checks. Each returns nonzero if a patch does not apply or a file differs.
The loop in `BCHN-VENDORING.md` prints a mismatch and still returns success,
and its paths are BCHN's.

Against the BCHN copy, in a checkout of `mainnet-pat/bitcoin-cash-node` at
`08527635`:

```sh
(
    KTH=/path/to/kth    # this repository
    status=0
    for f in src/slhdsa/*; do
        case "${f##*/}" in CMakeLists.txt | slhdsa-tool.c) continue ;; esac
        cmp -s "$f" "$KTH/src/domain/src/machine/slhdsa/${f##*/}" || { echo "MISMATCH: ${f##*/}"; status=1; }
    done
    exit $status
)
```

Against upstream, in a pristine checkout of `pq-code-package/slhdsa-c` at
`dbfe42e6b0268ba31d568166550ee5bffa3be67d`. It applies `BCHN-CHANGES.patch`
to that checkout:

```sh
(
    KTH=/path/to/kth    # this repository
    DIR=src/domain/src/machine/slhdsa
    status=0
    git -C "$KTH" apply --check --reverse --directory="$DIR" "$KTH/$DIR/BCHN-CHANGES.patch" || status=1
    git apply "$KTH/$DIR/BCHN-CHANGES.patch" || status=1
    for f in LICENSE cbmc.h plat_local.h sha2_256.c sha2_512.c sha2_api.h \
             slh_adrs.h slh_dsa.c slh_dsa.h slh_param.h slh_sha2.c slh_sys.h slh_var.h; do
        cmp -s "$f" "$KTH/$DIR/$f" || { echo "MISMATCH: $f"; status=1; }
    done
    exit $status
)
```
