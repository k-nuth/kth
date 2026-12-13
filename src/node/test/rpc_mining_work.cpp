// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The mining work every RPC backend shares: what a submitted block came to,
// which bytes are a block, how a light submission is put back together and
// which template transactions depend on which. The backends only translate
// these answers, so this is where their meaning is pinned.

#include <test_helpers.hpp>

#include <memory>
#include <string>
#include <vector>

#include <kth/domain.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/mining/job_store.hpp>
#include <kth/node/rpc/mining_work.hpp>

using namespace kth;
using namespace kth::node;
using blockchain::block_submission_result;
using blockchain::block_validity;
using rpc::block_verdict;

namespace {

domain::chain::transaction spend_of(std::vector<domain::chain::output_point> const& spent) {
    domain::chain::input::list ins;
    for (auto const& point : spent) {
        ins.emplace_back(point, domain::chain::script{}, 0xffffffffu);
    }
    domain::chain::output::list outs;
    outs.emplace_back(1000u, domain::chain::script{}, domain::chain::token_data_opt{});
    outs.emplace_back(1000u, domain::chain::script{}, domain::chain::token_data_opt{});
    return domain::chain::transaction{2u, 0u, std::move(ins), std::move(outs)};
}

hash_digest outside_hash() {
    hash_digest hash{};
    hash[0] = 0x42;
    return hash;
}

void check_verdict(block_submission_result const& result, block_verdict verdict, std::string const& reason) {
    auto const judged = rpc::judge_block_submission(result, 0x20000000);
    REQUIRE(judged.has_value());
    CHECK(judged->verdict == verdict);
    CHECK(judged->reason == reason);
}

void check_failure(block_submission_result const& result, rpc::block_submit_error kind) {
    auto const judged = rpc::judge_block_submission(result, 0x20000000);
    REQUIRE_FALSE(judged.has_value());
    CHECK(judged.error().kind == kind);
    CHECK(judged.error().reason == result.error.message());
}

} // namespace

TEST_CASE("a submitted block's verdict is the one submitblock answers", "[rpc mining work]") {
    SECTION("accepted, and what the node could not judge") {
        check_verdict(block_submission_result{}, block_verdict::accepted, "");
        check_verdict(block_submission_result{code{}, block_validity::invalid}, block_verdict::rejected, "rejected");
        check_verdict(block_submission_result{code{}, block_validity::unknown}, block_verdict::inconclusive, "inconclusive");
    }
    SECTION("duplicates, whatever the error beside them") {
        check_verdict(block_submission_result{code{}, block_validity::valid, true},
            block_verdict::duplicate, "duplicate");
        check_verdict(block_submission_result{code(error::merkle_mismatch), block_validity::invalid, true},
            block_verdict::duplicate_invalid, "duplicate-invalid");
        check_verdict(block_submission_result{code(error::insufficient_work), block_validity::unknown, true},
            block_verdict::duplicate_inconclusive, "duplicate-inconclusive");
    }
    SECTION("kept without a verdict: not on the most-work chain") {
        check_verdict(block_submission_result{code(error::insufficient_work), block_validity::unknown},
            block_verdict::inconclusive, "inconclusive");
        check_verdict(block_submission_result{code(error::stale_chain), block_validity::unknown},
            block_verdict::inconclusive, "inconclusive");
    }
    SECTION("refusals carry BIP22's reason") {
        check_verdict(block_submission_result{code(error::merkle_mismatch), block_validity::invalid},
            block_verdict::rejected, "bad-txnmrklroot");
        check_verdict(block_submission_result{code(error::invalid_proof_of_work), block_validity::invalid},
            block_verdict::rejected, "high-hash");
        check_verdict(block_submission_result{code(error::orphan_block), block_validity::unknown},
            block_verdict::rejected, "prev-blk-not-found");
        auto const old = rpc::judge_block_submission(
            block_submission_result{code(error::old_version_block), block_validity::invalid}, 0x00000001);
        REQUIRE(old.has_value());
        CHECK(old->verdict == block_verdict::rejected);
        CHECK(old->reason == "bad-version(0x00000001)");
        // An invalid block whose error names no BIP22 reason.
        check_verdict(block_submission_result{code(error::not_found), block_validity::invalid},
            block_verdict::rejected, "rejected");
    }
    SECTION("no verdict at all") {
        check_failure(block_submission_result{code(error::service_stopped)}, rpc::block_submit_error::stopping);
        // Stopping wins over a duplicate: the node did not get as far as judging it.
        check_failure(block_submission_result{code(error::service_stopped), block_validity::valid, true},
            rpc::block_submit_error::stopping);
        for (auto const ec : {error::operation_failed, error::file_system, error::unknown}) {
            CAPTURE(int(ec));
            check_failure(block_submission_result{code(ec), block_validity::unknown, true},
                rpc::block_submit_error::unanswered);
        }
        // An error that names no reason, on a block not known to be invalid.
        check_failure(block_submission_result{code(error::not_found), block_validity::unknown},
            rpc::block_submit_error::unanswered);
    }
}

TEST_CASE("decode_block takes exactly one block that starts with a coinbase", "[rpc mining work]") {
    auto const genesis = domain::chain::block::genesis_regtest();
    auto wire = to_data_chunk(genesis);
    auto const decoded = rpc::decode_block(wire);
    REQUIRE(decoded.has_value());
    CHECK(decoded->hash() == genesis.hash());

    CHECK(rpc::decode_block(data_chunk{}).error() == rpc::block_decode_error::undecodable);
    auto truncated = wire;
    truncated.pop_back();
    CHECK(rpc::decode_block(truncated).error() == rpc::block_decode_error::undecodable);
    auto extended = wire;
    extended.push_back(0);
    CHECK(rpc::decode_block(extended).error() == rpc::block_decode_error::undecodable);

    domain::chain::block const empty{genesis.header(), domain::chain::transaction::list{}};
    CHECK(rpc::decode_block(to_data_chunk(empty)).error() == rpc::block_decode_error::no_coinbase);
    domain::chain::block const spend_first{genesis.header(),
        domain::chain::transaction::list{spend_of({{outside_hash(), 0}})}};
    CHECK(rpc::decode_block(to_data_chunk(spend_first)).error() == rpc::block_decode_error::no_coinbase);
}

TEST_CASE("a light submission is its header and coinbase, then the job's transactions", "[rpc mining work]") {
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const solved = rpc::decode_light_block(to_data_chunk(genesis));
    REQUIRE(solved.has_value());
    CHECK(solved->hash() == genesis.hash());
    domain::chain::block const header_only{genesis.header(), domain::chain::transaction::list{}};
    CHECK_FALSE(rpc::decode_light_block(to_data_chunk(header_only)).has_value());
    CHECK_FALSE(rpc::decode_light_block(data_chunk{1, 2, 3}).has_value());

    auto const first = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 0}}));
    auto const second = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 1}}));
    mining::job_store jobs(4, 3600);
    auto const job_id = jobs.add({first, second});

    CHECK_FALSE(rpc::assemble_light_block(*solved, jobs, job_id + "0").has_value());
    auto const assembled = rpc::assemble_light_block(*solved, jobs, job_id);
    REQUIRE(assembled.has_value());
    CHECK(assembled->hash() == genesis.hash());
    REQUIRE(assembled->transactions().size() == 3u);
    CHECK(assembled->transactions()[0].hash() == genesis.transactions().front().hash());
    CHECK(assembled->transactions()[1].hash() == first->hash());
    CHECK(assembled->transactions()[2].hash() == second->hash());
}

TEST_CASE("template_depends names each earlier parent once, by its 1-based position", "[rpc mining work]") {
    auto const first = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 0}}));
    auto const second = std::make_shared<domain::message::transaction const>(spend_of({{first->hash(), 0}}));
    // Both outputs of the first and both of the second: each parent once.
    auto const third = std::make_shared<domain::message::transaction const>(spend_of(
        {{first->hash(), 0}, {first->hash(), 1}, {second->hash(), 0}, {second->hash(), 1}}));
    // A parent outside the template is not a dependency.
    auto const fourth = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 1}}));
    auto const depends = rpc::template_depends({first, second, third, fourth});
    REQUIRE(depends.size() == 4u);
    CHECK(depends[0].empty());
    CHECK(depends[1] == std::vector<size_t>{1});
    CHECK(depends[2] == std::vector<size_t>{1, 2});
    CHECK(depends[3].empty());
    CHECK(rpc::template_depends({}).empty());
}

TEST_CASE("classify_work_change detects unchanged, mempool, and tip with tip winning", "[rpc mining work]") {
    auto const tip_a = outside_hash();
    auto tip_b = tip_a;
    tip_b[1] = 0x99;

    rpc::work_snapshot const base{tip_a, 10, 5};
    CHECK(rpc::classify_work_change(base, base) == rpc::work_change::none);
    CHECK(rpc::classify_work_change(base, {tip_a, 10, 6}) == rpc::work_change::mempool);
    CHECK(rpc::classify_work_change(base, {tip_b, 11, 5}) == rpc::work_change::tip);
    CHECK(rpc::classify_work_change(base, {tip_b, 11, 9}) == rpc::work_change::tip);
}

TEST_CASE("assemble_solution validates the coinbase and reconstructs the solved block", "[rpc mining work]") {
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const coinbase = genesis.transactions().front();
    auto const coinbase_wire = to_data_chunk(coinbase, /*wire*/ true);
    auto const prev = outside_hash();
    constexpr uint32_t bits = 0x207fffff;

    SECTION("malformed or non-coinbase transactions are rejected") {
        CHECK(rpc::assemble_solution(prev, bits, {}, {}, 2u, 100u, 1u, byte_span{}).error() ==
            rpc::solution_decode_error::undecodable);
        auto truncated = coinbase_wire;
        truncated.pop_back();
        CHECK(rpc::assemble_solution(prev, bits, {}, {}, 2u, 100u, 1u, truncated).error() ==
            rpc::solution_decode_error::undecodable);
        auto extended = coinbase_wire;
        extended.push_back(0);
        CHECK(rpc::assemble_solution(prev, bits, {}, {}, 2u, 100u, 1u, extended).error() ==
            rpc::solution_decode_error::undecodable);

        auto const non_coinbase = to_data_chunk(spend_of({{outside_hash(), 0}}), /*wire*/ true);
        CHECK(rpc::assemble_solution(prev, bits, {}, {}, 2u, 100u, 1u, non_coinbase).error() ==
            rpc::solution_decode_error::not_coinbase);
    }

    SECTION("coinbase-only block") {
        auto const block = rpc::assemble_solution(prev, bits, {}, {}, 0x20000000u, 1700000000u, 42u,
            coinbase_wire);
        REQUIRE(block.has_value());
        CHECK(block->header().version() == 0x20000000u);
        CHECK(block->header().previous_block_hash() == prev);
        CHECK(block->header().timestamp() == 1700000000u);
        CHECK(block->header().bits() == bits);
        CHECK(block->header().nonce() == 42u);
        CHECK(block->is_valid_merkle_root());
        REQUIRE(block->transactions().size() == 1u);
        CHECK(block->transactions()[0].hash() == coinbase.hash());
    }

    SECTION("multi-transaction block preserves template order and merkle root") {
        auto const first = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 0}}));
        auto const second = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 1}}));
        auto const third = std::make_shared<domain::message::transaction const>(spend_of({{outside_hash(), 2}}));
        std::vector<transaction_const_ptr> const job_txs{first, second, third};
        auto const branch = mining::coinbase_merkle_branch(job_txs);

        auto const block = rpc::assemble_solution(prev, bits, branch, job_txs, 0x20000002u, 1700000123u, 99u,
            coinbase_wire);
        REQUIRE(block.has_value());
        CHECK(block->header().version() == 0x20000002u);
        CHECK(block->header().previous_block_hash() == prev);
        CHECK(block->header().timestamp() == 1700000123u);
        CHECK(block->header().bits() == bits);
        CHECK(block->header().nonce() == 99u);
        CHECK(block->is_valid_merkle_root());
        REQUIRE(block->transactions().size() == 4u);
        CHECK(block->transactions()[0].hash() == coinbase.hash());
        CHECK(block->transactions()[1].hash() == first->hash());
        CHECK(block->transactions()[2].hash() == second->hash());
        CHECK(block->transactions()[3].hash() == third->hash());
    }
}
