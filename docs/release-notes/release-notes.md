<!-- release-notes-index:start -->
# Release notes

Dates are UTC publication dates of the linked GitHub releases. Before unified
versioning, component release dates could differ.

## Contents

- **1.x:** [1.11.0](#version-1110) · [1.10.0](#version-1100) · [1.9.0](#version-190) · [1.8.1](#version-181) · [1.8.0](#version-180) · [1.7.0](#version-170) · [1.6.1](#version-161) · [1.6.0](#version-160) · [1.5.2](#version-152) · [1.5.1](#version-151) · [1.5.0](#version-150) · [1.4.0](#version-140) · [1.3.0](#version-130) · [1.2.0](#version-120) · [1.1.0](#version-110) · [1.0.0](#version-100)
- **0.80–0.89:** [0.85.0](#version-0850) · [0.84.0](#version-0840) · [0.83.0](#version-0830) · [0.82.0](#version-0820) · [0.81.1](#version-0811) · [0.81.0](#version-0810) · [0.80.1](#version-0801) · [0.80.0](#version-0800)
- **0.70–0.79:** [0.79.0](#version-0790) · [0.78.0](#version-0780) · [0.77.0](#version-0770) · [0.76.0](#version-0760) · [0.75.0](#version-0750) · [0.74.0](#version-0740) · [0.73.0](#version-0730) · [0.72.0](#version-0720) · [0.71.0](#version-0710) · [0.70.0](#version-0700)
- **0.60–0.69:** [0.68.1](#version-0681) · [0.68.0](#version-0680)
- **0.50–0.59:** [0.57.0](#version-0570) · [0.56.0](#version-0560) · [0.55.0](#version-0550) · [0.54.0](#version-0540) · [0.53.0](#version-0530) · [0.52.0](#version-0520) · [0.51.0](#version-0510) · [0.50.0](#version-0500)
- **0.40–0.49:** [0.49.0](#version-0490) · [0.48.0](#version-0480) · [0.47.0](#version-0470) · [0.46.0](#version-0460) · [0.45.0](#version-0450) · [0.44.0](#version-0440) · [0.43.0](#version-0430) · [0.42.0](#version-0420) · [0.41.0](#version-0410) · [0.40.0](#version-0400)
- **0.30–0.39:** [0.39.0](#version-0390) · [0.38.0](#version-0380) · [0.37.0](#version-0370) · [0.36.0](#version-0360) · [0.35.0](#version-0350) · [0.34.0](#version-0340) · [0.33.0](#version-0330) · [0.32.0](#version-0320) · [0.31.0](#version-0310) · [0.30.0](#version-0300)
- **0.20–0.29:** [0.29.0](#version-0290) · [0.28.0](#version-0280) · [0.27.0](#version-0270) · [0.26.0](#version-0260) · [0.25.0](#version-0250) · [0.24.0](#version-0240) · [0.23.0](#version-0230) · [0.22.0](#version-0220) · [0.21.0](#version-0210) · [0.20.0](#version-0200)
- **0.0–0.9:** [0.9.1](#version-091) · [0.9.0](#version-090) · [0.8.0](#version-080) · [0.7.0](#version-070) · [0.6.0](#version-060) · [0.5.3](#version-053) · [0.5.2](#version-052) · [0.5.1](#version-051) · [0.5.0](#version-050) · [0.4.5](#version-045) · [0.4.4](#version-044) · [0.4.3](#version-043) · [0.4.2](#version-042) · [0.4.1](#version-041) · [0.4.0](#version-040) · [0.3.2](#version-032) · [0.3.1](#version-031) · [0.3.0](#version-030) · [0.2.0](#version-020) · [0.1.0](#version-010)
- [Before Knuth 0.1.0: Bitprim and libbitcoin](#before-knuth-010)
- [Versioning history: 0.59.0–0.67.0](#versioning-history-note-v0590---v0670)

<!-- release-notes-index:end -->

## version 1.11.0

**Published:** [2026-12-10](https://github.com/k-nuth/kth/releases/tag/v1.11.0)

### What's Changed
* wallet: send fungible tokens and NFTs from coin selection templates by @CyberAshven in https://github.com/k-nuth/kth/pull/1139
* feat(c-api): take the signature hash cache as an argument by @fpelliccioni in https://github.com/k-nuth/kth/pull/1164
* feat(secp256k1-turbo): verify SLH-DSA-SHA2-128s signatures on Apple GPUs by @fpelliccioni in https://github.com/k-nuth/kth/pull/1165
* test(domain): port BCHN's verifyscript tests and report an input's full count by @fpelliccioni in https://github.com/k-nuth/kth/pull/1174
* release: 1.11.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1175




## version 1.10.0

**Published:** [2026-12-06](https://github.com/k-nuth/kth/releases/tag/v1.10.0)

### What's Changed
* fix(rpc): tell a broadcaster why sendrawtransaction did not admit a transaction by @fpelliccioni in https://github.com/k-nuth/kth/pull/1131
* feat(domain): signature schemes and the layout of a compound key and its signature by @fpelliccioni in https://github.com/k-nuth/kth/pull/1142
* feat(infrastructure): verification of SLH-DSA-SHA2-128s signatures by @fpelliccioni in https://github.com/k-nuth/kth/pull/1143
* chore(review): review the .ipp sources and skip only the test vectors by @fpelliccioni in https://github.com/k-nuth/kth/pull/1145
* feat(domain): signature opcodes that take a compound key by @fpelliccioni in https://github.com/k-nuth/kth/pull/1144
* infrastructure: define variable_uint_size once, so the shared libraries link by @CyberAshven in https://github.com/k-nuth/kth/pull/1133
* feat(infrastructure): SLH-DSA-SHA2-128s key pairs and signatures by @fpelliccioni in https://github.com/k-nuth/kth/pull/1147
* feat(c-api): SLH-DSA-SHA2-128s key pairs, signatures and verification by @fpelliccioni in https://github.com/k-nuth/kth/pull/1148
* feat(domain): Peano, the upgrade that takes compound keys, and its date by @fpelliccioni in https://github.com/k-nuth/kth/pull/1146
* fix(node): initialize the database for the configured network by @fpelliccioni in https://github.com/k-nuth/kth/pull/1149
* feat(c-api): the date of Peano in the blockchain settings by @fpelliccioni in https://github.com/k-nuth/kth/pull/1151
* feat(secp256k1-turbo): verify SLH-DSA-SHA2-128s signatures on the GPU by @fpelliccioni in https://github.com/k-nuth/kth/pull/1153
* fix(blockchain): a stored block rejection holds only under its rules by @fpelliccioni in https://github.com/k-nuth/kth/pull/1150
* feat(consensus): hybrid signatures in the consensus library by @fpelliccioni in https://github.com/k-nuth/kth/pull/1152
* feat(blockchain): verify the SLH-DSA signatures of a block on the GPU by @fpelliccioni in https://github.com/k-nuth/kth/pull/1154
* feat(c-api): set the output an output point refers to by @fpelliccioni in https://github.com/k-nuth/kth/pull/1155
* release: 1.10.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1156




## version 1.9.0

**Published:** [2026-12-02](https://github.com/k-nuth/kth/releases/tag/v1.9.0)

### What's Changed
* rpc: answer a batch of requests with an array of responses by @CyberAshven in https://github.com/k-nuth/kth/pull/1081
* rpc: take a height as the first argument of getblockheader by @CyberAshven in https://github.com/k-nuth/kth/pull/1082
* rpc: report mempoolminfee and minrelaytxfee in getmempoolinfo by @CyberAshven in https://github.com/k-nuth/kth/pull/1085
* rpc: report pruned and pruneheight in getblockchaininfo by @CyberAshven in https://github.com/k-nuth/kth/pull/1084
* perf(infrastructure): keep a script number that fits in an int64_t out of the big number library by @fpelliccioni in https://github.com/k-nuth/kth/pull/1112
* perf(domain): build an opcode with no payload straight into the operation list by @fpelliccioni in https://github.com/k-nuth/kth/pull/1113
* perf(domain): advance each snapshot of a debug trace in its place by @fpelliccioni in https://github.com/k-nuth/kth/pull/1115
* build(release): keep the lockfiles in a release and check that they resolve by @fpelliccioni in https://github.com/k-nuth/kth/pull/1117
* fix(rpc): stop reading a request at the first lookup that breaks the document by @fpelliccioni in https://github.com/k-nuth/kth/pull/1119
* fix(node): announce this node's own address to its peers by @fpelliccioni in https://github.com/k-nuth/kth/pull/1120
* release: 1.9.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1121



## version 1.8.1

**Published:** [2026-11-29](https://github.com/k-nuth/kth/releases/tag/v1.8.1)

### What's Changed
* Expose additional domain operations through the C API by @fpelliccioni in https://github.com/k-nuth/kth/pull/1102
* Expose native error messages through the C API by @fpelliccioni in https://github.com/k-nuth/kth/pull/1104
* release: 1.8.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1105




## version 1.8.0

**Published:** [2026-11-27](https://github.com/k-nuth/kth/releases/tag/v1.8.0)

### What's Changed
* refactor: remove obsolete Boost.Log implementation by @fpelliccioni in https://github.com/k-nuth/kth/pull/961
* refactor: remove unused legacy sync collections by @fpelliccioni in https://github.com/k-nuth/kth/pull/962
* test: remove the fixtures of the legacy sync collections by @fpelliccioni in https://github.com/k-nuth/kth/pull/969
* refactor: remove unused Boost includes by @fpelliccioni in https://github.com/k-nuth/kth/pull/963
* refactor: replace lexical casts with checked integer parsing by @fpelliccioni in https://github.com/k-nuth/kth/pull/965
* refactor: remove unused Boost.Range imports by @fpelliccioni in https://github.com/k-nuth/kth/pull/966
* ci: migrate remaining actions to Node.js 24 by @fpelliccioni in https://github.com/k-nuth/kth/pull/972
* ci: pin the pull request approval action to a commit by @fpelliccioni in https://github.com/k-nuth/kth/pull/973
* fix: keep the code separator position when a program is copied by @fpelliccioni in https://github.com/k-nuth/kth/pull/970
* perf: make a debug step cost one operation, whatever the script's length by @fpelliccioni in https://github.com/k-nuth/kth/pull/975
* ci: install unzip before container CMake setup by @fpelliccioni in https://github.com/k-nuth/kth/pull/976
* perf: make a debug step cost one operation, whatever the script's length by @fpelliccioni in https://github.com/k-nuth/kth/pull/977
* refactor: replace PNG streams with byte buffers by @fpelliccioni in https://github.com/k-nuth/kth/pull/964
* refactor: return PNG bytes through expected by @fpelliccioni in https://github.com/k-nuth/kth/pull/974
* refactor: replace Boost string algorithms by @fpelliccioni in https://github.com/k-nuth/kth/pull/967
* ci: run sanitizers, RPC backends and the second package variant nightly by @fpelliccioni in https://github.com/k-nuth/kth/pull/979
* deps: use the Knuth Boost 1.92.0 recipe by @fpelliccioni in https://github.com/k-nuth/kth/pull/978
* test: a chunk completed by two peers is counted once by @fpelliccioni in https://github.com/k-nuth/kth/pull/980
* sync: count a downloaded chunk once and drop slot rounds by @fpelliccioni in https://github.com/k-nuth/kth/pull/981
* sync: tie a chunk to the peer that holds it and search past completed chunks by @fpelliccioni in https://github.com/k-nuth/kth/pull/982
* refactor: replace Boost.Locale with simdutf and direct ICU by @fpelliccioni in https://github.com/k-nuth/kth/pull/968
* build: take UTXO-Z 2.1.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/983
* crypto: select the fastest SHA-256 when the library is loaded by @fpelliccioni in https://github.com/k-nuth/kth/pull/984
* build: compile secp256k1 without AVX-512VL under GCC 16 by @fpelliccioni in https://github.com/k-nuth/kth/pull/985
* sync: hold a validated chunk until storage has room for it by @fpelliccioni in https://github.com/k-nuth/kth/pull/994
* build: take the Knuth recipe of GMP by @fpelliccioni in https://github.com/k-nuth/kth/pull/989
* validation: compute the shared hashes of a signature hash once per transaction by @fpelliccioni in https://github.com/k-nuth/kth/pull/990
* validation: size the batch tables once and move stored prevouts into their inputs by @fpelliccioni in https://github.com/k-nuth/kth/pull/991
* crypto: select SHA-256 at compile time in builds for the CPU of the machine by @fpelliccioni in https://github.com/k-nuth/kth/pull/986
* database: hash the undo checksum without copying the payload by @fpelliccioni in https://github.com/k-nuth/kth/pull/992
* crypto: hash the merkle tree of large blocks on the GPU by @fpelliccioni in https://github.com/k-nuth/kth/pull/988
* blockchain: test the template subsidy on regtest's halving schedule by @CyberAshven in https://github.com/k-nuth/kth/pull/855
* network: test the inbound message waits under deadlines, stops and races by @CyberAshven in https://github.com/k-nuth/kth/pull/857
* rpc: add uptime by @CyberAshven in https://github.com/k-nuth/kth/pull/866
* blockchain: test the template subsidy at regtest's halving height by @fpelliccioni in https://github.com/k-nuth/kth/pull/1006
* rpc: answer getblockhash and getbestblockhash from the connected chain by @CyberAshven in https://github.com/k-nuth/kth/pull/883
* rpc: add each script's byte code pattern to getblock with patterns by @CyberAshven in https://github.com/k-nuth/kth/pull/941
* feat(domain): the peer bloom filter and the partial merkle tree (BIP37, 1 of 2) by @CyberAshven in https://github.com/k-nuth/kth/pull/998
* log: keep sync internals out of the default console by @fpelliccioni in https://github.com/k-nuth/kth/pull/1018
* deps: use UTXO-Z 2.1.1 for debug-level database reports by @fpelliccioni in https://github.com/k-nuth/kth/pull/1021
* docs: correct the verbose logging option by @fpelliccioni in https://github.com/k-nuth/kth/pull/1022
* Use our published ParlayHash 0.3.0 package by @fpelliccioni in https://github.com/k-nuth/kth/pull/1023
* fix(node): wait longer before redialling a peer that keeps dropping the session by @fpelliccioni in https://github.com/k-nuth/kth/pull/1016
* style(node): declare outbound_retry as a struct by @fpelliccioni in https://github.com/k-nuth/kth/pull/1033
* fix(node): close the session of a peer that sends no blocks by @fpelliccioni in https://github.com/k-nuth/kth/pull/1017
* fix(node): close the session of a peer that does not finish a chunk in time by @fpelliccioni in https://github.com/k-nuth/kth/pull/1019
* fix(node): end seeding when it has enough addresses by @fpelliccioni in https://github.com/k-nuth/kth/pull/1020
* perf(node): run the UTXO stage on a thread of its own by @fpelliccioni in https://github.com/k-nuth/kth/pull/1014
* test(node): show the task start line the RPC accept-recovery check waits for by @fpelliccioni in https://github.com/k-nuth/kth/pull/1035
* perf(node): wake the UTXO build by event instead of polling by @fpelliccioni in https://github.com/k-nuth/kth/pull/1015
* perf(blockchain): run batch validation on a fixed group of threads by @fpelliccioni in https://github.com/k-nuth/kth/pull/1010
* perf(node): size the UTXO batches below the checkpoint by bytes by @fpelliccioni in https://github.com/k-nuth/kth/pull/1028
* perf(blockchain): keep a UTXO delta's output values in place by @fpelliccioni in https://github.com/k-nuth/kth/pull/1029
* perf(infrastructure): add a batch form of the double SHA-256 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1027
* perf(secp256k1-turbo): double SHA-256 of messages of any length on the GPU by @fpelliccioni in https://github.com/k-nuth/kth/pull/1030
* perf(infrastructure): decide per batch where it is hashed, from measured costs by @fpelliccioni in https://github.com/k-nuth/kth/pull/1031
* perf(blockchain): hash a batch's transaction ids together by @fpelliccioni in https://github.com/k-nuth/kth/pull/1032
* feat(database): let the block store remove its oldest files by @fpelliccioni in https://github.com/k-nuth/kth/pull/1025
* feat(node): remove the block files a pruning node no longer keeps by @fpelliccioni in https://github.com/k-nuth/kth/pull/1026
* fix(node): build the blocks a range left when no more are coming by @fpelliccioni in https://github.com/k-nuth/kth/pull/1038
* perf(node): close a fully validated batch by the bytes of its blocks by @fpelliccioni in https://github.com/k-nuth/kth/pull/1039
* refactor(blockchain): run batch validation on the shared ParlayLib scheduler by @fpelliccioni in https://github.com/k-nuth/kth/pull/1036
* refactor(infrastructure): give the hash dispatch model to the task that hashes by @fpelliccioni in https://github.com/k-nuth/kth/pull/1037
* feat(rpc): getindexinfo, which reports no index by @CyberAshven in https://github.com/k-nuth/kth/pull/1008
* feat(infrastructure): add a bit reader and a bit writer by @fpelliccioni in https://github.com/k-nuth/kth/pull/1050
* feat(domain): Golomb-coded set and the regular compact filter of a block (Neutrino, 1 of 3) by @CyberAshven in https://github.com/k-nuth/kth/pull/995
* build: put the compact filters (Neutrino) behind a build option by @fpelliccioni in https://github.com/k-nuth/kth/pull/1052
* build!: name the Conan options after what they select, without with_ by @fpelliccioni in https://github.com/k-nuth/kth/pull/1053
* refactor(domain): make the static members of the P2P messages constexpr by @fpelliccioni in https://github.com/k-nuth/kth/pull/1054
* style: function-style casts in the Golomb-coded set and the bit writer by @fpelliccioni in https://github.com/k-nuth/kth/pull/1055
* refactor(domain): build the Merkle tree in one place, each level hashed in place by @fpelliccioni in https://github.com/k-nuth/kth/pull/1056
* feat(domain): the script filter of a block and its entry tree (Neutrino script filter, 1 of 3) by @CyberAshven in https://github.com/k-nuth/kth/pull/1002
* feat(domain): the compact filter messages: getcfilters, cfilter, getcfheaders, cfheaders, getcfcheckpt, cfcheckpt (Neutrino, 2 of 3) by @CyberAshven in https://github.com/k-nuth/kth/pull/996
* feat(domain): the script filter tree messages: getcfrange, cfrange, getcfproof, cfproof (Neutrino script filter, 2 of 3) by @CyberAshven in https://github.com/k-nuth/kth/pull/1003
* test(node): run the template cancellation control with one ParlayLib thread by @fpelliccioni in https://github.com/k-nuth/kth/pull/1058
* feat(node): serve compact filters from an index of filter headers (Neutrino) by @fpelliccioni in https://github.com/k-nuth/kth/pull/1057
* ci: keep the logs the node tests write of their own runs by @fpelliccioni in https://github.com/k-nuth/kth/pull/1059
* fix(database): make the slots of the active chain atomic by @fpelliccioni in https://github.com/k-nuth/kth/pull/1060
* style(database): function-style casts in the block store by @fpelliccioni in https://github.com/k-nuth/kth/pull/1061
* deps: use UTXO-Z 2.2.0 for the value of a reference-mode entry by @fpelliccioni in https://github.com/k-nuth/kth/pull/1063
* database: keep a replayed block's last undo record, and accept a reference-mode replay by @CyberAshven in https://github.com/k-nuth/kth/pull/1034
* network: make outbound connections through a SOCKS5 proxy by @CyberAshven in https://github.com/k-nuth/kth/pull/803
* fix: build the WebAssembly targets with the proxy checks in place by @fpelliccioni in https://github.com/k-nuth/kth/pull/1067
* feat(node): serve wallets that load a bloom filter (BIP37, 2 of 2) by @CyberAshven in https://github.com/k-nuth/kth/pull/999
* rpc: add testmempoolaccept by @CyberAshven in https://github.com/k-nuth/kth/pull/867
* node: relay compact blocks (BIP152) by @CyberAshven in https://github.com/k-nuth/kth/pull/816
* node: give the compact block state one owner each, and no lock by @fpelliccioni in https://github.com/k-nuth/kth/pull/1069
* refactor(blockchain): return what the mempool gave a compact block by @fpelliccioni in https://github.com/k-nuth/kth/pull/1070
* refactor: use flat containers where the standard unordered ones were left by @fpelliccioni in https://github.com/k-nuth/kth/pull/1071
* rpc: let a request wait for the mining work to change by @fpelliccioni in https://github.com/k-nuth/kth/pull/1072
* rpc: long-poll getblocktemplate (BIP22) by @CyberAshven in https://github.com/k-nuth/kth/pull/877
* fix(blockchain): store the genesis block in the block files by @CyberAshven in https://github.com/k-nuth/kth/pull/1011
* node: tell every server of mining work that the work changed by @fpelliccioni in https://github.com/k-nuth/kth/pull/1073
* build: put Stratum V2 behind the sv2 option by @fpelliccioni in https://github.com/k-nuth/kth/pull/1074
* rpc: end a hold the server can no longer watch by @fpelliccioni in https://github.com/k-nuth/kth/pull/1075
* rpc: answer a long poll with a later template than the one it holds by @fpelliccioni in https://github.com/k-nuth/kth/pull/1076
* sync: answer a submitted block the coordinator never read when it stops by @fpelliccioni in https://github.com/k-nuth/kth/pull/1077
* sv2: serve Template Distribution clients: listener, setup and the template flow by @CyberAshven in https://github.com/k-nuth/kth/pull/804
* test(node): wait for a stimulus to be withdrawn before giving its peer room by @fpelliccioni in https://github.com/k-nuth/kth/pull/1078
* fix(node): close the session of a peer whose block does not parse by @fpelliccioni in https://github.com/k-nuth/kth/pull/1079
* fix(node): deliver every stage result to the sync coordinator, and only for the current chain by @fpelliccioni in https://github.com/k-nuth/kth/pull/1080
* release: 1.8.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/1094




## version 1.7.0

**Published:** [2026-11-13](https://github.com/k-nuth/kth/releases/tag/v1.7.0)

### What's Changed
* ci: reuse RPC dependencies and validate the production package without a full rebuild by @fpelliccioni in https://github.com/k-nuth/kth/pull/933
* docs: index and date release notes with the Bitprim history by @fpelliccioni in https://github.com/k-nuth/kth/pull/935
* fix: validate the current C API README build and reject cosmetic CMake changes by @fpelliccioni in https://github.com/k-nuth/kth/pull/936
* sync: compute each transaction identifier once per block during initial sync by @fpelliccioni in https://github.com/k-nuth/kth/pull/937
* sync: parse and check the blocks of a batch in parallel by @fpelliccioni in https://github.com/k-nuth/kth/pull/938
* sync: stop rebuilding the UTXO delta tables while a batch is applied by @fpelliccioni in https://github.com/k-nuth/kth/pull/939
* fix: enforce BCH transaction versions and contextual token rules by @fpelliccioni in https://github.com/k-nuth/kth/pull/940
* build: take UTXO-Z 1.1.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/942
* Exempt coinbase timelocks after Faster Blocks activation by @fpelliccioni in https://github.com/k-nuth/kth/pull/859
* Defer mainnet coinbase shape checks to the collision heights by @fpelliccioni in https://github.com/k-nuth/kth/pull/943
* Keep ASERT anchor ticks and interval fixed by @fpelliccioni in https://github.com/k-nuth/kth/pull/944
* node: advertise the connected height after advances and rewinds by @CyberAshven in https://github.com/k-nuth/kth/pull/814
* secp256k1-turbo: lane-parallel batch signature verification (AVX-512 IFMA) by @fpelliccioni in https://github.com/k-nuth/kth/pull/825
* secp256k1: algebraic batch verification for BCH Schnorr signatures by @fpelliccioni in https://github.com/k-nuth/kth/pull/826
* node: signature_verification switch with deferred batch sigchecks by @fpelliccioni in https://github.com/k-nuth/kth/pull/827
* secp256k1-turbo: GPU batch verification (CUDA and Metal) by @fpelliccioni in https://github.com/k-nuth/kth/pull/829
* database: take the UTXO store's barrier in its two halves by @fpelliccioni in https://github.com/k-nuth/kth/pull/947
* sync: judge the next batch while the UTXO barrier of the last one completes by @fpelliccioni in https://github.com/k-nuth/kth/pull/948
* build: use libsecp256k1's 32-bit arithmetic in WebAssembly by @fpelliccioni in https://github.com/k-nuth/kth/pull/953
* build: package secp256k1-turbo only when the node is built to use it by @fpelliccioni in https://github.com/k-nuth/kth/pull/955
* build!: take UTXO-Z 2.0.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/956
* network: reconnect configured peers after their sessions end by @fpelliccioni in https://github.com/k-nuth/kth/pull/950
* release: 1.7.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/957




## version 1.6.1

**Published:** [2026-11-10](https://github.com/k-nuth/kth/releases/tag/v1.6.1)

### What's Changed
* ci: run coverage nightly and investigate regressions on demand by @fpelliccioni in https://github.com/k-nuth/kth/pull/919
* fix: normalize Conan package references before release by @fpelliccioni in https://github.com/k-nuth/kth/pull/920
* node: connect fully validated blocks in batches of 500 by @fpelliccioni in https://github.com/k-nuth/kth/pull/917
* database: create the in-place stores NOCOW on btrfs by @fpelliccioni in https://github.com/k-nuth/kth/pull/916
* node: follow a peer that answers below a deep fork with headers already held by @fpelliccioni in https://github.com/k-nuth/kth/pull/928
* domain: checkpoint where the 2026 minority chain split off; two per upgrade by @fpelliccioni in https://github.com/k-nuth/kth/pull/929
* node: forget a switch's body range once the FAST range replaces it by @fpelliccioni in https://github.com/k-nuth/kth/pull/930
* Remove EB from user agents and normalize discovery delimiters by @fpelliccioni in https://github.com/k-nuth/kth/pull/921
* Negotiate WebSocket discovery during the P2P handshake by @fpelliccioni in https://github.com/k-nuth/kth/pull/922
* release: 1.6.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/931

## version 1.6.0

**Published:** [2026-11-09](https://github.com/k-nuth/kth/releases/tag/v1.6.0)

### What's Changed
* Preserve executed SigChecks in native script validation by @fpelliccioni in https://github.com/k-nuth/kth/pull/763
* Validate block structure and contextual ordering in batches by @fpelliccioni in https://github.com/k-nuth/kth/pull/764
* Preserve connected ABLA metadata on repeated header persistence by @fpelliccioni in https://github.com/k-nuth/kth/pull/765
* Wake block storage before chain reorganizations by @fpelliccioni in https://github.com/k-nuth/kth/pull/767
* Include active ancestry in header requests by @fpelliccioni in https://github.com/k-nuth/kth/pull/768
* Advance finalization only from published connected blocks by @fpelliccioni in https://github.com/k-nuth/kth/pull/766
* ci: gate external contributions behind maintainer admission by @fpelliccioni in https://github.com/k-nuth/kth/pull/800
* ci: classify maintainers using repository permissions by @fpelliccioni in https://github.com/k-nuth/kth/pull/802
* rpc: answer every request pipelined on one connection by @CyberAshven in https://github.com/k-nuth/kth/pull/769
* rpc: accept request lines that end in a bare LF by @CyberAshven in https://github.com/k-nuth/kth/pull/770
* rpc: end reply headers with Content-Length and the body with LF by @CyberAshven in https://github.com/k-nuth/kth/pull/771
* domain: decode cashaddr addresses only as the P2PKH or P2SH they name by @CyberAshven in https://github.com/k-nuth/kth/pull/774
* build: require C23 for the C API by @fpelliccioni in https://github.com/k-nuth/kth/pull/819
* domain: support constexpr CashAddr and precise address errors by @fpelliccioni in https://github.com/k-nuth/kth/pull/818
* rpc: add validateaddress by @CyberAshven in https://github.com/k-nuth/kth/pull/775
* rpc: add the coinbase merkle branch to getblocktemplatelight by @CyberAshven in https://github.com/k-nuth/kth/pull/776
* rpc: add help by @CyberAshven in https://github.com/k-nuth/kth/pull/778
* rpc: add confirmations to verbose getblockheader by @CyberAshven in https://github.com/k-nuth/kth/pull/779
* rpc: add estimatefee by @CyberAshven in https://github.com/k-nuth/kth/pull/780
* infrastructure: modernize base codecs and Bitcoin amounts by @fpelliccioni in https://github.com/k-nuth/kth/pull/824
* domain: add direct CashAddr encoding and checked address literals by @fpelliccioni in https://github.com/k-nuth/kth/pull/828
* rpc: add decoderawtransaction by @CyberAshven in https://github.com/k-nuth/kth/pull/782
* rpc: add getnetworkhashps by @CyberAshven in https://github.com/k-nuth/kth/pull/781
* rpc: report the short chain name in getblockchaininfo and getmininginfo by @CyberAshven in https://github.com/k-nuth/kth/pull/786
* rpc: add getchaintips by @CyberAshven in https://github.com/k-nuth/kth/pull/785
* network: select the next peer message instead of racing a receive and a timer by @fpelliccioni in https://github.com/k-nuth/kth/pull/830
* rpc: add gettxout by @CyberAshven in https://github.com/k-nuth/kth/pull/784
* rpc: add getnetworkinfo by @CyberAshven in https://github.com/k-nuth/kth/pull/783
* Fix standalone literal checks in CI by @fpelliccioni in https://github.com/k-nuth/kth/pull/837
* rpc: list verbose getrawmempool entries keyed by txid by @CyberAshven in https://github.com/k-nuth/kth/pull/790
* Preserve selected network defaults across configuration boundaries by @fpelliccioni in https://github.com/k-nuth/kth/pull/756
* rpc: add getblocktemplate by @CyberAshven in https://github.com/k-nuth/kth/pull/787
* Implement CHIP-2025-03 Faster Blocks and tempnet support by @fpelliccioni in https://github.com/k-nuth/kth/pull/839
* rpc: harden blockchain info snapshots and disk accounting by @CyberAshven in https://github.com/k-nuth/kth/pull/777
* test: repair the batch size and getblocktemplate tests left failing by Faster Blocks by @fpelliccioni in https://github.com/k-nuth/kth/pull/843
* Add branch-local ticks to header-index chain tips by @fpelliccioni in https://github.com/k-nuth/kth/pull/844
* Recover identical undo records after branch replay by @fpelliccioni in https://github.com/k-nuth/kth/pull/822
* ci: give the node suite room and stop its clean-start test idling by @fpelliccioni in https://github.com/k-nuth/kth/pull/848
* Avoid executor deadlock during transaction admission by @fpelliccioni in https://github.com/k-nuth/kth/pull/845
* Expose Faster Blocks tick metadata through JSON-RPC by @fpelliccioni in https://github.com/k-nuth/kth/pull/840
* Reject mutated merkle trees in light block validation by @fpelliccioni in https://github.com/k-nuth/kth/pull/849
* Recover sync after a contextual block rejection by @fpelliccioni in https://github.com/k-nuth/kth/pull/850
* Expose Faster Blocks tick schedules and progress through the C API by @fpelliccioni in https://github.com/k-nuth/kth/pull/841
* Admit local blocks through the existing sync pipeline by @fpelliccioni in https://github.com/k-nuth/kth/pull/846
* blockchain: read blocks from the flat files, and mempool transactions by txid by @fpelliccioni in https://github.com/k-nuth/kth/pull/847
* rpc: read blocks from the block files, and mempool transactions by txid by @CyberAshven in https://github.com/k-nuth/kth/pull/788
* domain: add median_time_past_of, the median time past by ancestry by @fpelliccioni in https://github.com/k-nuth/kth/pull/860
* Select proof-of-work limits independently for each check by @fpelliccioni in https://github.com/k-nuth/kth/pull/858
* Preserve invalid duplicate classification in block admission replies by @fpelliccioni in https://github.com/k-nuth/kth/pull/854
* rpc: answer getblock and getrawtransaction verbosely by @CyberAshven in https://github.com/k-nuth/kth/pull/789
* Keep contextual block rejection identities across restarts by @fpelliccioni in https://github.com/k-nuth/kth/pull/856
* rpc: add submitblock by @CyberAshven in https://github.com/k-nuth/kth/pull/792
* p2p: serve the connected chain's headers and blocks to peers by @fpelliccioni in https://github.com/k-nuth/kth/pull/861
* sync: announce each newly connected tip to peers by @fpelliccioni in https://github.com/k-nuth/kth/pull/862
* blockchain: keep the block submission reply independent of the submitter by @fpelliccioni in https://github.com/k-nuth/kth/pull/863
* build: require GCC 16.2 and probe coroutine binding lifetime by @fpelliccioni in https://github.com/k-nuth/kth/pull/865
* mempool: expire transactions unconfirmed for two weeks by @fpelliccioni in https://github.com/k-nuth/kth/pull/869
* mempool: price transactions at BCHN's relay floor, by size by @fpelliccioni in https://github.com/k-nuth/kth/pull/868
* mempool: bound the pool and raise its minimum fee when full by @fpelliccioni in https://github.com/k-nuth/kth/pull/870
* node: ask peers for the transactions they announce and offer them to the mempool by @fpelliccioni in https://github.com/k-nuth/kth/pull/872
* ci: reuse tested packages and run isolated test shards by @fpelliccioni in https://github.com/k-nuth/kth/pull/878
* node: send each peer the mempool's minimum fee as its fee filter by @fpelliccioni in https://github.com/k-nuth/kth/pull/873
* node: keep transactions whose parents are missing, and ask for the parents by @fpelliccioni in https://github.com/k-nuth/kth/pull/876
* node: announce admitted transactions to peers and serve their getdata by @fpelliccioni in https://github.com/k-nuth/kth/pull/884
* node: drop the orphans a connected block resolves by @fpelliccioni in https://github.com/k-nuth/kth/pull/886
* build: introduce explicit RPC backend selection by @fpelliccioni in https://github.com/k-nuth/kth/pull/794
* node: answer a peer's mempool request as BCHN does by @fpelliccioni in https://github.com/k-nuth/kth/pull/889
* node: add gRPC Protobuf query backend by @fpelliccioni in https://github.com/k-nuth/kth/pull/798
* node: read the gRPC transport's in-flight count after join without waiting by @fpelliccioni in https://github.com/k-nuth/kth/pull/891
* node: add Cap'n Proto RPC query backend by @fpelliccioni in https://github.com/k-nuth/kth/pull/799
* node: let the Cap'n Proto test reader's destructor match the reader it overrides by @fpelliccioni in https://github.com/k-nuth/kth/pull/892
* build: take asio 1.38.3-kth.3, with a configurable selection timer by @fpelliccioni in https://github.com/k-nuth/kth/pull/893
* network: run on a browser Worker, over a WebSocket byte stream by @fpelliccioni in https://github.com/k-nuth/kth/pull/894
* node: synchronize BCH headers in a browser Worker by @fpelliccioni in https://github.com/k-nuth/kth/pull/895
* network: add native WebSocket peers and endpoint discovery by @fpelliccioni in https://github.com/k-nuth/kth/pull/810
* ci: name the reusable build workflows by @fpelliccioni in https://github.com/k-nuth/kth/pull/898
* node: follow a heavier branch in header_sync by @fpelliccioni in https://github.com/k-nuth/kth/pull/897
* node: keep a browser header client's chain across reloads by @fpelliccioni in https://github.com/k-nuth/kth/pull/811
* node: count only outbound peers toward the outbound target by @fpelliccioni in https://github.com/k-nuth/kth/pull/899
* network: use the platform timer in the WebSocket transport by @fpelliccioni in https://github.com/k-nuth/kth/pull/903
* node: synchronize browser headers from several peers by @fpelliccioni in https://github.com/k-nuth/kth/pull/900
* node: report a browser header client's chain state and settings by @fpelliccioni in https://github.com/k-nuth/kth/pull/901
* node: sample block and transaction content in the browser header client by @fpelliccioni in https://github.com/k-nuth/kth/pull/902
* node: report header_sync failures with std::expected by @fpelliccioni in https://github.com/k-nuth/kth/pull/905
* ci: pin conan-toolchains in the browser controls job by @fpelliccioni in https://github.com/k-nuth/kth/pull/907
* chain: add chain.full_validation, an IBD that validates every block by @fpelliccioni in https://github.com/k-nuth/kth/pull/908
* test: preload the ASan runtime before the no-CSPRNG shim by @fpelliccioni in https://github.com/k-nuth/kth/pull/909
* c-api: refresh generated wrappers and report async mining failures by @fpelliccioni in https://github.com/k-nuth/kth/pull/910
* ci: restore coverage caching and batch Catch tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/913
* c-api: preserve async completion and release failed subscriptions by @fpelliccioni in https://github.com/k-nuth/kth/pull/912
* test: expect the consensus library's script verdict in full validation by @fpelliccioni in https://github.com/k-nuth/kth/pull/915
* release: 1.6.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/914

## version 1.5.2

**Published:** [2026-10-31](https://github.com/k-nuth/kth/releases/tag/v1.5.2)

### What's Changed
* rpc: return the raw header from getblockheader with verbose=false by @CyberAshven in https://github.com/k-nuth/kth/pull/758
* Expose C API operations required by WASM bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/761
* release: 1.5.2 by @fpelliccioni in https://github.com/k-nuth/kth/pull/762

## version 1.5.1

**Published:** [2026-10-31](https://github.com/k-nuth/kth/releases/tag/v1.5.1)

### What's Changed
* Fix GMP component requirements and validate installed Conan consumers by @fpelliccioni in https://github.com/k-nuth/kth/pull/757
* Fix compiler diagnostics and preserve failed operation results by @fpelliccioni in https://github.com/k-nuth/kth/pull/754
* Verify generated C-API enum conversion mappings by @fpelliccioni in https://github.com/k-nuth/kth/pull/751
* Preserve the selected big-number backend when staging C-API outputs by @fpelliccioni in https://github.com/k-nuth/kth/pull/755
* ci: build external pull requests without Conan credentials by @fpelliccioni in https://github.com/k-nuth/kth/pull/759
* release: 1.5.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/760

## version 1.5.0

**Published:** [2026-10-30](https://github.com/k-nuth/kth/releases/tag/v1.5.0)

### What's Changed
* Update CLI11 to 2.7.2 by @fpelliccioni in https://github.com/k-nuth/kth/pull/718
* Strengthen reorg state checks and stabilize timer coverage by @fpelliccioni in https://github.com/k-nuth/kth/pull/717
* deps: update Conan dependencies to the latest Conan Center releases by @fpelliccioni in https://github.com/k-nuth/kth/pull/719
* blockchain: apply the SigChecks per-transaction limit of each block's own rules by @fpelliccioni in https://github.com/k-nuth/kth/pull/720
* node: resume the body download above the bodies the store already holds by @fpelliccioni in https://github.com/k-nuth/kth/pull/722
* sync: use lossless Asio selection for block download and shutdown by @fpelliccioni in https://github.com/k-nuth/kth/pull/723
* test: fix stored-body response sends after Asio channel migration by @fpelliccioni in https://github.com/k-nuth/kth/pull/730
* node: admit the first body range on an empty genesis store by @fpelliccioni in https://github.com/k-nuth/kth/pull/726
* infrastructure: update vendored secp256k1 to v0.8.0 with BCH Schnorr by @fpelliccioni in https://github.com/k-nuth/kth/pull/541
* build: update local and CI Emscripten toolchains to 6.0.13 by @fpelliccioni in https://github.com/k-nuth/kth/pull/729
* deps: update Catch2 to 3.16.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/727
* deps: update simdutf to 9.3.2 by @fpelliccioni in https://github.com/k-nuth/kth/pull/731
* blockchain: remove stray nodiscard attribute from data member by @fpelliccioni in https://github.com/k-nuth/kth/pull/738
* Refactor C API helpers and generate type conversions by @fpelliccioni in https://github.com/k-nuth/kth/pull/741
* Update C API public headers by @fpelliccioni in https://github.com/k-nuth/kth/pull/742
* test: wait for concurrent channel producers before executor shutdown by @fpelliccioni in https://github.com/k-nuth/kth/pull/737
* deps: use published LMDB source mirrors by @fpelliccioni in https://github.com/k-nuth/kth/pull/740
* Add native HD derivation path parsing and derivation by @fpelliccioni in https://github.com/k-nuth/kth/pull/743
* Declare byte_reader construction and accessors noexcept by @fpelliccioni in https://github.com/k-nuth/kth/pull/744
* mempool: preserve first-seen claims during concurrent removals by @fpelliccioni in https://github.com/k-nuth/kth/pull/736
* Reject noncanonical CompactSize during deserialization by @fpelliccioni in https://github.com/k-nuth/kth/pull/735
* Declare non-allocating domain from_data factories noexcept by @fpelliccioni in https://github.com/k-nuth/kth/pull/745
* deps: update OpenSSL to 4.1.0 and B2 to 5.6.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/724
* Install database detail header required by public headers by @fpelliccioni in https://github.com/k-nuth/kth/pull/746
* Separate generated C-API adapters from hand-written sources by @fpelliccioni in https://github.com/k-nuth/kth/pull/749
* Separate BCH transaction consensus limits from Knuth standardness by @fpelliccioni in https://github.com/k-nuth/kth/pull/728
* Declare non-allocating domain serializers noexcept by @fpelliccioni in https://github.com/k-nuth/kth/pull/747
* Return serialization errors for valueless token variants by @fpelliccioni in https://github.com/k-nuth/kth/pull/748
* Complete exception barriers for C API status functions by @fpelliccioni in https://github.com/k-nuth/kth/pull/739
* Reduce compilation cost of imported script vectors by @fpelliccioni in https://github.com/k-nuth/kth/pull/753
* release: 1.5.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/750

## version 1.4.0

**Published:** [2026-10-26](https://github.com/k-nuth/kth/releases/tag/v1.4.0)

### What's Changed
* blockchain: make the block-template coinbase reserve configurable by @fpelliccioni in https://github.com/k-nuth/kth/pull/530
* blockchain: accept a coinbase reserve in fetch_mining_template by @fpelliccioni in https://github.com/k-nuth/kth/pull/531
* node: move the mining job store out of the rpc layer by @fpelliccioni in https://github.com/k-nuth/kth/pull/532
* node: extract block reassembly and submit from submitblocklight by @fpelliccioni in https://github.com/k-nuth/kth/pull/533
* node: add Stratum V2 message framing by @fpelliccioni in https://github.com/k-nuth/kth/pull/534
* node: add Stratum V2 variable-length primitives by @fpelliccioni in https://github.com/k-nuth/kth/pull/535
* chore: review all source modules in coderabbit, not just infrastructure by @fpelliccioni in https://github.com/k-nuth/kth/pull/536
* infrastructure: make to_data_chunk fail loud on a serialization error by @fpelliccioni in https://github.com/k-nuth/kth/pull/538
* node: add the fixed-shape Stratum V2 TDP messages by @fpelliccioni in https://github.com/k-nuth/kth/pull/537
* node: add the sequence-bearing Stratum V2 TDP messages by @fpelliccioni in https://github.com/k-nuth/kth/pull/539
* node: add the Stratum V2 connection-setup messages by @fpelliccioni in https://github.com/k-nuth/kth/pull/540
* node: enable the JSON-RPC server by default by @fpelliccioni in https://github.com/k-nuth/kth/pull/542
* consensus: map verify_flags_minimal_if to SCRIPT_VERIFY_MINIMALIF by @fpelliccioni in https://github.com/k-nuth/kth/pull/545
* consensus: add StackItem abstraction and hwaccel::IsAllZeros to the interpreter by @fpelliccioni in https://github.com/k-nuth/kth/pull/546
* database, blockchain: fix full-mode UTXO-Z value serialization by @fpelliccioni in https://github.com/k-nuth/kth/pull/547
* blockchain: always provide the BCH script-checker context in verify_script by @fpelliccioni in https://github.com/k-nuth/kth/pull/548
* domain: activate BIP16 (P2SH) by height, matching BCHN by @fpelliccioni in https://github.com/k-nuth/kth/pull/549
* node, blockchain: full validation of post-checkpoint blocks during IBD by @fpelliccioni in https://github.com/k-nuth/kth/pull/550
* node, blockchain: align UTXO-build batches to the checkpoint boundary by @fpelliccioni in https://github.com/k-nuth/kth/pull/551
* node: validate the tip's trailing blocks without waiting for a full batch by @fpelliccioni in https://github.com/k-nuth/kth/pull/552
* database, node: resume UTXO build from the persisted height by @fpelliccioni in https://github.com/k-nuth/kth/pull/553
* database: remove dead commented-out LMDB block/UTXO storage code by @fpelliccioni in https://github.com/k-nuth/kth/pull/555
* blockchain: enforce the per-transaction and per-block SigChecks limits by @fpelliccioni in https://github.com/k-nuth/kth/pull/556
* blockchain: build the signature-checker context once per transaction by @fpelliccioni in https://github.com/k-nuth/kth/pull/557
* node: deliver the block_range_request reliably so download can't stall at startup by @fpelliccioni in https://github.com/k-nuth/kth/pull/558
* c-api: expose the UTXO-Z mode and embedded-bloom build info by @fpelliccioni in https://github.com/k-nuth/kth/pull/559
* node: retry instead of dropping in the block-supervisor input bridge by @fpelliccioni in https://github.com/k-nuth/kth/pull/560
* node: let utxo_build_task exit on the node stop signal to unblock shutdown by @fpelliccioni in https://github.com/k-nuth/kth/pull/561
* db: remove the unreferenced pre-v1 LMDB stores by @fpelliccioni in https://github.com/k-nuth/kth/pull/564
* db: drop the deleted store .ipp files from the CMakeLists source list by @fpelliccioni in https://github.com/k-nuth/kth/pull/565
* blockchain: track the finalized block (BCHN-style) by @fpelliccioni in https://github.com/k-nuth/kth/pull/567
* blockchain: wire the finalized-block tracker into header sync by @fpelliccioni in https://github.com/k-nuth/kth/pull/568
* chore: tune CodeRabbit config to cut review churn by @fpelliccioni in https://github.com/k-nuth/kth/pull/569
* blockchain: enforce header finalization + detect reorg candidates by @fpelliccioni in https://github.com/k-nuth/kth/pull/570
* blockchain: record undo data and disconnect blocks (reorg execution, part 1) by @fpelliccioni in https://github.com/k-nuth/kth/pull/571
* blockchain: address blocks by height through the active chain by @fpelliccioni in https://github.com/k-nuth/kth/pull/572
* node: switch the active chain onto a heavier branch (reorg execution, part 2) by @fpelliccioni in https://github.com/k-nuth/kth/pull/573
* test: exercise the reorg undo round-trip against a real UTXO-Z database by @fpelliccioni in https://github.com/k-nuth/kth/pull/574
* test: real-chain fixture for reorg integration testing by @fpelliccioni in https://github.com/k-nuth/kth/pull/575
* node: drop block work downloaded for an abandoned branch by @fpelliccioni in https://github.com/k-nuth/kth/pull/576
* test: reorganize a real chain end to end, and fix what that found by @fpelliccioni in https://github.com/k-nuth/kth/pull/578
* blockchain: hold off on a branch that would rewind the chain deeply by @fpelliccioni in https://github.com/k-nuth/kth/pull/577
* test: reorganize, restart, and refuse to write — the reorg paths that end a run by @fpelliccioni in https://github.com/k-nuth/kth/pull/579
* node: tell the mempool when a block connects, and stop when the build cannot by @fpelliccioni in https://github.com/k-nuth/kth/pull/581
* docs: write down how the UTXO set is synchronized, and what it costs by @fpelliccioni in https://github.com/k-nuth/kth/pull/585
* blockchain: let first-seen pick a winner however the inputs are ordered by @fpelliccioni in https://github.com/k-nuth/kth/pull/586
* docs: note that the mempool's conflict branch is a double-spend-proof seam by @fpelliccioni in https://github.com/k-nuth/kth/pull/588
* docs: express stage 1 as windows, because a mutex cannot cross a suspension by @fpelliccioni in https://github.com/k-nuth/kth/pull/590
* docs: state what the node needs from the UTXO store, and why by @fpelliccioni in https://github.com/k-nuth/kth/pull/591
* docs: concurrent historical resolution is the ask, not absence from memory by @fpelliccioni in https://github.com/k-nuth/kth/pull/595
* docs: make batch result counts explicit by @fpelliccioni in https://github.com/k-nuth/kth/pull/597
* docs: say what the height on a delete means, and make it agree with a read by @fpelliccioni in https://github.com/k-nuth/kth/pull/598
* docs: declare eligible uniqueness, which is what makes "the first one" correct by @fpelliccioni in https://github.com/k-nuth/kth/pull/599
* docs: separate the one legitimate transient duplicate from the evidence of a bug by @fpelliccioni in https://github.com/k-nuth/kth/pull/601
* database: give an undo record the identity that lets a restart find it again by @fpelliccioni in https://github.com/k-nuth/kth/pull/604
* blockchain: make validating a transaction and admitting one two calls rather than one call and a flag by @fpelliccioni in https://github.com/k-nuth/kth/pull/607
* blockchain: build the block template from a set the mempool was actually in by @fpelliccioni in https://github.com/k-nuth/kth/pull/614
* ci: let the coverage step run, and make a report that was never produced say so by @fpelliccioni in https://github.com/k-nuth/kth/pull/610
* fix(ci): make the Conan update check actionable by @fpelliccioni in https://github.com/k-nuth/kth/pull/613
* ci: run github-script on Node.js 24 by @fpelliccioni in https://github.com/k-nuth/kth/pull/619
* ci: make workflow checks easier to scan by @fpelliccioni in https://github.com/k-nuth/kth/pull/620
* blockchain: publish the chain state, the tip it describes and their label as one thing by @fpelliccioni in https://github.com/k-nuth/kth/pull/615
* blockchain: admit a template's capture or refuse it, rather than asking whether a transition is running by @fpelliccioni in https://github.com/k-nuth/kth/pull/622
* domain: enforce integer signedness with concepts by @fpelliccioni in https://github.com/k-nuth/kth/pull/626
* ci: make a slow run explain itself in the job summary by @fpelliccioni in https://github.com/k-nuth/kth/pull/627
* fix: keep the stale cutoff in the timestamp domain by @fpelliccioni in https://github.com/k-nuth/kth/pull/628
* ci: stop the cache budget from evicting the cache that matters by @fpelliccioni in https://github.com/k-nuth/kth/pull/629
* ci: prune caches through the REST API instead of a tool the container lacks by @fpelliccioni in https://github.com/k-nuth/kth/pull/630
* ci: prove the recipe has one revision on every platform, or say it does not by @fpelliccioni in https://github.com/k-nuth/kth/pull/637
* chore: stop shipping an editor residue inside every package by @fpelliccioni in https://github.com/k-nuth/kth/pull/639
* ci: reclaim the cache a merged pull request leaves behind by @fpelliccioni in https://github.com/k-nuth/kth/pull/640
* deps: take the conan upgrades that resolve, and say why two do not by @fpelliccioni in https://github.com/k-nuth/kth/pull/643
* ci: give the reusable workflows their own credential interface by @fpelliccioni in https://github.com/k-nuth/kth/pull/644
* deps: move to UTXO-Z 0.9.1, and to the contracts it changed underneath by @fpelliccioni in https://github.com/k-nuth/kth/pull/645
* node: make a half-applied UTXO batch impossible to continue past by @fpelliccioni in https://github.com/k-nuth/kth/pull/602
* blockchain: give the UTXO store the exclusion window its deletions require by @fpelliccioni in https://github.com/k-nuth/kth/pull/651
* sync: publish the connected tip where blocks are connected, not where they are stored by @fpelliccioni in https://github.com/k-nuth/kth/pull/654
* ci: move recipe artifacts to Node 24 by @fpelliccioni in https://github.com/k-nuth/kth/pull/659
* sync: keep the peers a new block range needs, and name the worker that owns each slot by @fpelliccioni in https://github.com/k-nuth/kth/pull/658
* blockchain: remove the second UTXO builder, which no longer had a caller by @fpelliccioni in https://github.com/k-nuth/kth/pull/660
* blockchain: close the UTXO store when an operation may have left it half-applied by @fpelliccioni in https://github.com/k-nuth/kth/pull/664
* node: report a fatal connect failure after the UTXO window is released by @fpelliccioni in https://github.com/k-nuth/kth/pull/665
* node: hold the post-checkpoint range until the UTXO set describes the block below it by @fpelliccioni in https://github.com/k-nuth/kth/pull/667
* database: take the append cursor from what was written, not from what was allocated by @fpelliccioni in https://github.com/k-nuth/kth/pull/670
* node: give the executor one synchronized rule for its own lifecycle by @fpelliccioni in https://github.com/k-nuth/kth/pull/672
* node: follow the header tip when it moves past a drained body range by @fpelliccioni in https://github.com/k-nuth/kth/pull/685
* node: let a stop end the heartbeat instead of waiting it out by @fpelliccioni in https://github.com/k-nuth/kth/pull/690
* network: let a stop end the status wait instead of waiting it out by @fpelliccioni in https://github.com/k-nuth/kth/pull/691
* node: ask the next peer instead of parking the request that chose it by @fpelliccioni in https://github.com/k-nuth/kth/pull/694
* blockchain: make the BIP30 duplicate coinbases independent of the batch partition by @fpelliccioni in https://github.com/k-nuth/kth/pull/696
* node: a batch's headers must be durable before it mutates, and the chain state must not come from the checkpoint by @fpelliccioni in https://github.com/k-nuth/kth/pull/699
* node-exe: end the process when the node ends, not only when a signal arrives by @fpelliccioni in https://github.com/k-nuth/kth/pull/703
* node: tell a peer with nothing new apart from a peer that failed, and confirm the tip where the peers run out by @fpelliccioni in https://github.com/k-nuth/kth/pull/707
* node: observe the block announcements the node already receives by @fpelliccioni in https://github.com/k-nuth/kth/pull/709
* Fix duplicate peer identities in concurrent manager tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/713
* node: tell a datadir that is not there apart from one that cannot be queried by @fpelliccioni in https://github.com/k-nuth/kth/pull/704
* node: unify header ingestion and coordinator-owned sync walk by @fpelliccioni in https://github.com/k-nuth/kth/pull/711
* Fix sanitizer findings in serialization and test fixtures by @fpelliccioni in https://github.com/k-nuth/kth/pull/712
* Fix RPC shutdown and make UTXO compaction explicit by @fpelliccioni in https://github.com/k-nuth/kth/pull/714
* Integrate UTXO-Z 1.0.0 geometry 4 by @fpelliccioni in https://github.com/k-nuth/kth/pull/715
* release: 1.4.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/716

## version 1.3.0

**Published:** [2026-07-28](https://github.com/k-nuth/kth/releases/tag/v1.3.0)

### What's Changed
* refactor(blockchain): move block validation metadata out of the domain type by @fpelliccioni in https://github.com/k-nuth/kth/pull/487
* refactor(blockchain): move transaction validation metadata out of the domain type by @fpelliccioni in https://github.com/k-nuth/kth/pull/489
* refactor: remove abandoned mempool (dead v1/v2 + LMDB unconfirmed path) by @fpelliccioni in https://github.com/k-nuth/kth/pull/492
* chore: use "2016-present" in the Knuth copyright header by @fpelliccioni in https://github.com/k-nuth/kth/pull/493
* build: add mempool_backend conan flag (cfm|parlay) propagated to code by @fpelliccioni in https://github.com/k-nuth/kth/pull/495
* vendor: add ParlayHash (third_party/parlayhash, pinned 081408ba) by @fpelliccioni in https://github.com/k-nuth/kth/pull/499
* mempool: implement the BCH mempool (concurrent maps, cfm/parlay backends) by @fpelliccioni in https://github.com/k-nuth/kth/pull/500
* mempool: wire the mempool into the organizers (admit / evict) by @fpelliccioni in https://github.com/k-nuth/kth/pull/501
* mempool: reimplement the mempool reader functions against the mempool by @fpelliccioni in https://github.com/k-nuth/kth/pull/502
* mempool: resolve unconfirmed-parent prevouts from the mempool (chained txs) by @fpelliccioni in https://github.com/k-nuth/kth/pull/503
* mempool: cache per-tx sigchecks in the mempool entry by @fpelliccioni in https://github.com/k-nuth/kth/pull/504
* mempool: assemble the block template from the mempool (GBT) by @fpelliccioni in https://github.com/k-nuth/kth/pull/505
* mempool: persist the mempool to disk across restarts (mempool.dat) by @fpelliccioni in https://github.com/k-nuth/kth/pull/507
* mempool: add mempool query readers for the BCH JSON-RPC mempool calls by @fpelliccioni in https://github.com/k-nuth/kth/pull/508
* c-api: move domain bindings under kth_domain_* and domain/ directories by @fpelliccioni in https://github.com/k-nuth/kth/pull/509
* c-api: expose the mempool query readers on the chain interface by @fpelliccioni in https://github.com/k-nuth/kth/pull/510
* node: fix node-exe startup crashes in the CLI parser by @fpelliccioni in https://github.com/k-nuth/kth/pull/511
* network: restore post-handshake service handlers (getaddr, announcements) by @fpelliccioni in https://github.com/k-nuth/kth/pull/512
* node: move p2p_node from the network module to the node module by @fpelliccioni in https://github.com/k-nuth/kth/pull/513
* node: serve the BIP-35 mempool message with an inv of pooled txs by @fpelliccioni in https://github.com/k-nuth/kth/pull/514
* node: apply config-file settings and shorten the config keys by @fpelliccioni in https://github.com/k-nuth/kth/pull/515
* node: add an optional JSON-RPC server (foundation) by @fpelliccioni in https://github.com/k-nuth/kth/pull/516
* node: add getblocktemplatelight JSON-RPC method by @fpelliccioni in https://github.com/k-nuth/kth/pull/517
* node: add submitblocklight JSON-RPC method by @fpelliccioni in https://github.com/k-nuth/kth/pull/518
* node: add getmininginfo JSON-RPC method by @fpelliccioni in https://github.com/k-nuth/kth/pull/519
* c-api: expose the mining info reader (sync + async) on the chain interface by @fpelliccioni in https://github.com/k-nuth/kth/pull/520
* c-api: expose the mining template reader (sync + async) on the chain interface by @fpelliccioni in https://github.com/k-nuth/kth/pull/521
* c-api: generate the async mining-info flavor by @fpelliccioni in https://github.com/k-nuth/kth/pull/522
* c-api: generate the block-height reader (sync + async) by @fpelliccioni in https://github.com/k-nuth/kth/pull/523
* node: add blockchain query JSON-RPC methods by @fpelliccioni in https://github.com/k-nuth/kth/pull/524
* node: add mempool, block-header and sendrawtransaction JSON-RPC methods by @fpelliccioni in https://github.com/k-nuth/kth/pull/525
* blockchain: cache the block template in the core by @fpelliccioni in https://github.com/k-nuth/kth/pull/526
* network: fix regtest network identifier (regtest was running as mainnet) by @fpelliccioni in https://github.com/k-nuth/kth/pull/527
* infrastructure: fix integer-overflow bounds checks in byte_reader (remote DoS) by @fpelliccioni in https://github.com/k-nuth/kth/pull/528
* release: 1.3.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/529

## version 1.2.0

**Published:** [2026-07-16](https://github.com/k-nuth/kth/releases/tag/v1.2.0)

### What's Changed
* refactor(domain): immutable value types for chain primitives by @fpelliccioni in https://github.com/k-nuth/kth/pull/387
* refactor(domain): rewrite to_data with byte_writer, retire data_sink/ostream stack by @fpelliccioni in https://github.com/k-nuth/kth/pull/394
* perf(ci): stop version.hpp from invalidating ccache on every commit by @fpelliccioni in https://github.com/k-nuth/kth/pull/405
* ci: unstick ccache save (0% hit rate → real cache reuse) by @fpelliccioni in https://github.com/k-nuth/kth/pull/407
* refactor(cli): replace Boost.Program_options with CLI11 + modernize config-type API by @fpelliccioni in https://github.com/k-nuth/kth/pull/410
* refactor(infrastructure): default authority::operator== by @fpelliccioni in https://github.com/k-nuth/kth/pull/413
* refactor(infrastructure): modernize decode_hash to std::expected by @fpelliccioni in https://github.com/k-nuth/kth/pull/419
* refactor(wallet): tighten ek_private surface by @fpelliccioni in https://github.com/k-nuth/kth/pull/423
* refactor(wallet): tighten ek_public surface by @fpelliccioni in https://github.com/k-nuth/kth/pull/424
* refactor(wallet): tighten ek_token surface by @fpelliccioni in https://github.com/k-nuth/kth/pull/425
* refactor(wallet): make hd_public + hd_private valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/427
* refactor(wallet): add hd_private::from_hd_key + wipe() on both hd types by @fpelliccioni in https://github.com/k-nuth/kth/pull/428
* refactor(wallet): drop hd_private inheritance, use composition by @fpelliccioni in https://github.com/k-nuth/kth/pull/429
* refactor(wallet): make address-returning APIs explicit by @fpelliccioni in https://github.com/k-nuth/kth/pull/430
* refactor(wallet): make payment_address valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/431
* refactor(wallet): make ec_public + ec_private valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/432
* refactor(infrastructure): modernize binary — factories, comparators, hash by @fpelliccioni in https://github.com/k-nuth/kth/pull/434
* refactor(wallet): make stealth_address valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/433
* refactor(infrastructure): make binary constexpr, header-only by @fpelliccioni in https://github.com/k-nuth/kth/pull/435
* refactor(wallet): modernize stealth_receiver by @fpelliccioni in https://github.com/k-nuth/kth/pull/436
* refactor(wallet): modernize stealth_sender by @fpelliccioni in https://github.com/k-nuth/kth/pull/437
* refactor(wallet): make bitcoin_uri a functional value type by @fpelliccioni in https://github.com/k-nuth/kth/pull/438
* refactor(c-api): redesign cashtoken to single-call create_* by @fpelliccioni in https://github.com/k-nuth/kth/pull/440
* refactor(c-api): align wallet bindings with valid-by-construction sweep by @fpelliccioni in https://github.com/k-nuth/kth/pull/439
* refactor(c-api): align kth_wallet_ec_to_address version with C++ by @fpelliccioni in https://github.com/k-nuth/kth/pull/415
* refactor(test): use Catch2 StringMaker instead of ADL operator<< by @fpelliccioni in https://github.com/k-nuth/kth/pull/417
* refactor(domain): default equality for value-only message types by @fpelliccioni in https://github.com/k-nuth/kth/pull/418
* refactor(infrastructure): split timeout jitter from broken RNG by @fpelliccioni in https://github.com/k-nuth/kth/pull/414
* refactor(infrastructure): order checkpoint by height, then hash by @fpelliccioni in https://github.com/k-nuth/kth/pull/420
* refactor(infrastructure): modernize decode_base58/85 to std::expected by @fpelliccioni in https://github.com/k-nuth/kth/pull/416
* refactor(wallet): make ec_public constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/441
* ci: split Conan cache into sanitizer / clean families by @fpelliccioni in https://github.com/k-nuth/kth/pull/442
* refactor(wallet): make ec_private constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/443
* refactor(wallet): make ek_private / ek_public / ek_token constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/444
* refactor(wallet): make payment_address constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/445
* refactor(wallet): make hd_public constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/446
* refactor(wallet): make hd_private constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/447
* refactor(wallet): make stealth_{address,receiver,sender} + bitcoin_uri constexpr-usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/448
* refactor(domain/chain): apply valid-by-construction to point by @fpelliccioni in https://github.com/k-nuth/kth/pull/450
* refactor(domain/chain): apply valid-by-construction to point_value, light_block, utxo by @fpelliccioni in https://github.com/k-nuth/kth/pull/451
* refactor(domain/chain): add defaulted <=> to stealth, points_value, history by @fpelliccioni in https://github.com/k-nuth/kth/pull/453
* fix(domain/chain): make history_compact / history comparison usable by @fpelliccioni in https://github.com/k-nuth/kth/pull/458
* fix(c-api): update chain point / output_point / input_point / utxo bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/457
* refactor(domain/chain): make compact valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/455
* refactor(domain/chain): apply valid-by-construction to block by @fpelliccioni in https://github.com/k-nuth/kth/pull/459
* refactor(domain/chain): valid-by-construction for merkle_block + compact_block by @fpelliccioni in https://github.com/k-nuth/kth/pull/460
* refactor(domain/chain): drop header default constructor (valid-by-construction) by @fpelliccioni in https://github.com/k-nuth/kth/pull/463
* refactor(domain/chain): remove header::is_valid(); construction validity via create() by @fpelliccioni in https://github.com/k-nuth/kth/pull/464
* refactor(domain/chain): domain construction is syntactic-only, never fails by @fpelliccioni in https://github.com/k-nuth/kth/pull/465
* refactor(domain/chain): restore public constructors; drop the create() factories by @fpelliccioni in https://github.com/k-nuth/kth/pull/466
* refactor(domain/chain): transaction is a structural aggregate (no is_valid, immutable) by @fpelliccioni in https://github.com/k-nuth/kth/pull/467
* refactor(domain/message): prefilled_transaction is valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/468
* fix(network): never send a ping with a zero nonce by @fpelliccioni in https://github.com/k-nuth/kth/pull/471
* refactor(infrastructure): give pseudo_random a typed interface by @fpelliccioni in https://github.com/k-nuth/kth/pull/472
* refactor(infrastructure): use the CSPRNG for peer selection; drop the broken generator by @fpelliccioni in https://github.com/k-nuth/kth/pull/475
* refactor(domain/message): drop the vestigial validity flags by @fpelliccioni in https://github.com/k-nuth/kth/pull/469
* refactor(domain/message): drop the default-sentinel is_valid() by @fpelliccioni in https://github.com/k-nuth/kth/pull/470
* refactor(domain/message): types with wire caps are valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/478
* perf(blockchain): stop prune from scanning the whole pool; add a block_pool store benchmark by @fpelliccioni in https://github.com/k-nuth/kth/pull/479
* fix(infrastructure): build pseudo_random on macOS by @fpelliccioni in https://github.com/k-nuth/kth/pull/480
* refactor(domain/message): addrv2_entry is valid-by-construction by @fpelliccioni in https://github.com/k-nuth/kth/pull/481
* refactor(domain/message): drop double_spend_proof sentinels and setters by @fpelliccioni in https://github.com/k-nuth/kth/pull/482
* refactor(domain/chain): drop chain_state::is_valid sentinel by @fpelliccioni in https://github.com/k-nuth/kth/pull/483
* fix(c-api): drop double_spend_proof wrappers removed from the domain type by @fpelliccioni in https://github.com/k-nuth/kth/pull/484
* fix(blockchain/bench): use boost::atomic_shared_ptr for the COW block pool by @fpelliccioni in https://github.com/k-nuth/kth/pull/485
* release: 1.2.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/486

## version 1.1.0

**Published:** [2026-07-01](https://github.com/k-nuth/kth/releases/tag/v1.1.0)

### What's Changed
* chore(conan): default embed_utxo_bloom to False by @fpelliccioni in https://github.com/k-nuth/kth/pull/365
* ci: bump pinned action versions (pass 1 of #367) by @fpelliccioni in https://github.com/k-nuth/kth/pull/376
* ci: bump Linux toolchain to GCC 16 by @fpelliccioni in https://github.com/k-nuth/kth/pull/379
* ci: pin runners to specific versions + bump macOS to apple-clang 21 by @fpelliccioni in https://github.com/k-nuth/kth/pull/380
* feat(ci): publish node Docker image to GHCR on release by @CyberAshven in https://github.com/k-nuth/kth/pull/378
* fix(node/sync): trigger SLOW block sync after FAST SYNC COMPLETE by @fpelliccioni in https://github.com/k-nuth/kth/pull/382
* ci: cut wall-clock by gating builds on deps + stabilizing ccache keys by @fpelliccioni in https://github.com/k-nuth/kth/pull/395
* ci: run UBSan-only advisory sanitizer on PRs, full ASan+UBSan on push by @fpelliccioni in https://github.com/k-nuth/kth/pull/396
* ci: skip sanitizer entirely on PRs; run only on push to master by @fpelliccioni in https://github.com/k-nuth/kth/pull/397
* ci: apply ccache path-agnostic env to Linux Build step by @fpelliccioni in https://github.com/k-nuth/kth/pull/398
* release: 1.1.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/399

### New Contributors

* @CyberAshven made their first contribution in https://github.com/k-nuth/kth/pull/378

## version 1.0.0

**Published:** [2026-06-18](https://github.com/k-nuth/kth/releases/tag/v1.0.0)

### What's Changed
* feat: v1.0 — coroutine networking, UTXO-Z storage, fast full IBD by @fpelliccioni in https://github.com/k-nuth/kth/pull/151
* docs: announce v1.x on master and v0.x maintenance branch by @fpelliccioni in https://github.com/k-nuth/kth/pull/361
* release: 1.0.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/362

## version 0.85.0

**Published:** [2026-06-16](https://github.com/k-nuth/kth/releases/tag/v0.85.0)

### What's Changed
* chore(deps): bump third-party libs to latest CCI by @fpelliccioni in https://github.com/k-nuth/kth/pull/354
* release: 0.85.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/355

## version 0.84.0

**Published:** [2026-06-16](https://github.com/k-nuth/kth/releases/tag/v0.84.0)

### What's Changed
* ci: temporarily disable kth_readme_*_runtime tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/343
* ci: split Linux into Build & Test + Sanitizers; fix ccache hit rate on macOS by @fpelliccioni in https://github.com/k-nuth/kth/pull/344
* consensus(bch): switch Leibniz (2026-May) to height-based activation by @fpelliccioni in https://github.com/k-nuth/kth/pull/346
* test(domain): cover chain_state activation MTP gate by @fpelliccioni in https://github.com/k-nuth/kth/pull/345
* ci: stop death-test core dumps from wedging the runner, split tests per binary by @fpelliccioni in https://github.com/k-nuth/kth/pull/347
* fix(c-api): plug ASan-detected leaks in kth_capi_test by @fpelliccioni in https://github.com/k-nuth/kth/pull/349
* ci(macos): chase ccache hit rate + add gate and ccache log artifact by @fpelliccioni in https://github.com/k-nuth/kth/pull/348
* ci: pin all third-party actions to full-length commit SHAs by @fpelliccioni in https://github.com/k-nuth/kth/pull/350
* ci: fix Conan cache path (Conan 2.x lives in ~/.conan2, not ~/.conan/data) by @fpelliccioni in https://github.com/k-nuth/kth/pull/351
* ci: make Setup Conan idempotent against a pre-populated ~/.conan2 by @fpelliccioni in https://github.com/k-nuth/kth/pull/352
* release: 0.84.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/353

## version 0.83.0

**Published:** [2026-05-16](https://github.com/k-nuth/kth/releases/tag/v0.83.0)

### What's Changed
* feat(c-api): add cashtoken_minting bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/300
* feat(c-api): expose script_execution_context + program::context() by @fpelliccioni in https://github.com/k-nuth/kth/pull/301
* feat(c-api): expose number, big_number, data_stack handles + tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/302
* feat(c-api): expose program::pop_number / top_number (+big variants) by @fpelliccioni in https://github.com/k-nuth/kth/pull/303
* feat(c-api): expose pop_binary / pop_ternary / pop(count) by @fpelliccioni in https://github.com/k-nuth/kth/pull/304
* feat(c-api): expose output_point::null() coinbase sentinel by @fpelliccioni in https://github.com/k-nuth/kth/pull/305
* feat(c-api): expose operator+ / - / * on number and big_number by @fpelliccioni in https://github.com/k-nuth/kth/pull/306
* feat(c-api): expose BIP137 wallet::message module + tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/307
* feat(c-api): expose stealth_address (BIP63) + bitcoin_uri (BIP21) + tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/308
* ci(coverage): drop -O0, stabilise ccache, tighten gcovr scope by @fpelliccioni in https://github.com/k-nuth/kth/pull/309
* feat(c-api): expose BIP39 mnemonic create / validate + language factories by @fpelliccioni in https://github.com/k-nuth/kth/pull/310
* feat(c-api): expose BIP38 ek_private / ek_public / ek_token + tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/311
* feat(c-api): expose wallet::coin_selection (BCH CashTokens UTXO picker) by @fpelliccioni in https://github.com/k-nuth/kth/pull/312
* feat(c-api): expose BIP38 create_key_pair free function by @fpelliccioni in https://github.com/k-nuth/kth/pull/313
* feat(c-api): expose stealth_receiver + stealth_sender (BIP63) by @fpelliccioni in https://github.com/k-nuth/kth/pull/314
* ci(coverage): replace gcovr --jobs with -j (8.x compat) by @fpelliccioni in https://github.com/k-nuth/kth/pull/316
* feat(c-api): expose wallet::cashaddr encode/decode by @fpelliccioni in https://github.com/k-nuth/kth/pull/315
* ci: bump actions/cache to v5 + fix coverage cache hit rate + split restore/save by @fpelliccioni in https://github.com/k-nuth/kth/pull/317
* docs: add DeepWiki badge to README header by @fpelliccioni in https://github.com/k-nuth/kth/pull/319
* chore: remove build-create/ from tracking + ignore future runs by @fpelliccioni in https://github.com/k-nuth/kth/pull/320
* feat(c-api): expose wallet::create_tx_template + create_token_split_tx_template by @fpelliccioni in https://github.com/k-nuth/kth/pull/318
* docs: README overhaul + extract version history by @fpelliccioni in https://github.com/k-nuth/kth/pull/321
* docs: README follow-up — drop kth.cash/docs, fix table rendering, tweak examples by @fpelliccioni in https://github.com/k-nuth/kth/pull/322
* docs: drop the redundant "No config.cfg file required" wording by @fpelliccioni in https://github.com/k-nuth/kth/pull/323
* docs: switch the C-API example to the async surface by @fpelliccioni in https://github.com/k-nuth/kth/pull/324
* test: build + run README C++ and C snippets in CI by @fpelliccioni in https://github.com/k-nuth/kth/pull/325
* test(c-api): fix invalid CashAddr literal in create_tx_template test by @fpelliccioni in https://github.com/k-nuth/kth/pull/326
* refactor(c-api): bring coin_selection bindings under the unified wallet shape by @fpelliccioni in https://github.com/k-nuth/kth/pull/328
* fix(c-api): make C → C++ enum conversion safe against out-of-range integers by @fpelliccioni in https://github.com/k-nuth/kth/pull/330
* ci: serialize full-node smoke tests + cap ctest parallelism by @fpelliccioni in https://github.com/k-nuth/kth/pull/331
* ci(coverage): make the job advisory + switch to lcov by @fpelliccioni in https://github.com/k-nuth/kth/pull/329
* fix(wallet): payment_address accessors return sentinels for 32-byte hashes by @fpelliccioni in https://github.com/k-nuth/kth/pull/332
* chore: drop leaked personal config + stale sample cfg files by @fpelliccioni in https://github.com/k-nuth/kth/pull/336
* ci: run ctest serially in the Sanitizers job to stop the runner OOM by @fpelliccioni in https://github.com/k-nuth/kth/pull/337
* feat(c-api): expose chain::abla — BCH block-size limit calculator by @fpelliccioni in https://github.com/k-nuth/kth/pull/333
* fix(domain): tolerate trailing bytes in version message for forward compat by @fpelliccioni in https://github.com/k-nuth/kth/pull/338
* fix(domain): activate new feature bits for MTP-gated upgrades in chain_state by @fpelliccioni in https://github.com/k-nuth/kth/pull/340
* release: 0.83.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/341

## version 0.82.0

**Published:** [2026-04-23](https://github.com/k-nuth/kth/releases/tag/v0.82.0)

### What's Changed
* test(c-api): add debug_snapshot C-API test coverage by @fpelliccioni in https://github.com/k-nuth/kth/pull/294
* feat(wallet): add cashtoken_minting API by @fpelliccioni in https://github.com/k-nuth/kth/pull/288
* fix(wallet): harden cashtoken_minting input validation by @fpelliccioni in https://github.com/k-nuth/kth/pull/296
* refactor(domain): metrics cleanup + kth-native VM_LIMITS_STANDARD flag by @fpelliccioni in https://github.com/k-nuth/kth/pull/297
* feat(c-api): expose vm::metrics binding + tests + vm_limits_standard flag by @fpelliccioni in https://github.com/k-nuth/kth/pull/298
* release: 0.82.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/299

## version 0.81.1

**Published:** [2026-04-22](https://github.com/k-nuth/kth/releases/tag/v0.81.1)

### What's Changed
* fix(c-api): fill in missing vm + bool_list headers in kth/capi.h aggregator by @fpelliccioni in https://github.com/k-nuth/kth/pull/290
* release: 0.81.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/291

## version 0.81.0

**Published:** [2026-04-22](https://github.com/k-nuth/kth/releases/tag/v0.81.0)

### What's Changed
* refactor(c-api): value_struct params by const* in the safe variant by @fpelliccioni in https://github.com/k-nuth/kth/pull/285
* fix(c-api): declare explicit_bzero prototype to bypass feature-test gating by @fpelliccioni in https://github.com/k-nuth/kth/pull/287
* release: 0.81.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/289

## version 0.80.1

**Published:** [2026-04-21](https://github.com/k-nuth/kth/releases/tag/v0.80.1)

### What's Changed
* fix(domain): align double_spend_proof version parameter with sibling message classes by @fpelliccioni in https://github.com/k-nuth/kth/pull/283
* release: 0.80.1 by @fpelliccioni in https://github.com/k-nuth/kth/pull/284

## version 0.80.0

**Published:** [2026-04-21](https://github.com/k-nuth/kth/releases/tag/v0.80.0)

### What's Changed
* refactor(c-api): unify and harden binary bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/232
* refactor(c-api): unify and harden chain/get_blocks bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/234
* refactor(c-api): unify and harden chain/get_headers bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/236
* refactor(c-api): unify and harden chain/{merkle,compact}_block bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/237
* chore(c-api): remove dead raw_output and transaction_functions scaffolding by @fpelliccioni in https://github.com/k-nuth/kth/pull/238
* chore(c-api): refresh generated headers with richer lifetime docs by @fpelliccioni in https://github.com/k-nuth/kth/pull/239
* refactor: replace cashaddr global prefix with constexpr network mapping by @fpelliccioni in https://github.com/k-nuth/kth/pull/240
* refactor(c-api): unify and harden wallet/payment_address bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/241
* refactor(c-api): unify and harden ec_public, ec_private, and operation bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/245
* refactor: move BIP-specific wallet classes from infrastructure to domain by @fpelliccioni in https://github.com/k-nuth/kth/pull/249
* refactor(c-api): unify and harden wallet/hd_public and hd_private bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/250
* ci: cancel redundant workflow runs on PR updates by @fpelliccioni in https://github.com/k-nuth/kth/pull/252
* refactor(c-api): unify and harden history_compact and stealth_compact bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/253
* refactor(c-api): unify and harden chain/double_spend_proof bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/254
* refactor(c-api): harden constructors and modernize wallet/ec_public by @fpelliccioni in https://github.com/k-nuth/kth/pull/255
* refactor(c-api): collapse factory pattern via make_leaked helpers by @fpelliccioni in https://github.com/k-nuth/kth/pull/258
* refactor(c-api): nullable contract for empty-as-failure list factories by @fpelliccioni in https://github.com/k-nuth/kth/pull/259
* refactor(c-api): unify and harden chain/token_data bindings + cleanup by @fpelliccioni in https://github.com/k-nuth/kth/pull/260
* refactor(c-api): migrate wallet_data binding; rename wallet::create by @fpelliccioni in https://github.com/k-nuth/kth/pull/261
* refactor(c-api): migrate utxo binding; drop flattened token accessors by @fpelliccioni in https://github.com/k-nuth/kth/pull/263
* refactor(c-api): replace per-type opaque-handle converters with cpp_ref<T> by @fpelliccioni in https://github.com/k-nuth/kth/pull/264
* refactor(c-api): migrate vm::program binding; forward rvalue-ref params properly by @fpelliccioni in https://github.com/k-nuth/kth/pull/265
* refactor(c-api): cleanup helpers + file-local cpp_t alias by @fpelliccioni in https://github.com/k-nuth/kth/pull/267
* refactor(c-api): regenerate 5 standalone enum headers via unified generator by @fpelliccioni in https://github.com/k-nuth/kth/pull/268
* refactor(c-api): move opcode helpers to opcode.h; regen sighash_algorithm.h via generator by @fpelliccioni in https://github.com/k-nuth/kth/pull/269
* refactor(c-api): extract primitives.h enums into their own headers by @fpelliccioni in https://github.com/k-nuth/kth/pull/270
* refactor(domain): reshape interpreter run and debug around op_result + debug_snapshot by @fpelliccioni in https://github.com/k-nuth/kth/pull/271
* test(blockchain): run/debug_run parity checks in vmlimits suite by @fpelliccioni in https://github.com/k-nuth/kth/pull/273
* refactor(domain): replace set_jump_register address lookup with PC by @fpelliccioni in https://github.com/k-nuth/kth/pull/274
* feat(c-api): interpreter + debug_snapshot bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/275
* refactor(c-api): split primitives.h into handles.h + callbacks.h by @fpelliccioni in https://github.com/k-nuth/kth/pull/276
* refactor(domain): move script_pattern to domain + rename pay_* to pay_to_* by @fpelliccioni in https://github.com/k-nuth/kth/pull/277
* feat(domain): add pay_to_script (P2S) pattern for BCH 2026-May leibniz by @fpelliccioni in https://github.com/k-nuth/kth/pull/278
* chore(c-api): drop dead macro / wrapper comments by @fpelliccioni in https://github.com/k-nuth/kth/pull/279
* refactor(c-api): sync binding surface with current library policy by @fpelliccioni in https://github.com/k-nuth/kth/pull/280
* fix(c-api): migrate test to output_pattern_simple after rename by @fpelliccioni in https://github.com/k-nuth/kth/pull/281
* release: 0.80.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/282

## version 0.79.0

**Published:** [2026-04-10](https://github.com/k-nuth/kth/releases/tag/v0.79.0)

### What's Changed
* refactor(c-api): unify and harden chain/header bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/216
* refactor(c-api): unify and harden chain/point bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/217
* refactor(c-api): unify and harden chain/output_point bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/218
* refactor(c-api): unify and harden chain/script bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/219
* refactor(c-api): unify and harden chain/output bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/220
* refactor(c-api): unify and harden chain/input bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/221
* refactor(c-api): unify and harden chain/transaction bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/222
* refactor(c-api): unify and harden chain/block bindings by @fpelliccioni in https://github.com/k-nuth/kth/pull/223
* refactor(c-api): regenerate chain list bindings from generator by @fpelliccioni in https://github.com/k-nuth/kth/pull/224
* refactor(c-api): generate value-type lists and remove legacy typedefs by @fpelliccioni in https://github.com/k-nuth/kth/pull/225
* chore: cleanup for 0.79.0 release by @fpelliccioni in https://github.com/k-nuth/kth/pull/226
* release: 0.79.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/227

## version 0.78.0

**Published:** [2026-04-05](https://github.com/k-nuth/kth/releases/tag/v0.78.0)

### What's Changed
* chore: remove deprecated/backup files and add build scripts by @fpelliccioni in https://github.com/k-nuth/kth/pull/197
* fix: always assign gmp to secp256k1 component requires by @fpelliccioni in https://github.com/k-nuth/kth/pull/199
* fix: skip march_strategy on non-x86_64 architectures by @fpelliccioni in https://github.com/k-nuth/kth/pull/202
* feat: add coin_selection module with token-aware UTXO selection by @fpelliccioni in https://github.com/k-nuth/kth/pull/201
* fix: avoid static initialization of payment_address in tests by @fpelliccioni in https://github.com/k-nuth/kth/pull/211
* feat: add wallet utilities and C-API improvements by @fpelliccioni in https://github.com/k-nuth/kth/pull/200
* ci: add ccache to build workflows by @fpelliccioni in https://github.com/k-nuth/kth/pull/212
* feat: upgrade Emscripten toolchain from emsdk 3.1.73 to 5.0.3 by @fpelliccioni in https://github.com/k-nuth/kth/pull/213
* release: 0.78.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/214

## version 0.77.0

**Published:** [2026-03-19](https://github.com/k-nuth/kth/releases/tag/v0.77.0)

### What's Changed
* fix: generate version.hpp during release by @fpelliccioni in https://github.com/k-nuth/kth/pull/189
* ci: add code coverage with Codecov by @fpelliccioni in https://github.com/k-nuth/kth/pull/191
* fix: pass height instead of forks bitmask to populate_pooled by @fpelliccioni in https://github.com/k-nuth/kth/pull/192
* feat: VM interpreter refactoring and BCHN script test integration by @fpelliccioni in https://github.com/k-nuth/kth/pull/188
* fix: increase default db_max_size for block-indexed mode to 400 GiB by @fpelliccioni in https://github.com/k-nuth/kth/pull/195
* release: 0.77.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/196

## version 0.76.0

**Published:** [2026-03-05](https://github.com/k-nuth/kth/releases/tag/v0.76.0)

### What's Changed
* style: prefer function-style casts over static_cast for simple types by @fpelliccioni in https://github.com/k-nuth/kth/pull/166
* fix: resolve vexing parse warning in benchmarks by @fpelliccioni in https://github.com/k-nuth/kth/pull/170
* fix: use portable shebangs in shell scripts by @fpelliccioni in https://github.com/k-nuth/kth/pull/171
* fix: add diagnostic logging for secp256k1 gen_context by @fpelliccioni in https://github.com/k-nuth/kth/pull/172
* feat: implement May 2026 network upgrade by @fpelliccioni in https://github.com/k-nuth/kth/pull/186
* release: 0.76.0 by @fpelliccioni in https://github.com/k-nuth/kth/pull/187

## version 0.75.0

**Published:** [2026-01-04](https://github.com/k-nuth/kth/releases/tag/v0.75.0)

### What's Changed
* bench: experimental block_index_store implementations by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/150
* feature: add new byte_reader functions for optimized deserialization by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/149
* refactor: centralize version management in domain module by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/153
* perf(merkle): optimize merkle root with Bitcoin Core SHA256 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/159
* chore(deps): update boost to 1.90.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/160
* release: 0.75.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/161

## version 0.74.0

**Published:** [2025-12-02](https://github.com/k-nuth/kth/releases/tag/v0.74.0)

### What's Changed
* fix: update BCH network seeds by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/122
* refactor: modernize base encoding API with std::expected by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/123
* refactor: adapt domain module to new base encoding API by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/124
* test: update infrastructure tests for new base encoding API by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/125
* test: update domain tests for new base encoding API by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/126
* test: update remaining modules for new base encoding API by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/127
* refactor: add _hash UDL and migrate from hash_literal() by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/128
* test: add compile-time validation tests for UDL operators by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/129
* test: improve transaction tests and add point::null() factory by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/130
* cleanup: remove dead test_new references and unused includes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/131
* refactor: remove istream_reader in favor of byte_reader by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/132
* cleanup: remove dead container_source.hpp includes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/133
* cleanup: remove unused container_source.hpp by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/134
* feature: enable network tests by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/135
* refactor: modernize endian functions using C++23 features by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/136
* refactor: rename data_slice to byte_span by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/137
* refactor: apply east const style by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/138
* release: 0.74.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/139

## version 0.73.0

**Published:** [2025-11-24](https://github.com/k-nuth/kth/releases/tag/v0.73.0)

### What's Changed
* chore: remove temporary release notes backup file by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/109
* refactor: convert public-first classes to structs by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/110
* refactor: replace std::cout/cerr with std::print/println (C++23) by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/111
* refactor: replace fmt::print with std::println by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/112
* refactor: simplify logging to spdlog-only by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/113
* refactor: replace std::cout with std::print/std::println by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/114
* refactor: migrate to Boost 1.89.0 with ASIO breaking changes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/115
* refactor: modernize string parameters to use std::string_view by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/85
* refactor: apply Rule of Zero to config classes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/86
* refactor: modernize binary class with C++20/23 features by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/87
* refactor: replace custom array_slice with std::span by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/88
* fix: update network macros to use std::bind_front by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/116
* refactor: simplify network binding macros by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/117
* chore: add rebuild.sh and optimize build.sh for incremental builds by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/119
* fix: enable WebAssembly builds for all branches by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/118
* fix: revert to std::bind to support placeholders by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/120
* perf: optimize base encoding with SIMD and fix WebAssembly builds by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/89
* refactor: migrate from nonstd::expected to std::expected (C++23) by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/90
* release: 0.73.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/121

## version 0.72.0

**Published:** [2025-11-21](https://github.com/k-nuth/kth/releases/tag/v0.72.0)

### What's Changed
* fix: eliminate circular dependency in executor.hpp by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/105
* fix: use fmt library directly instead of spdlog bundled version by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/106
* refactor: standardize and fix API macros system by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/107
* release: 0.72.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/108

## version 0.71.0

**Published:** [2025-11-12](https://github.com/k-nuth/kth/releases/tag/v0.71.0)

### What's Changed
* feat: add automated Conan dependency update checker by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/79
* chore: update Catch2 from 3.9.0 to 3.11.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/80
* chore: update CTRE from 3.8.1 to 3.10.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/81
* chore: update expected-lite from 0.8.0 to 0.9.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/82
* chore: update fmt to 12.0.0 and spdlog to 1.16.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/83
* chore: update OpenSSL from 3.4.1 to 3.6.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/84
* fix: YAML syntax error in GitHub Actions workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/91
* ci: add WebAssembly build workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/92
* ci: update compiler versions to GCC 15 and apple-clang 17 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/93
* fix: detect and handle tool_requires vs requires in dependency builds by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/94
* improve: enhance release script with validation and WASM lockfile support by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/95
* fix: improve release scripts and remove conan graph explain by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/97
* fix: add required os field to empty matrix configuration by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/98
* release: 0.71.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/99

## version 0.70.0

**Published:** [2025-07-31](https://github.com/k-nuth/kth/releases/tag/v0.70.0)

### What's Changed
* refactor: replace deprecated create_old function with byte_reader pat… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/35
* feat: add GLOBAL_BUILD option to CMake configuration by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/38
* feat: update secp256k1 configuration by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/39
* feat: reorganize build scripts into scripts/ directory by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/36
* feat: add Emscripten (WebAssembly) support by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/37
* refactor: Conan package to expose multiple CMake targets by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/40
* fix: C-API operation mutable by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/41
* cleanup: secp256k1 cmake quiet by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/42
* feat(build): enable tests by default in CMake and Conan for all major… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/47
* doc: update README and add BUILD_WITH_TESTS documentation by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/43
* feat(ci): enable and run tests by default in all CI workflows by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/44
* chore(scripts): update build scripts, add test runner, remove obsolet… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/45
* feat(tests): update and refactor test files for new test-enabled buil… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/46
* chore: remove doctest add catch2 lock by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/48
* chore: update copyright year to 2025 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/49
* feat: Update secp256k1 from Bitcoin Cash Node with enhanced cryptographic modules by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/50
* chore: general cleanup and code organization by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/51
* feat: refactor transaction verification logic and utxo selection by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/53
* chore: temporary adjustments in validation flow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/54
* fix: add gmp dependency reference to consensus component in conanfile by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/56
* fix: integrate unit tests into build workflows and remove duplicate test job by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/58
* feat: add clang-format static checks to CI workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/59
* fix: add missing conan profiles to unit test steps by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/60
* ci: add SKIP_CLANG_FORMAT flag to temporarily disable formatting checks by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/62
* feat: add cppcheck static analysis to CI workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/64
* feat: add IWYU (Include What You Use) analysis to CI workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/65
* feat: add local sanitizer testing script by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/66
* fix: resolve GitHub Actions env context error in workflow calls by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/67
* fix: resolve sanitizer conflicts between AddressSanitizer and ThreadS… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/68
* feat: add local sanitizer build script based on build.sh by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/69
* release: 0.69.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/71
* fix: restore script_basis constructor behavior to use valid state ins… by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/72

## version 0.68.1

**Published:** [2025-06-30](https://github.com/k-nuth/kth/releases/tag/v0.68.1)

### What's Changed
* chore: remove redundant update-readme-versions workflow by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/31
* cleanup: remove deprecated use_libmdbx options from all modules by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/33
* fix: improve Emscripten support and spdlog configuration by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/32
* release: 0.68.1 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/34

## version 0.68.0

**Published:** [2025-06-29](https://github.com/k-nuth/kth/releases/tag/v0.68.0)

### What's Changed
* feat: adding github actions scripts by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/1
* feat: GhA dev publishes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/4
* feat: files and dir reorganization by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/2
* feat: GhA dev publishes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/5
* feat: build deps on GhA by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/6
* fix: repo name by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/7
* Release 0.68.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/8
* feat: release script improvement by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/9
* feat: release script improvement by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/10
* feat: release script improvement by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/11
* feat: readme adjustments by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/12
* feat: license by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/13
* feat: readme improvements by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/14
* feat: readme improvements by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/15
* feat: upgrade C++ standard to C++23 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/16
* chore: improve GitHub Actions CI pipeline by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/17
* chore: improve release process automation by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/18
* feat: automated release notes sync from GitHub Releases by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/19
* feat: intelligent multi-repo release notes backfill tool by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/20
* docs: backfill missing release notes (v0.47.0 to v0.58.0) by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/21
* feat: Update release notes with mono-repo transition explanation by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/22
* fix: Update Conan profiles to C++23 standard by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/23
* fix: Update conancenter URL to center2.conan.io by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/24
* release: 0.68.0 by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/25
* fix: enable Conan package upload for release/hotfix PRs by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/26
* feat: improve release script with cleanup and fixes by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/27
* docs: add comprehensive version history and repository transition guide by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/28
* docs: revert incorrect v0.68.0 release notes for regeneration by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/30
* feat: fix release notes references to use final tags by @fpelliccioni in https://github.com/k-nuth/kth-mono/pull/29

## Versioning History Note (v0.59.0 - v0.67.0)

Before `0.68.0`, components had independent release cycles. The `node` and
`node-exe` series reached `0.58.0`, while the C API used versions `0.59.0` through
`0.67.0`. Those are C API versions, not missing monorepo releases.

Unified releases began with `0.68.0` after the move to the monorepo in June 2025.
The earlier C API publications are listed here once, with links to their own notes.

| C API version | Published (UTC) |
|---------------|-----------------|
| [v0.67.0](https://github.com/k-nuth/c-api/releases/tag/v0.67.0) | 2025-06-10 |
| [v0.66.0](https://github.com/k-nuth/c-api/releases/tag/v0.66.0) | 2025-05-16 |
| [v0.65.0](https://github.com/k-nuth/c-api/releases/tag/v0.65.0) | 2025-05-12 |
| [v0.64.0](https://github.com/k-nuth/c-api/releases/tag/v0.64.0) | 2025-05-05 |
| [v0.63.0](https://github.com/k-nuth/c-api/releases/tag/v0.63.0) | 2025-05-01 |
| [v0.62.0](https://github.com/k-nuth/c-api/releases/tag/v0.62.0) | 2025-04-16 |
| [v0.61.0](https://github.com/k-nuth/c-api/releases/tag/v0.61.0) | 2025-02-02 |
| [v0.60.0](https://github.com/k-nuth/c-api/releases/tag/v0.60.0) | 2025-01-10 |
| [v0.59.0](https://github.com/k-nuth/c-api/releases/tag/v0.59.0) | 2024-12-31 |

## version 0.57.0

**Published:** [2025-05-16](https://github.com/k-nuth/node-exe/releases/tag/v0.57.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.57.0](https://github.com/k-nuth/node-exe/releases/tag/v0.57.0).

- **C++ Library:** [v0.57.0](https://github.com/k-nuth/node/releases/tag/v0.57.0).

- **C API:** [v0.66.0](https://github.com/k-nuth/c-api/releases/tag/v0.66.0).

## version 0.56.0

**Published:** [2025-05-12](https://github.com/k-nuth/node-exe/releases/tag/v0.56.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.56.0](https://github.com/k-nuth/node-exe/releases/tag/v0.56.0).

- **C++ Library:** [v0.56.0](https://github.com/k-nuth/node/releases/tag/v0.56.0).

- **C API:** [v0.65.0](https://github.com/k-nuth/c-api/releases/tag/v0.65.0).

## version 0.55.0

**Published:** [2025-05-05](https://github.com/k-nuth/node-exe/releases/tag/v0.55.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.55.0](https://github.com/k-nuth/node-exe/releases/tag/v0.55.0).

**C++ Library (v0.55.0):**
Changes:
* feat: better logs by @fpelliccioni in https://github.com/k-nuth/node/pull/38
* fix: logging by @fpelliccioni in https://github.com/k-nuth/node/pull/39

- **C API:** [v0.64.0](https://github.com/k-nuth/c-api/releases/tag/v0.64.0).

## version 0.54.0

**Published:** [2025-05-01](https://github.com/k-nuth/node-exe/releases/tag/v0.54.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.54.0](https://github.com/k-nuth/node-exe/releases/tag/v0.54.0).

**C++ Library (v0.54.0):**
Changes:
* feat: refactor domain objects deserialization by @fpelliccioni in https://github.com/k-nuth/node/pull/37

**C API (v0.63.0):**
Changes:
* feat: refactor domain objects deserialization by @fpelliccioni in https://github.com/k-nuth/c-api/pull/29

## version 0.53.0

**Published:** [2025-04-16](https://github.com/k-nuth/node-exe/releases/tag/v0.53.0)

This release includes the following features and fixes:

**Node Executable (v0.53.0):**
Changes:
* feat: use ubuntu 24.04 in node-exe by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/20

**C++ Library (v0.53.0):**
Changes:
* feat: use ubuntu 24.04 in node by @fpelliccioni in https://github.com/k-nuth/node/pull/36

**C API (v0.62.0):**
Changes:
* feat: VM improvements by @fpelliccioni in https://github.com/k-nuth/c-api/pull/49
* feat: use ubuntu 24.04 in c-api by @fpelliccioni in https://github.com/k-nuth/c-api/pull/50

## version 0.52.0

**Published:** [2025-02-02](https://github.com/k-nuth/node-exe/releases/tag/v0.52.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.52.0](https://github.com/k-nuth/node-exe/releases/tag/v0.52.0).

**C++ Library (v0.52.0):**
Changes:
* feat: vm improvements by @fpelliccioni in https://github.com/k-nuth/node/pull/35

**C API (v0.61.0):**
Changes:
* feat: partial restore of knuth vm by @fpelliccioni in https://github.com/k-nuth/c-api/pull/47
* feat: vm improvements by @fpelliccioni in https://github.com/k-nuth/c-api/pull/48

## version 0.51.0

**Published:** [2025-01-10](https://github.com/k-nuth/node-exe/releases/tag/v0.51.0)

This release includes the following features and fixes:

**Node Executable (v0.51.0):**
Changes:
* feat: use executor info by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/19

**C++ Library (v0.51.0):**
Changes:
* feat: report all blocks by @fpelliccioni in https://github.com/k-nuth/node/pull/34

- **C API:** [v0.60.0](https://github.com/k-nuth/c-api/releases/tag/v0.60.0).

## version 0.50.0

**Published:** [2024-12-16](https://github.com/k-nuth/node-exe/releases/tag/v0.50.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.50.0](https://github.com/k-nuth/node-exe/releases/tag/v0.50.0).

**C++ Library (v0.50.0):**
Changes:
* feat: build information extended by @fpelliccioni in https://github.com/k-nuth/node/pull/33

**C API (v0.56.0):**
Changes:
* feat: build info improved by @fpelliccioni in https://github.com/k-nuth/c-api/pull/41

**C API (v0.55.0):**
Changes:
* feat: build info extended by @fpelliccioni in https://github.com/k-nuth/c-api/pull/39
* fix: compiler warning about sprintf by @fpelliccioni in https://github.com/k-nuth/c-api/pull/40

## version 0.49.0

**Published:** [2024-11-24](https://github.com/k-nuth/node-exe/releases/tag/v0.49.0)

This release includes the following features and fixes:

- **Node Executable:** [v0.49.0](https://github.com/k-nuth/node-exe/releases/tag/v0.49.0).

- **C++ Library:** [v0.49.0](https://github.com/k-nuth/node/releases/tag/v0.49.0).

- **C API:** [v0.52.0](https://github.com/k-nuth/c-api/releases/tag/v0.52.0).

## version 0.48.0

**Published:** [2024-11-23](https://github.com/k-nuth/node-exe/releases/tag/v0.48.0)

This release includes the following features and fixes:

**Node Executable (v0.48.0):**
Changes:
* feat: replace conan center url in node-exe by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/18

**C++ Library (v0.48.0):**
Changes:
* feat: replace conan center url in node by @fpelliccioni in https://github.com/k-nuth/node/pull/32

**C API (v0.51.0):**
Changes:
* feat: replace conan center url in c-api by @fpelliccioni in https://github.com/k-nuth/c-api/pull/34

## version 0.47.0

**Published:** [2024-11-22](https://github.com/k-nuth/node-exe/releases/tag/v0.47.0)

This release includes the following features and fixes:

**Node Executable (v0.47.0):**
Changes:
* feat: c++23 support by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/13
* doc: c++23 support by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/14
* feat: build system improvements by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/15
* feat: copyright 2024 in node-exe by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/16
* feat: support c++23 features in node-exe by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/17

**C++ Library (v0.47.0):**
Changes:
* feat: c++23 support by @fpelliccioni in https://github.com/k-nuth/node/pull/26
* doc: c++23 support by @fpelliccioni in https://github.com/k-nuth/node/pull/27
* feat: build system improvements by @fpelliccioni in https://github.com/k-nuth/node/pull/29
* feat: copyright 2024 in node by @fpelliccioni in https://github.com/k-nuth/node/pull/30
* feat: support c++23 features in node by @fpelliccioni in https://github.com/k-nuth/node/pull/31

**C API (v0.50.0):**
Changes:
* feat: c++23 support by @fpelliccioni in https://github.com/k-nuth/c-api/pull/28
* feat: build system improvements by @fpelliccioni in https://github.com/k-nuth/c-api/pull/30
* feat: support c++23 features in c-api by @fpelliccioni in https://github.com/k-nuth/c-api/pull/33

## version 0.46.0

**Published:** [2024-10-10](https://github.com/k-nuth/node-exe/releases/tag/v0.46.0)

This release includes the following features and fixes:

* performance: Improved transaction validation and block synchronization performance, leading to a more efficient node operation and faster sync times.
* Uses [C++ API v0.46.0](https://github.com/k-nuth/node/releases/tag/v0.46.0).

## version 0.45.0

**Published:** [2024-09-06](https://github.com/k-nuth/node-exe/releases/tag/v0.45.0)

This release includes the following features and fixes:

* feat: upgrade dependencies by @fpelliccioni in #12
* Uses [C++ API v0.45.0](https://github.com/k-nuth/node/releases/tag/v0.45.0).

## version 0.44.0

**Published:** [2024-05-27](https://github.com/k-nuth/node-exe/releases/tag/v0.44.0)

This release includes the following features and fixes:

* fix DB initialization by @fpelliccioni in https://github.com/k-nuth/database/pull/21
* Uses [C++ API v0.44.0](https://github.com/k-nuth/node/releases/tag/v0.44.0).

## version 0.43.0

**Published:** [2024-05-21](https://github.com/k-nuth/node-exe/releases/tag/v0.43.0)

This release includes the following features and fixes:

* Post upgrade 2024 changes by @fpelliccioni in https://github.com/k-nuth/node/pull/24
* Bump dependencies by @fpelliccioni in https://github.com/k-nuth/node/pull/23
* Uses [C++ API v0.43.0](https://github.com/k-nuth/node/releases/tag/v0.43.0).

## version 0.42.0

**Published:** [2024-02-03](https://github.com/k-nuth/node-exe/releases/tag/v0.42.0)

This release includes the following features and fixes:

* Implementing ABLA for 2024-May by @fpelliccioni in https://github.com/k-nuth/blockchain/pull/21
* bump dependencies by @fpelliccioni in https://github.com/k-nuth/node/pull/22
* Uses [C++ API v0.42.0](https://github.com/k-nuth/node/releases/tag/v0.42.0).

## version 0.41.0

**Published:** [2023-11-13](https://github.com/k-nuth/node-exe/releases/tag/v0.41.0)

This release includes the following features and fixes:

* WASM Pthread support by @fpelliccioni in https://github.com/k-nuth/infrastructure/pull/29
* Uses [C++ API v0.41.0](https://github.com/k-nuth/node/releases/tag/v0.41.0).

## version 0.40.0

**Published:** [2023-11-06](https://github.com/k-nuth/node-exe/releases/tag/v0.40.0)

This release includes the following features and fixes:

* Fixes linking issues in WASM compilation by @fpelliccioni in https://github.com/k-nuth/infrastructure/pull/28
* Uses [C++ API v0.40.0](https://github.com/k-nuth/node/releases/tag/v0.40.0).

## version 0.39.0

**Published:** [2023-11-03](https://github.com/k-nuth/node-exe/releases/tag/v0.39.0)

This release includes the following features and fixes:

* WebAssembly support.
* Minor fixes.
* Uses [C++ API v0.39.0](https://github.com/k-nuth/node/releases/tag/v0.39.0).

## version 0.38.0

**Published:** [2023-07-10](https://github.com/k-nuth/node-exe/releases/tag/v0.38.0)

This release includes the following features and fixes:

* Upgraded internal dependencies.
* Uses [C++ API v0.38.0](https://github.com/k-nuth/node/releases/tag/v0.38.0).

## version 0.37.0

**Published:** [2023-07-09](https://github.com/k-nuth/node-exe/releases/tag/v0.37.0)

This release includes the following features and fixes:

* Dynamic DB mode by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/11
* Uses [C++ API v0.37.0](https://github.com/k-nuth/node/releases/tag/v0.37.0).

## version 0.36.0

**Published:** [2023-06-14](https://github.com/k-nuth/node-exe/releases/tag/v0.36.0)

This release includes the following features and fixes:

* Upgraded external dependencies by @fpelliccioni in https://github.com/k-nuth/node/pull/17
* Fix CI/CD workflow by @fpelliccioni in https://github.com/k-nuth/node/pull/18
* Uses [C++ API v0.36.0](https://github.com/k-nuth/node/releases/tag/v0.36.0).

## version 0.35.0

**Published:** [2023-05-31](https://github.com/k-nuth/node-exe/releases/tag/v0.35.0)

This release includes the following features and fixes:

* dynamic GhA Matrix by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/8
* adapt cmake for global build by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/9
* Uses [C++ API v0.35.0](https://github.com/k-nuth/node/releases/tag/v0.35.0).

## version 0.34.0

**Published:** [2023-05-16](https://github.com/k-nuth/node-exe/releases/tag/v0.34.0)

This release includes the following features and fixes:

* Post update changes by @fpelliccioni in https://github.com/k-nuth/node/pull/12
* Update CI/CD workflow by @fpelliccioni in https://github.com/k-nuth/node-exe/pull/7 https://github.com/k-nuth/node/pull/11
* Uses [C++ API v0.34.0](https://github.com/k-nuth/node/releases/tag/v0.34.0).

## version 0.33.0

**Published:** [2023-04-11](https://github.com/k-nuth/node-exe/releases/tag/v0.33.0)

This release includes the following features and fixes:

- Use Conan Transitive Dependencies.
- Fix Database in Full mode.
- Improve CI/CD infrastructure.
- Uses [C++ API v0.33.0](https://github.com/k-nuth/node/releases/tag/v0.33.0).

## version 0.32.0

**Published:** [2023-03-29](https://github.com/k-nuth/node-exe/releases/tag/v0.32.0)

This release includes the following features and fixes:

- Support for the [May 15, 2023 Network Upgrade](https://upgradespecs.bitcoincashnode.org/2023-05-15-upgrade/). This release implements the following CHIPs:
    - [CHIP-2021-01 Restrict Transaction Version v1.0](https://gitlab.com/bitcoin.cash/chips/-/blob/3b0e5d55e1e139046794e850287b7acb795f4e66/CHIP-2021-01-Restrict%20Transaction%20Versions.md)
    - [CHIP-2021-01 Minimum Transaction Size v0.4](https://gitlab.com/bitcoin.cash/chips/-/blob/00e55fbfdaacf1436e455289086d9b4c6b3e7306/CHIP-2021-01-Allow%20Smaller%20Transactions.md)
    - [CHIP-2022-02 CashTokens v2.2.1](https://github.com/bitjson/cashtokens)
    - [CHIP-2022-05 P2SH32 v1.5.1](https://gitlab.com/0353F40E/p2sh32/-/blob/f58ecf835f58555c9087c53af25da92a0e74534c/CHIP-2022-05_Pay-to-Script-Hash-32_%28P2SH32%29_for_Bitcoin_Cash.md)

- Support for new `chipnet` test network (for pre-upgrade testing).
- Support for C++20.
- Full Conan V2 support was added.
- Complete refactoring of the continuous integration scripts.
- Keoken protocol was removed from the source code.
- Uses [C++ API v0.32.0](https://github.com/k-nuth/node/releases/tag/v0.32.0).
- Several external dependencies were updated.

## version 0.31.0

**Published:** [2022-11-04](https://github.com/k-nuth/node-exe/releases/tag/v0.31.0)

This release includes the following features and fixes:

- Infrastructure code bug fixed.
- Uses [C++ API v0.31.0](https://github.com/k-nuth/node/releases/tag/v0.31.0).

## version 0.30.0

**Published:** [2022-11-04](https://github.com/k-nuth/node-exe/releases/tag/v0.30.0)

This release includes the following features and fixes:

- Updated external dependencies.
- Several minor fixes.
- Uses [C++ API v0.30.0](https://github.com/k-nuth/node/releases/tag/v0.30.0).

## version 0.29.0

**Published:** [2022-09-23](https://github.com/k-nuth/node-exe/releases/tag/v0.29.0)

This release includes the following features and fixes:

- Fixes on `armv7` architecture.
- Uses [C++ API v0.29.0](https://github.com/k-nuth/node/releases/tag/v0.29.0).

## version 0.28.0

**Published:** [2022-09-23](https://github.com/k-nuth/node-exe/releases/tag/v0.28.0)

This release includes the following features and fixes:

- Fixes on Windows for Visual Studio 2019 and 2022.
- Uses [C++ API v0.28.0](https://github.com/k-nuth/node/releases/tag/v0.28.0).

## version 0.27.0

**Published:** [2022-09-23](https://github.com/k-nuth/node-exe/releases/tag/v0.27.0)

This release includes the following features and fixes:

- secp256k1 performance improvements backported.
- Some fixes to support for Visual Studio 2022 on Windows.
- Uses C++ API v0.27.0.

## version 0.26.0

**Published:** [2022-08-13](https://github.com/k-nuth/node-exe/releases/tag/v0.26.0)

This release includes the following features and fixes:

- Fixed compatibility between different versions of the C++ standard library.
- Support for Visual Studio (MSVC) was restored.
- Uses C++ API v0.26.0.

## version 0.25.0

**Published:** [2022-08-09](https://github.com/k-nuth/node-exe/releases/tag/v0.25.0)

This release includes the following features and fixes:

- Knuth's build system ([kthbuild](https://github.com/k-nuth/kthbuild)) has been completely rewritten.
For x86-64 systems (AMD, Intel, etc.) kthbuild now supports all five industry-defined [microarchitecture levels](https://en.wikipedia.org/wiki/X86-64#Microarchitecture_levels): x86-64-v0, x86-64-v1, x86-64-v2, x86-64-v3, and x86-64-v4
This version of node has been compiled using kthbuild v1.0.37.
We have chosen to distribute binaries compiled using the x86-64-v3 microarchitecture level.
However, if your platform does not support the x86-64-v3 microarchitecture level, kthbuild will automatically compile from source using your platform's specifications.
And if your platform is better than x86-64-v3, you can take advantage of your hardware by compiling node with `-o march_strategy=optimize`.
- Uses C++ API v0.25.0
- Support for Visual Studio (MSVC) has been temporarily discontinued.
- Some external dependencies were updated.

## version 0.24.0

**Published:** [2022-03-25](https://github.com/k-nuth/node-exe/releases/tag/v0.24.0)

This release includes the following features and fixes:

- Support for Visual Studio 2022 on Windows.
- Uses C++ API v0.24.0
- Several external dependencies were updated.

## version 0.23.0

**Published:** [2022-01-05](https://github.com/k-nuth/node-exe/releases/tag/v0.23.0)

This release includes the following features and fixes:

- Support for the [May 15, 2022 Network Upgrade](https://upgradespecs.bitcoincashnode.org/2022-05-15-upgrade/). This release implements the following two consensus CHIPs:
    - [CHIP-2021-03: Bigger Script Integers](https://gitlab.com/GeneralProtocols/research/chips/-/blob/master/CHIP-2021-02-Bigger-Script-Integers.md) increased precision for arithmetic operations.
    - [CHIP-2021-02: Native Introspection Opcodes](https://gitlab.com/GeneralProtocols/research/chips/-/blob/master/CHIP-2021-02-Add-Native-Introspection-Opcodes.md) enabling smart contracts to inspect the current transaction.
- Uses C++ API v0.23.0
- Several external dependencies were updated.

## version 0.22.0

**Published:** [2021-08-25](https://github.com/k-nuth/node-exe/releases/tag/v0.22.0)

This release includes the following features and fixes:

- Added experimental support for Double-Spend Proofs. This feature is disabled by default. If you want to enable it you just have to add the following entry in the configuration: `node.ds_proofs = true`.
- Uses C++ API v0.22.0
- Several external dependencies were updated.

## version 0.21.0

**Published:** [2021-06-04](https://github.com/k-nuth/node-exe/releases/tag/v0.21.0)

This release includes the following features and fixes:

- Uses C++ API v0.21.0
- Several external dependencies were updated.
- Several bug fixes.

## version 0.20.0

**Published:** [2021-05-13](https://github.com/k-nuth/node-exe/releases/tag/v0.20.0)

This release includes the following features and fixes:

- The version number of the executable was unified with the user-agent displayed by the node. For this reason the version interval (0.9.1, 0.20.0) of the node executable will be skipped.
The user-agent presented by the node comes from the core C++ library, so all other components that depend on it (executable, C-API, C#-API, Javascript-API and TypeScript-API) will show the same user-agent.
- Some bug fixes.

## version 0.9.1

**Published:** [2021-04-20](https://github.com/k-nuth/node-exe/releases/tag/v0.9.1)

This release includes the following features and fixes:

- Minor bug fix.

## version 0.9.0

**Published:** [2021-04-19](https://github.com/k-nuth/node-exe/releases/tag/v0.9.0)

This release includes the following features and fixes:

- Performance improvements.
- Several CI/CD improvements.

## version 0.8.0

**Published:** [2020-12-21](https://github.com/k-nuth/node-exe/releases/tag/v0.8.0)

This release includes the following features and fixes:

- ASERT implementation fix.
- Scalenet performance improvements.
- Several CI/CD improvements.

## version 0.7.0

**Published:** [2020-11-23](https://github.com/k-nuth/node-exe/releases/tag/v0.7.0)

This release includes the following features and fixes:

- Bitcoin Cash 2020-Nov HF stability improvements.
- ASERT anchor/reference block variables were hardcoded.
- Scalenet fixes.
- Other bugfixes.

## version 0.6.0

**Published:** [2020-10-27](https://github.com/k-nuth/node-exe/releases/tag/v0.6.0)

This release includes the following features and fixes:

- Support the new network designed to test big/huge blocks: Scalenet (only for Bitcoin Cash).
- Performance improvements.
- Code style improvements.

## version 0.5.3

**Published:** [2020-10-19](https://github.com/k-nuth/node-exe/releases/tag/v0.5.3)

This release includes the following features and fixes:

- Workaround to fix a cashnodes.bitcoinunlimited.info crawler error.
Now Knuth nodes are counted by this tool.

## version 0.5.2

**Published:** [2020-10-19](https://github.com/k-nuth/node-exe/releases/tag/v0.5.2)

This release includes the following features and fixes:

- Logging improved.
- Code style improvements.

## version 0.5.1

**Published:** [2020-10-17](https://github.com/k-nuth/node-exe/releases/tag/v0.5.1)

This release includes the following features and fixes:

- Fix for Visual Studio 2019 in Windows.
- Code style improvements.

## version 0.5.0

**Published:** [2020-10-14](https://github.com/k-nuth/node-exe/releases/tag/v0.5.0)

This release includes the following features and fixes:

- Use of spdlog as the default logging library.
- Code style improvements.

## version 0.4.5

**Published:** [2020-10-12](https://github.com/k-nuth/node-exe/releases/tag/v0.4.5)

This release includes the following features and fixes:

- Workaround to fix an issue in GCC 9.x (Linux) causing IBD to stop.

## version 0.4.4

**Published:** [2020-10-09](https://github.com/k-nuth/node-exe/releases/tag/v0.4.4)

This release includes the following features and fixes:

- Some bug fixes.
- Performance improvements.
- Code modernization.
- Improvements in CI/CD processes.

## version 0.4.3

**Published:** [2020-10-08](https://github.com/k-nuth/node-exe/releases/tag/v0.4.3)

This release includes the following features and fixes:

- Support for XCode12 on macOS.
- Refactoring so that the node reports the user-agent related to the version of [the node lib](https://github.com/k-nuth/node) instead of the version of the executable.
In this way both the node executable and the node as a library (C++, C, C#, Javascript, etc ...) will now report the same version and the same user-agent.
- Performance improvements.
- Code modernization.
- Improvements in CI/CD processes.

## version 0.4.2

**Published:** [2020-09-13](https://github.com/k-nuth/node-exe/releases/tag/v0.4.2)

This release includes the following features and fixes:

- Support for the new testnet4 on Bitcoin Cash.
- New setting for initialize the DB and then run the node (`-r`, `--init_run`).
- New setting for specify the network: mainnet, testnet, regtest, testnet4 (`-n`, `--network`).
- The internal names with which we define the Bitcoin Cash hardsforks [have been renamed](https://read.cash/@kth/renaming-bitcoin-cash-forks-4ede337e).
- Other improvements in settings management.
- Some bug fixes and code style improvements.

## version 0.4.1

**Published:** [2020-08-28](https://github.com/k-nuth/node-exe/releases/tag/v0.4.1)

This release includes the following features and fixes:

- Updated several external dependencies: Boost libs. 1.74.0, {fmt} lib. 7.0.3, spdlog lib. 1.7.0, catch2 testing framework 2.13.0.
- Some bug fixes and code style improvements.

## version 0.4.0

**Published:** [2020-08-14](https://github.com/k-nuth/node-exe/releases/tag/v0.4.0)

This release includes the following features and fixes:

- Implementation of aserti3-2d: the new difficulty adjustment algorithm which will be activated on November 15, 2020.
- Fixed a linking error on Debian10 using GCC8, trying to link std::filesystem.
- Some minor fixes and code style improvements.

## version 0.3.2

**Published:** [2020-07-27](https://github.com/k-nuth/node-exe/releases/tag/v0.3.2)

This release includes the following features and fixes:

- Most of the modules' code underwent a major modernization.
- All unit tests were improved as a previous step to meet our mining compliance test objective.
- The use of the Boost.Test framework has been replaced by the more modern Catch2.

## version 0.3.1

**Published:** [2020-05-22](https://github.com/k-nuth/node-exe/releases/tag/v0.3.1)

This release includes the following features and fixes:

- Fix a runtime error when parsing config file in testnet mode.
- Fix BCH seeders.
- Fix algorithm package version.

## version 0.3.0

**Published:** [2020-05-20](https://github.com/k-nuth/node-exe/releases/tag/v0.3.0)

This release includes the following features and fixes:

- Post HF stability changes.
- DB performance improvements.
- Use std::filesystem instead of boost::filesystem.
- Use std::optional instead of boost::optional.
- Usage of TaoCpp algorithms library (as a dependency).
- Optional and experimental usage of a new logging library.
- Several improvements in the build system and continuous integration.

## version 0.2.0

**Published:** [2020-04-26](https://github.com/k-nuth/node-exe/releases/tag/v0.2.0)

#### Network upgrade

At the MTP time of 1589544000 (May 15, 2020 12:00:00 UTC) the following behaviors will change:

- `OP_REVERSEBYTES` support in script.

- New SigOps counting method (SigChecks) as standardness and consensus rules.

- Regarding IFP: For exchanges and users, this client will follow the longest chain whether it includes IFP soft forks or not. For miners, running this client ensures the `getblocktemplate` RPC call will not automatically insert IFP white-list addresses into the coinbase transaction.

#### Other changes

- New DB mode: Read-only.
- DB performance improvements.
- Binary Logging (Experimental and optional feature).
- New DB module (Experimental and optional feature).
- New command line UI (Work in progress, experimental and optional feature).
- Implement `xversion` message (Work in progress, experimental).
- Removal of external Conan repositories.
- Usage of new formater library.
- Various bug fixes and stability improvements.
- Code style improvements.

## version 0.1.0

**Published:** [2020-02-11](https://github.com/k-nuth/node-exe/releases/tag/v0.1.0)

- First release under the Knuth name; version numbering restarted at `0.1.0`.
- [Bitcoin Cash (BCH)](https://www.bitcoincash.org/) 2019-Nov-15 hard fork support (Multisig Schnorr Signatures).

## Before Knuth 0.1.0

Knuth's history predates the version numbers listed above. The project began as
Bitprim in 2016, based on libbitcoin, and later adopted the Knuth name and restarted
its version numbering at `0.1.0`.

| Period | Milestone | Historical sources |
|--------|-----------|--------------------|
| **2011** | The upstream libbitcoin project began. This is the origin of the software lineage, rather than the launch date of Bitprim or Knuth. | [Libbitcoin history](https://libbitcoin.info/about.html) |
| **2016** | Development of Bitprim began, building on libbitcoin. The surviving Bitprim repositories retain both upstream history and subsequent Bitprim work. | [Developer's account](https://componentsprogramming.com/algorithms-specifications/), [Bitprim node](https://github.com/bitprim/bitprim-node), [2016 development commit](https://github.com/bitprim/bitprim-node/commit/2fe41cba862b2f0be74e405129ff9397f28d1248) |
| **2017-08-01** | Bitprim supported the Bitcoin Cash protocol from its launch on August 1, 2017. | — |
| **2017–2019** | Bitprim used its own version sequence. Surviving node-library tags include `v0.3.0` through `v0.19.0`; these belong to the Bitprim sequence, not the later Knuth sequence. | [Bitprim node tags](https://github.com/bitprim/bitprim-node/tags) |
| **2020** | The preserved node-executable history records the Bitprim-to-Knuth rebranding on February 4. The Knuth node-executable release `v0.1.0` was published on February 11, restarting the version sequence. | [Rebranding commit](https://github.com/k-nuth/node-exe/commit/4ef2c07baab939b84502181247747c8e794afdea), [Knuth v0.1.0](https://github.com/k-nuth/node-exe/releases/tag/v0.1.0) |
| **2025** | The components were brought together in this monorepo. Its initial snapshot is dated June 24; earlier development remains in the component repositories. | [Initial monorepo snapshot](https://github.com/k-nuth/kth/commit/8841dfbf5b80bd7dce7a08a540b5cd41ad074431), [node](https://github.com/k-nuth/node), [blockchain](https://github.com/k-nuth/blockchain), [domain](https://github.com/k-nuth/domain), [database](https://github.com/k-nuth/database), [infrastructure](https://github.com/k-nuth/infrastructure), [network](https://github.com/k-nuth/network), [C API](https://github.com/k-nuth/c-api) |

The `0.1.0` entry above marks the first node-executable release under the Knuth
name, not the beginning of the node's development.

### Surviving Bitprim node tags

These are tags from the **Bitprim node library**. Dates are the annotated Git tag
dates, not independently verified dates of public release announcements. This is
a recovered part of the history, not a complete catalog of every Bitprim component
or release. Identically numbered Knuth versions are a separate sequence.

| Bitprim tag | Tag date (UTC) |
|-------------|----------------|
| [v0.3.0](https://github.com/bitprim/bitprim-node/tree/v0.3.0) | 2017-11-02 |
| [v0.4.0](https://github.com/bitprim/bitprim-node/tree/v0.4.0) | 2017-12-23 |
| [v0.5.0](https://github.com/bitprim/bitprim-node/tree/v0.5.0) | 2018-01-09 |
| [v0.6.0](https://github.com/bitprim/bitprim-node/tree/v0.6.0) | 2018-01-22 |
| [v0.7.0](https://github.com/bitprim/bitprim-node/tree/v0.7.0) | 2018-03-01 |
| [v0.8.0](https://github.com/bitprim/bitprim-node/tree/v0.8.0) | 2018-03-22 |
| [v0.9.0](https://github.com/bitprim/bitprim-node/tree/v0.9.0) | 2018-04-06 |
| [v0.9.1](https://github.com/bitprim/bitprim-node/tree/v0.9.1) | 2018-04-27 |
| [v0.10.0](https://github.com/bitprim/bitprim-node/tree/v0.10.0) | 2018-06-01 |
| [v0.10.1](https://github.com/bitprim/bitprim-node/tree/v0.10.1) | 2018-06-13 |
| [v0.10.2](https://github.com/bitprim/bitprim-node/tree/v0.10.2) | 2018-06-22 |
| [v0.11.0](https://github.com/bitprim/bitprim-node/tree/v0.11.0) | 2018-07-17 |
| [v0.12.0](https://github.com/bitprim/bitprim-node/tree/v0.12.0) | 2018-07-19 |
| [v0.13.0](https://github.com/bitprim/bitprim-node/tree/v0.13.0) | 2018-08-19 |
| [v0.14.0](https://github.com/bitprim/bitprim-node/tree/v0.14.0) | 2018-10-10 |
| [v0.15.0](https://github.com/bitprim/bitprim-node/tree/v0.15.0) | 2018-11-06 |
| [v0.16.0](https://github.com/bitprim/bitprim-node/tree/v0.16.0) | 2018-11-14 |
| [v0.17.0](https://github.com/bitprim/bitprim-node/tree/v0.17.0) | 2018-12-17 |
| [v0.18.0](https://github.com/bitprim/bitprim-node/tree/v0.18.0) | 2018-12-27 |
| [v0.19.0](https://github.com/bitprim/bitprim-node/tree/v0.19.0) | 2019-04-24 |
