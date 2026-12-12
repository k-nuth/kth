// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/error.hpp>

#include <boost/system/error_code.hpp>
#include <array>
#include <utility>

#include <kth/infrastructure/compat.hpp>
#include <kth/infrastructure/utility/asio_helper.hpp>

using namespace kth;

class error_category_impl
    : public std::error_category
{
public:
    char const* name() const noexcept override;
    std::string message(int ev) const noexcept override;
    std::error_condition default_error_condition(int ev) const noexcept override;
};

static
error_category_impl const& get_error_category_instance() noexcept {
    static error_category_impl instance;
    return instance;
}

char const* error_category_impl::name() const noexcept {
    return "bitcoin";
}

std::string_view kth::error::message(int ev) noexcept {
    // Indexed at compile time: error reporting must also work when the heap is
    // exhausted, including the first lookup. Every view refers to a literal.
    static constexpr std::pair<int, std::string_view> entries[] = {
        // general codes
        { error::success, "success" },
        { error::deprecated, "deprecated" },
        { error::unknown, "unknown error" },
        { error::not_found, "object does not exist" },
        { error::file_system, "file system error" },
        { error::non_standard, "transaction not standard" },
        { error::standardness_version, "version" },
        { error::standardness_transaction_size, "tx-size" },
        { error::standardness_scriptsig_size, "scriptsig-size" },
        { error::standardness_scriptsig_not_push_only, "scriptsig-not-pushonly" },
        { error::standardness_tokens_before_activation, "txn-tokens-before-activation" },
        { error::standardness_scriptpubkey, "scriptpubkey" },
        { error::standardness_bare_multisig, "bare-multisig" },
        { error::standardness_dust, "dust" },
        { error::standardness_datacarrier_size, "oversize-op-return" },
        { error::standardness_inputs, "bad-txns-nonstandard-inputs" },
        { error::coinbase_shape, "bad-cb-shape" },
        { error::sig_compound, "sig_compound" },
        { error::sig_scheme, "sig_scheme" },
        { error::not_implemented, "feature not implemented" },
        { error::oversubscribed, "service oversubscribed" },

        // network
        { error::service_stopped, "service stopped" },
        { error::operation_failed, "operation failed" },
        { error::resolve_failed, "resolving hostname failed" },
        { error::network_unreachable, "unable to reach remote host" },
        { error::address_in_use, "address already in use" },
        { error::listen_failed, "incoming connection failed" },
        { error::accept_failed, "connection acceptance failed" },
        { error::bad_stream, "bad data stream" },
        { error::channel_timeout, "connection timed out" },
        { error::address_blocked, "address blocked by policy" },
        { error::channel_stopped, "channel stopped" },
        { error::peer_throttling, "unresponsive peer may be throttling" },

        // database
        { error::store_block_invalid_height, "block out of order" },
        { error::store_block_missing_parent, "block missing parent" },
        { error::store_block_duplicate, "block duplicate" },

        // blockchain
        { error::duplicate_block, "duplicate block" },
        { error::orphan_block, "missing block parent" },
        { error::invalid_previous_block, "previous block failed to validate" },
        { error::insufficient_work, "insufficient work to reorganize" },
        { error::orphan_transaction, "missing transaction parent" },
        { error::insufficient_fee, "insufficient transaction fee" },
        { error::dusty_transaction, "output value too low" },
        { error::stale_chain, "blockchain too far behind" },
        { error::finalized_header_violation, "header forks below the finalized block" },

        // check header
        { error::invalid_proof_of_work, "proof of work invalid" },
        { error::futuristic_timestamp, "timestamp too far in the future" },

        // accept header
        { error::checkpoints_failed, "block hash rejected by checkpoint" },
        { error::old_version_block, "block version rejected at current height" },
        { error::incorrect_proof_of_work, "proof of work does not match bits field" },
        { error::timestamp_too_early, "block timestamp is too early" },

        // check block
        { error::block_size_limit, "block size limit exceeded" },
        { error::empty_block, "block has no transactions" },
        { error::first_not_coinbase, "first transaction not a coinbase" },
        { error::extra_coinbases, "more than one coinbase" },
        { error::internal_duplicate, "matching transaction hashes in block" },
        { error::block_internal_double_spend, "double spend internal to block" },
        { error::forward_reference, "transactions out of order" },
        { error::merkle_mismatch, "merkle root mismatch" },
        { error::block_legacy_sigop_limit, "too many block legacy signature operations" },

#if defined(KTH_CURRENCY_BCH)
        { error::non_canonical_ordered, "the block is not canonically ordered" },
        { error::block_sigchecks_limit, "too many block SigChecks" },
#endif

        // accept block
        { error::block_non_final, "block contains a non-final transaction" },
        { error::coinbase_height_mismatch, "block height mismatch in coinbase" },
        { error::coinbase_value_limit, "coinbase value too high" },
        { error::block_embedded_sigop_limit, "too many block embedded signature operations" },
        { error::invalid_witness_commitment, "invalid witness commitment" },
        { error::block_weight_limit, "block weight limit exceeded" },

        // check transaction
        { error::empty_transaction, "transaction inputs or outputs empty" },
        { error::previous_output_null, "non-coinbase transaction has input with null previous output" },
        { error::spend_overflow, "spend outside valid range" },
        { error::invalid_coinbase_script_size, "coinbase script too small or large" },
        { error::coinbase_transaction, "coinbase transaction disallowed in memory pool" },
        { error::transaction_internal_double_spend, "double spend internal to transaction" },
        { error::transaction_size_limit, "transaction size limit exceeded" },
        { error::transaction_legacy_sigop_limit, "too many transaction legacy signature operations" },

#if defined(KTH_CURRENCY_BCH)
        { error::transaction_sigchecks_limit, "too many transaction SigChecks" },
#endif
        // accept transaction
        { error::transaction_non_final, "transaction currently non-final for next block" },
        { error::premature_validation, "transaction validation under checkpoint" },
        { error::unspent_duplicate, "matching transaction with unspent outputs" },
        { error::missing_previous_output, "previous output not found" },
        { error::double_spend, "double spend of input" },
        { error::coinbase_maturity, "immature coinbase spent" },
        { error::spend_exceeds_value, "spend exceeds value of inputs" },
        { error::transaction_embedded_sigop_limit, "too many transaction embedded signature operations" },
        { error::sequence_locked, "transaction currently locked" },
        { error::transaction_weight_limit, "transaction weight limit exceeded" },
        { error::transaction_version_out_of_range, "transaction version out of range" },

        // connect input
        { error::invalid_script, "invalid script" },
        { error::invalid_script_size, "invalid script size" },
        { error::invalid_push_data_size, "invalid push data size" },
        { error::invalid_operation_count, "invalid operation count" },
        { error::invalid_stack_size, "invalid stack size" },
        { error::invalid_stack_scope, "invalid stack scope" },
        { error::invalid_script_embed, "invalid script embed" },
        { error::invalid_signature_encoding, "invalid signature encoding" },
        { error::invalid_signature_lax_encoding, "invalid signature lax encoding" },
        { error::incorrect_signature, "incorrect signature" },
        { error::unexpected_witness, "unexpected witness" },
        { error::invalid_witness, "invalid witness" },
        { error::dirty_witness, "dirty witness" },
        { error::stack_false, "stack false" },

        // Script evaluation categories
        { error::op_disabled, "op_disabled" },
        { error::op_reserved, "op_reserved" },
        { error::op_return, "op_return" },

        // BIP65/BIP112 Script validation errors
        { error::negative_locktime, "negative_locktime" },
        { error::unsatisfied_locktime, "unsatisfied_locktime" },

        // Native Introspection
        { error::context_not_present, "context_not_present" },
        { error::invalid_tx_input_index, "invalid_tx_input_index" },
        { error::invalid_tx_output_index, "invalid_tx_output_index" },

        // Database errors
        { error::database_insert_failed, "database_insert_failed" },
        { error::database_push_failed, "database_push_failed" },
        { error::database_concurrent_push_failed, "database_concurrent_push_failed" },
        { error::chain_reorganization_failed, "chain_reorganization_failed" },
        { error::database_pop_failed, "database_pop_failed" },
        
        // Blockchain validation errors
        { error::reorganize_empty_blocks, "reorganize_empty_blocks" },
        { error::chain_state_invalid, "chain_state_invalid" },
        { error::pool_state_failed, "pool_state_failed" },
        { error::transaction_lookup_failed, "transaction_lookup_failed" },
        { error::branch_work_failed, "branch_work_failed" },
        { error::block_validation_state_failed, "block_validation_state_failed" },
        { error::transaction_validation_state_failed, "transaction_validation_state_failed" },
        
        // Script validation errors
        { error::pubkey_type, "pubkey_type" },
        { error::cleanstack, "cleanstack" },
        
        // BIP62/Signature validation errors
        { error::sig_hashtype, "sig_hashtype" },
        { error::sig_pushonly, "sig_pushonly" },
        { error::sig_high_s, "sig_high_s" },
        { error::sig_nullfail, "sig_nullfail" },
        { error::minimaldata, "minimaldata" },
        { error::minimalif, "minimalif" },
        { error::minimal_number, "minimal_number" },
        { error::strict_encoding, "strict_encoding" },
        
        // Fork/Schnorr signature errors
        { error::sighash_forkid, "sighash_forkid" },
        { error::sig_badlength, "sig_badlength" },
        { error::sig_nonschnorr, "sig_nonschnorr" },
        { error::illegal_forkid, "illegal_forkid" },
        { error::must_use_forkid, "must_use_forkid" },
        // Added out of order (bip147).
        { error::multisig_satoshi_bug, "multisig_satoshi_bug" },

        // TX creation
        { error::invalid_output, "invalid output" },
        { error::lock_time_conflict, "lock time conflict" },
        { error::input_index_out_of_range, "input index out of range" },
        { error::input_sign_failed, "input sign failed" },

        // Mining
        { error::low_benefit_transaction, "low benefit transaction" },
        { error::duplicate_transaction, "duplicate transaction" },
        { error::double_spend_mempool, "double spend mempool" },
        { error::double_spend_blockchain, "double spend blockchain" },

        // Numeric operations
        { error::overflow, "overflow" },
        { error::underflow, "underflow" },
        { error::out_of_range, "out of range" },

        // Chip VM limits
        { error::op_cost_limit, "op cost limit exceeded" },
        { error::too_many_hash_iters, "too many hash iters" },
        { error::conditional_stack_depth, "conditional stack depth" },

        // Transaction structure
        { error::invalid_tx_version, "invalid transaction version" },

        // Cash Tokens
        { error::invalid_bitfield, "invalid token bitfield" },
        { error::token_amount_negative, "token amount negative" },
        { error::token_fungible_only_amount_zero, "fungible-only token amount is zero" },
        { error::token_amount_bitfield_mismatch, "token amount bitfield mismatch" },
        { error::token_commitment_bitfield_mismatch, "token commitment bitfield mismatch" },
        { error::token_fungible_with_commitment, "fungible-only token with commitment" },
        { error::token_commitment_oversized, "token commitment oversized" },
        { error::token_coinbase_has_tokens, "coinbase transaction has token outputs" },
        { error::token_unparseable_output, "unparseable token data in output" },
        { error::token_unparseable_input, "unparseable token data in input" },
        { error::token_input_created_pre_activation, "token input created before activation" },
        { error::token_inputs_missing_or_spent, "token inputs missing or spent" },
        { error::token_duplicate_genesis, "token duplicate genesis category" },
        { error::token_invalid_category, "token invalid category" },
        { error::token_fungible_insufficient, "token fungible amount insufficient" },
        { error::token_nft_ex_nihilo, "token NFT created ex nihilo" },
        { error::token_amount_overflow, "token amount overflow" },
        { error::token_pre_activation_input, "token input spent before activation" },
        { error::token_missing_nft, "utxo does not carry an NFT" },

        // Generic script error categories
        { error::insufficient_main_stack, "insufficient main stack" },
        { error::invalid_operand_size, "invalid operand size" },
        { error::insufficient_alt_stack, "insufficient alt stack" },
        { error::unbalanced_conditional, "unbalanced conditional" },
        { error::division_by_zero, "division by zero" },
        { error::verify_failed, "verify failed" },
        { error::impossible_encoding, "impossible encoding" },
        { error::invalid_split_range, "invalid split range" },
        { error::invalid_number_encoding, "invalid number encoding" },
        { error::operand_size_mismatch, "operand size mismatch" },

        // Domain object serialization/deserialization
        { error::read_past_end_of_buffer, "read past end of buffer" },
        { error::skip_past_end_of_buffer, "skip past end of buffer" },
        { error::write_past_end_of_buffer, "write past end of buffer" },
        { error::invalid_size, "invalid size" },
        { error::invalid_script_type, "invalid script type" },
        { error::script_not_push_only, "script is not push-only" },
        { error::script_invalid_size, "invalid script size" },
        { error::invalid_address_count, "invalid address count" },
        { error::invalid_address, "invalid address" },
        { error::bad_inventory_count, "invalid inventory count" },
        { error::invalid_headers_count, "invalid headers count" },
        { error::version_too_low, "version too low" },
        { error::version_too_new, "version too new" },
        { error::invalid_compact_block, "invalid compact block" },
        { error::unsupported_version, "unsupported version" },
        { error::invalid_filter_add, "invalid filter add" },
        { error::invalid_filter_load, "invalid filter load" },
        { error::bad_merkle_block_count, "invalid merkle block count" },
        { error::illegal_value, "illegal value" },

        // Database cache
        { error::height_not_found, "height not found" },
        { error::hash_not_found, "hash not found" },
        { error::empty_cache, "empty cache" },
        { error::utxo_not_found, "utxo not found" },

        // Why mining work is not being served.
        { error::transition_in_progress, "a batch or reorganization is in progress" },
        { error::node_behind, "the connected chain has not caught up with its headers" },
        { error::node_stale, "the chain tip is older than the configured limit" },

        { error::address_empty_input, "empty address" },
        { error::address_invalid_character, "invalid address character" },
        { error::address_invalid_base58_length, "invalid legacy address length" },
        { error::address_invalid_prefix, "invalid CashAddr prefix" },
        { error::address_mixed_case, "mixed-case CashAddr" },
        { error::address_network_mismatch, "CashAddr network mismatch" },
        { error::address_invalid_checksum, "invalid address checksum" },
        { error::address_invalid_padding, "invalid CashAddr padding" },
        { error::address_reserved_version, "reserved CashAddr version bit" },
        { error::address_unsupported_type, "unsupported CashAddr type" },
        { error::address_invalid_hash_length, "CashAddr hash length does not match version" },
        { error::address_unsupported_hash_size, "unsupported address hash size" },
        { error::address_invalid_script, "script is not P2PKH" },

    };
    static constexpr auto messages = [] {
        std::array<std::string_view, error::last_error_code> table{};
        for (auto const& [value, text] : entries) {
            table[static_cast<size_t>(value)] = text;
        }
        return table;
    }();

    if (ev < 0 || static_cast<size_t>(ev) >= messages.size()) {
        return "invalid code";
    }
    auto const text = messages[static_cast<size_t>(ev)];
    return text.empty() ? std::string_view{"invalid code"} : text;
}

std::string error_category_impl::message(int ev) const noexcept {
    return std::string{kth::error::message(ev)};
}

// We are not currently using this.
std::error_condition error_category_impl::default_error_condition(int ev) const noexcept {
    return {ev, *this};
}

namespace kth {
namespace error {

code make_error_code(error_code_t e) noexcept {
    return {e, get_error_category_instance()};
}

std::error_condition make_error_condition(error_condition_t e) {
    return {e, get_error_category_instance()};
}

error_code_t boost_to_error_code(boost_code const& ec) {
    namespace boost_error = boost::system::errc;

#ifdef _MSC_VER
    // TODO: is there a means to map ASIO errors to boost errors?
    // ASIO codes are unique on Windows but not on Linux.
    namespace asio_error = ::asio::error;
#endif
    // TODO: use a static map (hash table)
    switch (ec.value()) {
        // There should be no boost mapping to the shutdown sentinel.
        //    return error::service_stopped;

        case boost_error::success:
            return error::success;

        // network errors
#ifdef _MSC_VER
        case asio_error::connection_aborted:
        case asio_error::connection_reset:
        case asio_error::operation_aborted:
        case asio_error::operation_not_supported:
#endif
        case boost_error::connection_aborted:
        case boost_error::connection_refused:
        case boost_error::connection_reset:
        case boost_error::not_connected:
        case boost_error::operation_canceled:
        case boost_error::operation_not_permitted:
        case boost_error::operation_not_supported:
        case boost_error::owner_dead:
        case boost_error::permission_denied:
            return error::operation_failed;

#ifdef _MSC_VER
        case asio_error::address_family_not_supported:
#endif
        case boost_error::address_family_not_supported:
        case boost_error::address_not_available:
        case boost_error::bad_address:
        case boost_error::destination_address_required:
            return error::resolve_failed;

        case boost_error::broken_pipe:
        case boost_error::host_unreachable:
        case boost_error::network_down:
        case boost_error::network_reset:
        case boost_error::network_unreachable:
        case boost_error::no_link:
        case boost_error::no_protocol_option:
        case boost_error::no_such_file_or_directory:
        case boost_error::not_a_socket:
        case boost_error::protocol_not_supported:
        case boost_error::wrong_protocol_type:
            return error::network_unreachable;

        case boost_error::address_in_use:
        case boost_error::already_connected:
        case boost_error::connection_already_in_progress:
        case boost_error::operation_in_progress:
            return error::address_in_use;

        case boost_error::bad_message:
        case boost_error::illegal_byte_sequence:
        case boost_error::io_error:
        case boost_error::message_size:
        case boost_error::no_message_available:
        case boost_error::no_message:
        case boost_error::no_stream_resources:
        case boost_error::not_a_stream:
        case boost_error::protocol_error:
            return error::bad_stream;

#ifdef _MSC_VER
        case asio_error::timed_out:
#endif
        case boost_error::stream_timeout:
        case boost_error::timed_out:
            return error::channel_timeout;

        // file system errors
        case boost_error::cross_device_link:
        case boost_error::bad_file_descriptor:
        case boost_error::device_or_resource_busy:
        case boost_error::directory_not_empty:
        case boost_error::executable_format_error:
        case boost_error::file_exists:
        case boost_error::file_too_large:
        case boost_error::filename_too_long:
        case boost_error::invalid_seek:
        case boost_error::is_a_directory:
        case boost_error::no_space_on_device:
        case boost_error::no_such_device:
        case boost_error::no_such_device_or_address:
        case boost_error::read_only_file_system:
        // same as operation_would_block on non-windows
        //case boost_error::resource_unavailable_try_again:
        case boost_error::text_file_busy:
        case boost_error::too_many_files_open:
        case boost_error::too_many_files_open_in_system:
        case boost_error::too_many_links:
        case boost_error::too_many_symbolic_link_levels:
            return error::file_system;

        // unknown errors
        case boost_error::argument_list_too_long:
        case boost_error::argument_out_of_domain:
        case boost_error::function_not_supported:
        case boost_error::identifier_removed:
        case boost_error::inappropriate_io_control_operation:
        case boost_error::interrupted:
        case boost_error::invalid_argument:
        case boost_error::no_buffer_space:
        case boost_error::no_child_process:
        case boost_error::no_lock_available:
        case boost_error::no_such_process:
        case boost_error::not_a_directory:
        case boost_error::not_enough_memory:
        case boost_error::operation_would_block:
        case boost_error::resource_deadlock_would_occur:
        case boost_error::result_out_of_range:
        case boost_error::state_not_recoverable:
        case boost_error::value_too_large:
        default:
            return error::unknown;
    }
}

error_code_t posix_to_error_code(int ec) {
    // TODO(legacy): expand mapping for database scenario.
    switch (ec) {
        // protocol codes (from zeromq)
        case ENOBUFS:
        case ENOTSUP:
        case EPROTONOSUPPORT:
            return error::operation_failed;
        case ENETDOWN:
            return error::network_unreachable;
        case EADDRINUSE:
            return error::address_in_use;
        case EADDRNOTAVAIL:
            return error::resolve_failed;
        case ECONNREFUSED:
            return error::accept_failed;
        case EINPROGRESS:
            return error::channel_timeout;
            return error::bad_stream;
        case EAGAIN:
            return error::channel_timeout;
        case EFAULT:
            return error::bad_stream;
        case EINTR:
        case ENOTSOCK:
            return error::service_stopped;
        default:
            return error::unknown;
    }
}

} // namespace error
} // namespace kth
