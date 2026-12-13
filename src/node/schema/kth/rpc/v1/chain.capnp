# Copyright (c) 2016-present Knuth Project developers.
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

@0xd810e12b35003eae;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("kth::rpc::v1");

# Chain API, version 1: reads of the chain and the mempool, the submission of
# a transaction to the mempool, and mining: templates for the next block and
# the submission of a solved one.
#
# This is Cap'n Proto RPC: clients obtain the bootstrap `Gateway`, call `login`
# with the node's rpc.user/rpc.password (or the generated cookie), and use the
# returned `Chain` capability. Nothing else is reachable before a login.
#
# The schema is append-only within v1: ordinals and field meanings never change.

using Hash = Data;
# Exactly 32 bytes in the node's internal ("natural") byte order, which is the
# order the bytes have inside serialized headers, transactions and blocks. It is
# the REVERSE of the hexadecimal strings that explorers and the JSON-RPC backend
# print. To convert a displayed txid/block hash, decode the hex and reverse the
# bytes. A Hash of any other length is rejected with `invalidArgument`.

enum ErrorCode {
  invalidArgument @0;
  # The request was malformed (for example a hash that is not 32 bytes). Retrying
  # the same request cannot succeed.
  notFound @1;
  # The object is unknown to this node, or is not available for this lookup.
  resourceExhausted @2;
  # A node limit was hit: too many calls in flight, or a result larger than the
  # response limit. Nothing was done for an overload; retry later.
  unavailable @3;
  # The node is shutting down, the call was cancelled, or the chain is stopped.
  unauthenticated @4;
  # The credentials were wrong.
  internal @5;
  # The node failed in a way that is not the caller's fault.

  # The rest are answers of submitTransaction only: the transaction was
  # understood, and the mempool does not hold it.
  missingInputs @6;
  # An input is not an unspent output this node knows: it never existed, its
  # transaction has not reached this node, or it is already spent by a
  # confirmed transaction. Also the answer for a confirmed transaction whose
  # outputs are all spent, which the node can no longer tell apart.
  alreadyInChain @7;
  # A block of the active chain already holds the transaction.
  mempoolConflict @8;
  # The mempool holds a different transaction that spends one of its inputs.
  rejected @9;
  # The transaction is invalid, or against this node's policy; `message` says
  # which rule.
}

struct Error {
  code @0 :ErrorCode;
  message @1 :Text;
  # For humans. Not a stable contract: branch on `code`.
}

struct ChainInfo {
  blockHeight @0 :UInt64;
  # Height of the most-work fully validated block (the connected tip).
  headerHeight @1 :UInt64;
  # Height of the best header known; never below blockHeight.
  bestBlockHash @2 :Hash;
  # Hash of the connected tip block at blockHeight.
}

struct Block {
  hash @0 :Hash;
  # Echo of the requested hash.
  height @1 :UInt64;
  wire @2 :Data;
  # The block exactly as stored and relayed on the peer-to-peer network
  # (header, transaction count, transactions). Not hexadecimal.
}

struct Transaction {
  hash @0 :Hash;
  # Echo of the requested hash.
  wire @1 :Data;
  # The transaction in its peer-to-peer wire serialization. Not hexadecimal.
  location :union {
    mempool @2 :Void;
    confirmed :group {
      blockHeight @3 :UInt64;
      index @4 :UInt64;
      # Position within the block.
    }
  }
}

# Application errors travel as data in these results. Cap'n Proto exceptions
# (DISCONNECTED, OVERLOADED, ...) are reserved for the transport: a closed
# connection, a message above the size limit, a protocol violation.

struct ChainInfoResult {
  union {
    ok @0 :ChainInfo;
    error @1 :Error;
  }
}

struct BlockResult {
  union {
    ok @0 :Block;
    error @1 :Error;
  }
}

struct TransactionResult {
  union {
    ok @0 :Transaction;
    error @1 :Error;
  }
}

struct SubmittedTransaction {
  hash @0 :Hash;
  # Hash of the transaction, which the mempool now holds.
}

struct SubmitTransactionResult {
  union {
    ok @0 :SubmittedTransaction;
    error @1 :Error;
  }
}

interface Chain $Cxx.allowCancellation {
  # Dropping a call, or closing the connection, cancels the node-side work.
  getChainInfo @0 () -> (result :ChainInfoResult);

  getBlock @1 (hash :Hash) -> (result :BlockResult);
  # Only blocks on the active chain, at or below the connected tip.

  getTransaction @2 (hash :Hash) -> (result :TransactionResult);
  # Currently answers from the mempool; confirmed lookup by hash is reported as
  # notFound until the node has a transaction index (see docs/capnproto-rpc.md).

  submitTransaction @3 (wire :Data) -> (result :SubmitTransactionResult);
  # Validates a transaction and admits it to the mempool, from where it is
  # relayed and mined. `wire` is exactly one transaction in its peer-to-peer
  # wire serialization, not hexadecimal; anything else is invalidArgument.
  # Answers `ok` once the mempool holds the transaction, also when it already
  # did, so sending it again is safe. Otherwise the error says why not:
  # missingInputs, alreadyInChain, mempoolConflict or rejected are verdicts on
  # the transaction; unavailable (the node is stopping, or the call was
  # cancelled) and resourceExhausted say nothing about it, and it can be sent
  # again. Dropping the call does not undo an admission already under way.

  getBlockTemplate @4 () -> (result :FullTemplateResult);
  # The next block's template with its transactions in full, as
  # getblocktemplate gives it, for a miner that builds and submits whole
  # blocks. `unavailable` while the node cannot give work yet: it is behind its
  # headers, its tip is stale, or a reorganization is under way.

  getBlockTemplateLight @5 () -> (result :LightTemplateResult);
  # The same template without its transactions, as getblocktemplatelight
  # gives it: the node keeps them under `jobId` for submitBlockLight.

  submitBlock @6 (wire :Data) -> (result :SubmitBlockResult);
  # Validates a block and connects it, as submitblock does. `wire` is exactly
  # one block in its peer-to-peer wire serialization, its coinbase first;
  # anything else is invalidArgument. Answers `ok` with the node's verdict once
  # the block is judged, also when it is refused, as BIP22 answers it with a
  # result. `unavailable` (the node is stopping) and `internal` (it could not
  # judge the block) say nothing about the block.

  submitBlockLight @7 (wire :Data, jobId :Text) -> (result :SubmitBlockResult);
  # A block built on a getBlockTemplateLight job, as submitblocklight takes it:
  # `wire` is the solved header and the coinbase, serialized as a block that
  # holds only its coinbase. The node adds the job's transactions after the
  # coinbase and judges the block as submitBlock does. `notFound` when it has
  # no job by that id: it never gave it out, or it expired.

  createNewBlock @8 () -> (result :MiningTemplateResult);
  # Create a template capability for the next block without serializing its
  # transactions up front. Callers fetch transactions on demand via
  # `getTransactions`, wait for a newer template via `waitNext`, and submit a
  # solved coinbase and header via `submitSolution`. Dropping the capability or
  # closing the connection releases the template on the node.
}

struct BlockProgress {
  ticks @0 :UInt64;
  targetTime @1 :UInt64;
}

struct BlockTemplate {
  # What the next block must be. The fields of getblocktemplate that never
  # change (capabilities, mutable, noncerange, coinbaseaux) are left out.
  version @0 :UInt32;
  previousBlockHash @1 :Hash;
  # The block it builds on.
  height @2 :UInt64;
  bits @3 :UInt32;
  # The required work as compact nBits.
  target @4 :Data;
  # The same work expanded to the 256-bit target: 32 bytes in internal byte
  # order, as a block's hash compares against it.
  minTime @5 :UInt32;
  # The earliest timestamp the block may have (median time past + 1).
  currentTime @6 :UInt32;
  # The timestamp the node suggests.
  coinbaseValue @7 :UInt64;
  # The subsidy plus the fees of the template's transactions, in satoshis.
  sizeLimit @8 :UInt64;
  sigchecksLimit @9 :UInt64;
  # Consensus limits of the whole block, coinbase included.
  progress :union {
    # The block's progress under CHIP-2025-03 (getblocktemplate's ticks and
    # target_time), or none from a node built without it.
    none @10 :Void;
    known @11 :BlockProgress;
  }
}

struct TemplateTransaction {
  wire @0 :Data;
  # The transaction in its peer-to-peer wire serialization.
  hash @1 :Hash;
  depends @2 :List(UInt64);
  # The 1-based positions in this template of the earlier transactions it
  # spends from (BIP22 depends).
  fee @3 :UInt64;
  sigchecks @4 :UInt64;
  # Its fee in satoshis and its SigChecks, captured with the selection.
}

struct FullTemplate {
  nextBlock @0 :BlockTemplate;
  transactions @1 :List(TemplateTransaction);
  # What goes after the coinbase, in this order.
}

struct LightTemplate {
  nextBlock @0 :BlockTemplate;
  jobId @1 :Text;
  # Names the template's transactions, which the node keeps for
  # submitBlockLight: the most recent rpc.gbt_cache_size jobs, each for
  # rpc.gbt_store_time seconds.
  merkleBranch @2 :List(Hash);
  # The hashes the coinbase's hash is folded with, in order, to reach the
  # block's merkle root. Empty when the template has no transactions.
}

enum BlockVerdict {
  accepted @0;
  # Valid, and new to the node.
  duplicate @1;
  duplicateInvalid @2;
  duplicateInconclusive @3;
  # The node already had it, valid, invalid or not judged.
  inconclusive @4;
  # Kept without a verdict: it does not extend the most-work chain.
  rejected @5;
  # Refused; `reason` says why.
}

struct SubmittedBlock {
  hash @0 :Hash;
  # Hash of the block judged.
  verdict @1 :BlockVerdict;
  reason @2 :Text;
  # What submitblock answers, BIP22's reason: "duplicate", "inconclusive",
  # "high-hash", "bad-txnmrklroot", "rejected", ... Empty when accepted.
}

struct FullTemplateResult {
  union {
    ok @0 :FullTemplate;
    error @1 :Error;
  }
}

struct LightTemplateResult {
  union {
    ok @0 :LightTemplate;
    error @1 :Error;
  }
}

struct SubmitBlockResult {
  union {
    ok @0 :SubmittedBlock;
    error @1 :Error;
  }
}

struct NewBlock {
  nextBlock @0 :BlockTemplate;
  merkleBranch @1 :List(Hash);
  # The hashes the coinbase's hash is folded with, in order, to reach the
  # block's merkle root. Empty when the template has no transactions.
  template @2 :MiningTemplate;
}

struct MiningTemplateResult {
  union {
    ok @0 :NewBlock;
    error @1 :Error;
  }
}

struct WaitNextOptions {
  timeoutMs @0 :UInt64 = 0;
  # Maximum time to wait before answering `timedOut`; 0 waits until cancelled
  # or a change wakes it.
  minMempoolWaitMs @1 :UInt64 = 60000;
  # Minimum delay from the wait's start before a mempool change alone wakes the
  # wait. Tip changes wake immediately regardless of this floor.
  feeThreshold @2 :UInt64 = 0;
  # Minimum increase in selected transaction fees (satoshis) over the held
  # template required to wake on a mempool change. 0 wakes on any mempool
  # generation change; max UInt64 ignores mempool changes (tip-only).
}

struct WaitNextResult {
  union {
    next @0 :NewBlock;
    timedOut @1 :Void;
    error @2 :Error;
  }
}

struct TemplateTransactionsResult {
  union {
    ok @0 :List(TemplateTransaction);
    error @1 :Error;
  }
}

interface MiningTemplate $Cxx.allowCancellation {
  # A held next-block template whose transactions stay on the node until
  # fetched, submitted against, or released.

  getTransactions @0 () -> (result :TemplateTransactionsResult);
  # What goes after the coinbase, in this order. Enforces `max_payload_bytes`.

  waitNext @1 (options :WaitNextOptions) -> (result :WaitNextResult);
  # Park until a newer template exists (tip change immediately, or mempool
  # change past `minMempoolWaitMs` with fee gain >= `feeThreshold`) or
  # `timeoutMs` elapses (`timedOut`).

  submitSolution @2 (version :UInt32, timestamp :UInt32, nonce :UInt32, coinbase :Data) -> (result :SubmitBlockResult);
  # Reassemble the block from this template's previous block hash, nBits,
  # merkle branch, transactions and the solved header fields + coinbase, then
  # admit and judge it as `submitBlock` does.
}

struct LoginResult {
  union {
    chain @0 :Chain;
    error @1 :Error;
  }
}

interface Gateway {
  # The bootstrap capability.
  login @0 (user :Text, password :Text) -> (result :LoginResult);
  # Three wrong attempts, or no successful login within the node's login
  # timeout, close the connection.
}
