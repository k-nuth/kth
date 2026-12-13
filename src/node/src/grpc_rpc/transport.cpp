// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/grpc_rpc/transport.hpp>

#include <algorithm>
#include <exception>
#include <future>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

#include <agrpc/asio_grpc.hpp>
#include <grpcpp/grpcpp.h>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/ip/address.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel_select.hpp>
#include <variant>

#include <asio/post.hpp>
#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <kth/infrastructure/formats/base_64.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/rpc/v1/node.grpc.pb.h>

namespace kth::node::grpc_rpc {

namespace {

namespace v1 = ::kth::rpc::v1;

// NOTIFY_WHEN_DONE lets a call learn that its client went away (or the server is
// shutting down) while the handler is still working.
struct call_traits : agrpc::DefaultServerRPCTraits {
    static constexpr bool NOTIFY_WHEN_DONE = true;
};

template <auto Request>
using call = agrpc::ServerRPC<Request, call_traits>;

using get_chain_info_call = call<&v1::NodeService::AsyncService::RequestGetChainInfo>;
using get_block_call = call<&v1::NodeService::AsyncService::RequestGetBlock>;
using get_transaction_call = call<&v1::NodeService::AsyncService::RequestGetTransaction>;
using submit_transaction_call = call<&v1::NodeService::AsyncService::RequestSubmitTransaction>;
using get_block_template_call = call<&v1::NodeService::AsyncService::RequestGetBlockTemplate>;
using get_block_template_light_call = call<&v1::NodeService::AsyncService::RequestGetBlockTemplateLight>;
using submit_block_call = call<&v1::NodeService::AsyncService::RequestSubmitBlock>;
using submit_block_light_call = call<&v1::NodeService::AsyncService::RequestSubmitBlockLight>;
using watch_mining_work_call = call<&v1::NodeService::AsyncService::RequestWatchMiningWork>;

grpc::StatusCode to_grpc(status_code code) {
    switch (code) {
        case status_code::invalid_argument: return grpc::StatusCode::INVALID_ARGUMENT;
        case status_code::not_found: return grpc::StatusCode::NOT_FOUND;
        case status_code::resource_exhausted: return grpc::StatusCode::RESOURCE_EXHAUSTED;
        case status_code::unavailable: return grpc::StatusCode::UNAVAILABLE;
        case status_code::aborted: return grpc::StatusCode::ABORTED;
        case status_code::internal: return grpc::StatusCode::INTERNAL;
        case status_code::already_exists: return grpc::StatusCode::ALREADY_EXISTS;
        case status_code::failed_precondition: return grpc::StatusCode::FAILED_PRECONDITION;
    }
    return grpc::StatusCode::INTERNAL;
}

grpc::Status to_grpc(rpc_status const& status) {
    return grpc::Status(to_grpc(status.code), status.message);
}

// The comparison time does not depend on where the strings first differ.
bool equal_constant_time(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    uint8_t difference = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        difference |= uint8_t(a[i] ^ b[i]);
    }
    return difference == 0;
}

int clamp_to_int(size_t value) {
    return int(std::min<size_t>(value, size_t(std::numeric_limits<int>::max())));
}

} // namespace

struct transport::impl {
    impl(transport& owner, std::string expected_authorization)
        : owner(owner)
        , expected_authorization(std::move(expected_authorization))
    {}

    // The server goes first: it must be down before the context that serves its
    // completion queue is destroyed.
    ~impl() {
        server.reset();
        grpc_context.reset();
    }

    transport& owner;
    std::string const expected_authorization;
    v1::NodeService::AsyncService service;
    std::unique_ptr<agrpc::GrpcContext> grpc_context;
    std::unique_ptr<grpc::Server> server;

    // The transport's thread's own: every call is admitted, served and
    // released on it.
    size_t in_flight{0};
    size_t streams_in_flight{0};
    bool shutting_down{false};
    ::asio::experimental::select_channel<std::monostate> shutdown_bell{1};
    // Started by the transport's thread, joined by the owner after that
    // thread ends.
    std::thread shutdown_thread;

    // On the transport's thread. Server::Shutdown waits for the calls this
    // thread serves to finish, so it cannot run here: it gets a thread of its
    // own. Once it returns the registrations end, the context runs dry and
    // the transport's thread ends.
    void begin_shutdown() {
        if (shutting_down) {
            return;
        }
        shutting_down = true;
        shutdown_bell.close();
        auto const deadline = std::chrono::system_clock::now() + owner.options_.shutdown_grace;
        shutdown_thread = std::thread([this, deadline] {
            server->Shutdown(deadline);
        });
    }

    [[nodiscard]]
    bool authorized(grpc::ServerContext const& context) const {
        auto const& metadata = context.client_metadata();
        auto const range = metadata.equal_range("authorization");
        for (auto it = range.first; it != range.second; ++it) {
            std::string_view const value(it->second.data(), it->second.size());
            if (equal_constant_time(value, expected_authorization)) {
                return true;
            }
        }
        return false;
    }

    // Take one of max_in_flight slots, or none: the admission decision for
    // every call, made before any work is started, on the transport's thread.
    [[nodiscard]]
    bool admit() {
        if (in_flight >= owner.options_.max_in_flight) {
            return false;
        }
        ++in_flight;
        return true;
    }

    [[nodiscard]]
    bool admit_stream() {
        if (streams_in_flight >= owner.options_.max_streams) {
            return false;
        }
        ++streams_in_flight;
        return true;
    }

    struct slot {
        explicit slot(size_t& counter) : counter(counter) {}
        ~slot() { --counter; }
        slot(slot const&) = delete;
        slot& operator=(slot const&) = delete;
        size_t& counter;
    };

    // A handler that throws is a failed call, not a failed server: the exception is
    // turned into a status here, before it can reach the race below.
    template <typename Request, typename Response>
    static ::asio::awaitable<result<Response>> invoke(handler<Request, Response> const& run,
        Request const& request)
    {
        try {
            co_return co_await run(request);
        } catch (std::exception const& error) {
            spdlog::error("[grpc] handler failed: {}", error.what());
        } catch (...) {
            spdlog::error("[grpc] handler failed with an unknown exception");
        }
        co_return std::unexpected(rpc_status{status_code::internal, "internal error"});
    }

    template <typename Call, typename Request, typename Response>
    ::asio::awaitable<void> serve(Call& rpc, Request& request,
        handler<Request, Response> const& run)
    {
        using namespace ::asio::experimental::awaitable_operators;

        if ( ! authorized(rpc.context())) {
            co_await rpc.finish_with_error(
                grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "missing or invalid authorization"),
                ::asio::use_awaitable);
            co_return;
        }

        if ( ! admit()) {
            co_await rpc.finish_with_error(
                grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                    "server is at its in-flight limit; retry later"),
                ::asio::use_awaitable);
            co_return;
        }
        slot const admitted(in_flight);

        if ( ! run) {
            co_await rpc.finish_with_error(
                grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "method has no handler"),
                ::asio::use_awaitable);
            co_return;
        }

        std::optional<result<Response>> outcome;
        bool call_ended = false;
        try {
            // The handler races the call's own end: a client that cancels or
            // disappears, or a server shutdown past its grace, cancels the handler
            // instead of leaving it to finish work nobody will read.
            auto raced = co_await (invoke<Request, Response>(run, request) || rpc.wait_for_done(::asio::use_awaitable));
            if (raced.index() == 0) {
                outcome.emplace(std::move(std::get<0>(raced)));
            } else {
                call_ended = true;
            }
        } catch (std::exception const& error) {
            spdlog::error("[grpc] handler failed: {}", error.what());
            outcome.emplace(std::unexpected(rpc_status{status_code::internal, "internal error"}));
        } catch (...) {
            spdlog::error("[grpc] handler failed with an unknown exception");
            outcome.emplace(std::unexpected(rpc_status{status_code::internal, "internal error"}));
        }

        if (call_ended || ! outcome) {
            co_return;
        }

        if ( ! *outcome) {
            co_await rpc.finish_with_error(to_grpc(outcome->error()), ::asio::use_awaitable);
            co_return;
        }

        auto const size = outcome->value().ByteSizeLong();
        if (size > owner.options_.max_response_bytes) {
            co_await rpc.finish_with_error(
                grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                    fmt::format("response of {} bytes exceeds the {} byte limit",
                        size, owner.options_.max_response_bytes)),
                ::asio::use_awaitable);
            co_return;
        }
        co_await rpc.finish(outcome->value(), grpc::Status::OK, ::asio::use_awaitable);
    }

    template <typename Request, typename Event>
    static ::asio::awaitable<result<void>> invoke_stream(
        stream_handler<Request, Event> const& run, Request const& request,
        stream_sink<Event> send)
    {
        std::string failure_msg;
        try {
            co_return co_await run(request, std::move(send));
        } catch (std::exception const& error) {
            failure_msg = error.what();
        } catch (...) {
            failure_msg = "unknown exception";
        }
        auto const cancelled =
            (co_await ::asio::this_coro::cancellation_state).cancelled() != ::asio::cancellation_type::none;
        if (cancelled) {
            co_return std::unexpected(rpc_status{status_code::unavailable, "cancelled"});
        }
        spdlog::error("[grpc] stream handler failed: {}", failure_msg);
        co_return std::unexpected(rpc_status{status_code::internal, "internal error"});
    }

    template <typename Call, typename Request, typename Event>
    ::asio::awaitable<void> serve_stream(Call& rpc, Request& request,
        stream_handler<Request, Event> const& run)
    {
        using namespace ::asio::experimental::awaitable_operators;

        if ( ! authorized(rpc.context())) {
            co_await rpc.finish(
                grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "missing or invalid authorization"),
                ::asio::use_awaitable);
            co_return;
        }

        if ( ! admit_stream()) {
            co_await rpc.finish(
                grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                    "server is at its stream limit; retry later"),
                ::asio::use_awaitable);
            co_return;
        }
        slot const admitted(streams_in_flight);

        if ( ! run) {
            co_await rpc.finish(
                grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "method has no handler"),
                ::asio::use_awaitable);
            co_return;
        }

        if (shutting_down) {
            co_await rpc.finish(
                grpc::Status(grpc::StatusCode::UNAVAILABLE, "server is shutting down"),
                ::asio::use_awaitable);
            co_return;
        }

        // Server-streaming ServerRPC has finish() (no finish_with_error), and
        // cancelling an in-flight write invokes ServerContext::TryCancel(),
        // after which no further operations may be started on the rpc.
        bool write_failed = false;
        bool write_cancelled = false;
        size_t oversized_bytes = 0;

        stream_sink<Event> send = [&](Event const& event) -> ::asio::awaitable<bool> {
            auto const size = event.ByteSizeLong();
            if (size > owner.options_.max_response_bytes) {
                oversized_bytes = size;
                co_return false;
            }
            if (shutting_down || rpc.is_done()) {
                co_return false;
            }
            struct write_guard {
                bool& cancelled;
                bool completed = false;
                ~write_guard() {
                    if ( ! completed) {
                        cancelled = true;
                    }
                }
            } guard{write_cancelled};
            auto const ok = co_await rpc.write(event, ::asio::use_awaitable);
            auto const aborted =
                (co_await ::asio::this_coro::cancellation_state).cancelled() != ::asio::cancellation_type::none;
            if (aborted) {
                write_cancelled = true;
            }
            guard.completed = true;
            if ( ! ok) {
                write_failed = true;
            }
            co_return ok && ! aborted;
        };

        enum class stream_end { client_done, server_shutdown };
        auto wait_shutdown = [this]() -> ::asio::awaitable<stream_end> {
            auto const executor = co_await ::asio::this_coro::executor;
            (void)co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(shutdown_bell)
            ).async_wait(executor, ::asio::experimental::channel_select_options{},
                std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            co_return stream_end::server_shutdown;
        };
        auto wait_end = [&]() -> ::asio::awaitable<stream_end> {
            auto end = co_await (rpc.wait_for_done(::asio::use_awaitable) || wait_shutdown());
            co_return end.index() == 0 ? stream_end::client_done : stream_end::server_shutdown;
        };

        std::optional<result<void>> outcome;
        std::optional<stream_end> end_reason;
        try {
            auto raced = co_await (invoke_stream<Request, Event>(run, request, std::move(send)) || wait_end());
            if (raced.index() == 0) {
                outcome.emplace(std::move(std::get<0>(raced)));
            } else {
                end_reason.emplace(std::get<1>(raced));
            }
        } catch (std::exception const& error) {
            spdlog::error("[grpc] stream handler failed: {}", error.what());
            outcome.emplace(std::unexpected(rpc_status{status_code::internal, "internal error"}));
        } catch (...) {
            spdlog::error("[grpc] stream handler failed with an unknown exception");
            outcome.emplace(std::unexpected(rpc_status{status_code::internal, "internal error"}));
        }

        if (end_reason) {
            if (*end_reason == stream_end::server_shutdown && ! write_failed && ! write_cancelled && ! rpc.is_done()) {
                co_await rpc.finish(
                    grpc::Status(grpc::StatusCode::UNAVAILABLE, "server is shutting down"),
                    ::asio::use_awaitable);
            }
            co_return;
        }

        if (shutting_down) {
            if ( ! write_failed && ! write_cancelled && ! rpc.is_done()) {
                co_await rpc.finish(
                    grpc::Status(grpc::StatusCode::UNAVAILABLE, "server is shutting down"),
                    ::asio::use_awaitable);
            }
            co_return;
        }

        if ( ! outcome || write_failed || write_cancelled || rpc.is_done()) {
            co_return;
        }

        if (oversized_bytes > owner.options_.max_response_bytes) {
            co_await rpc.finish(
                grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                    fmt::format("response of {} bytes exceeds the {} byte limit",
                        oversized_bytes, owner.options_.max_response_bytes)),
                ::asio::use_awaitable);
            co_return;
        }

        if ( ! *outcome) {
            co_await rpc.finish(to_grpc(outcome->error()), ::asio::use_awaitable);
            co_return;
        }
        co_await rpc.finish(grpc::Status::OK, ::asio::use_awaitable);
    }

    template <typename Call, typename Request, typename Response>
    ::asio::awaitable<void> register_method(handler<Request, Response> const& run) {
        co_await agrpc::register_awaitable_rpc_handler<Call>(
            *grpc_context, service,
            [this, &run](Call& rpc, typename Call::Request& request) {
                return serve<Call, Request, Response>(rpc, request, run);
            },
            ::asio::use_awaitable);
    }

    template <typename Call, typename Request, typename Event>
    ::asio::awaitable<void> register_stream(stream_handler<Request, Event> const& run) {
        co_await agrpc::register_awaitable_rpc_handler<Call>(
            *grpc_context, service,
            [this, &run](Call& rpc, typename Call::Request& request) {
                return serve_stream<Call, Request, Event>(rpc, request, run);
            },
            ::asio::use_awaitable);
    }

    ::asio::awaitable<void> run_background() {
        if (owner.handlers_.background) {
            co_await owner.handlers_.background(owner.stop_.get_token());
        }
    }

    ::asio::awaitable<void> serve_all() {
        using namespace ::asio::experimental::awaitable_operators;
        auto const& table = owner.handlers_;
        co_await (
            register_method<get_chain_info_call>(table.get_chain_info) &&
            register_method<get_block_call>(table.get_block) &&
            register_method<get_transaction_call>(table.get_transaction) &&
            register_method<submit_transaction_call>(table.submit_transaction) &&
            register_method<get_block_template_call>(table.get_block_template) &&
            register_method<get_block_template_light_call>(table.get_block_template_light) &&
            register_method<submit_block_call>(table.submit_block) &&
            register_method<submit_block_light_call>(table.submit_block_light) &&
            register_stream<watch_mining_work_call>(table.watch_mining_work) &&
            run_background());
    }
};

transport::transport(transport_options options, handlers service)
    : options_(std::move(options))
    , handlers_(std::move(service))
{}

transport::~transport() {
    stop();
    join();
    stop_callback_.reset();
}

void transport::on_stop::operator()() const {
    // Posting to a GrpcContext is safe from any thread. One that ran dry
    // never runs this, and there is nothing left to shut down.
    auto* const state = owner->impl_.get();
    ::asio::post(*state->grpc_context, [state] { state->begin_shutdown(); });
}

bool transport::set_credentials(std::string user, std::string password) {
    if (started_ || stop_.stop_requested()) {
        return false;
    }
    options_.user = std::move(user);
    options_.password = std::move(password);
    return true;
}

std::expected<uint16_t, std::string> transport::start() {
    if (stop_.stop_requested()) {
        return std::unexpected(std::string("the gRPC transport was stopped before it started"));
    }
    if (started_) {
        return std::unexpected(std::string("the gRPC transport is already started"));
    }

    // Everything refusable is refused before a socket exists.
    if (options_.user.empty() && options_.password.empty()) {
        return std::unexpected(std::string("the gRPC transport requires credentials"));
    }
    if (options_.max_in_flight == 0) {
        return std::unexpected(std::string("max_in_flight must be at least 1"));
    }
    if (options_.max_streams == 0) {
        return std::unexpected(std::string("max_streams must be at least 1"));
    }
    std::error_code address_error;
    auto const address = ::asio::ip::make_address(options_.bind, address_error);
    if (address_error) {
        return std::unexpected(fmt::format("rpc.bind '{}' is not an IP address literal: {}",
            options_.bind, address_error.message()));
    }
    if ( ! address.is_loopback()) {
        return std::unexpected(fmt::format("rpc.bind '{}' is not a loopback address: the gRPC "
            "transport is plaintext and refuses to expose the node's API and credentials beyond "
            "this host", options_.bind));
    }

    auto const credentials = options_.user + ":" + options_.password;
    auto expected = "Basic " + encode_base64(byte_span(
        reinterpret_cast<uint8_t const*>(credentials.data()), credentials.size()));

    auto built = std::make_unique<impl>(*this, std::move(expected));

    auto const endpoint = address.is_v6() ? fmt::format("[{}]:{}", options_.bind, options_.port)
                                         : fmt::format("{}:{}", options_.bind, options_.port);
    int selected_port = 0;
    grpc::ServerBuilder builder;
    // Without this a second node could silently share the port on Linux.
    builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    builder.SetMaxReceiveMessageSize(clamp_to_int(options_.max_request_bytes));
    builder.SetMaxSendMessageSize(clamp_to_int(options_.max_response_bytes));
    builder.AddListeningPort(endpoint, grpc::InsecureServerCredentials(), &selected_port);
    builder.RegisterService(&built->service);
    built->grpc_context = std::make_unique<agrpc::GrpcContext>(builder.AddCompletionQueue());
    built->server = builder.BuildAndStart();
    if ( ! built->server || selected_port == 0) {
        return std::unexpected(fmt::format("failed to listen on {} (is the port in use?)", endpoint));
    }

    impl_ = std::move(built);
    port_ = uint16_t(selected_port);
    started_ = true;

    ::asio::co_spawn(*impl_->grpc_context, impl_->serve_all(), [](std::exception_ptr error) {
        if (error) {
            try {
                std::rethrow_exception(error);
            } catch (std::exception const& e) {
                spdlog::error("[grpc] service registration ended with an error: {}", e.what());
            } catch (...) {
                spdlog::error("[grpc] service registration ended with an unknown error");
            }
        }
    });

    grpc_thread_ = std::thread([state = impl_.get()] {
        state->grpc_context->run();
    });
    // A stop already asked for runs the callback here, at once.
    stop_callback_.emplace(stop_.get_token(), on_stop{this});

    spdlog::info("[grpc] listening on {} (plaintext, loopback only, authenticated)", endpoint);
    return port_;
}

void transport::stop() {
    stop_.request_stop();
}

void transport::join() {
    if (grpc_thread_.joinable()) {
        grpc_thread_.join();
    }
    // Started on the transport's thread, which has ended.
    if (impl_ && impl_->shutdown_thread.joinable()) {
        impl_->shutdown_thread.join();
    }
    joined_ = true;
}

size_t transport::read_counter(size_t impl::* member) const {
    if ( ! impl_) {
        return 0;
    }
    // Asking a thread that has ended would wait for ever; joined, its count is
    // this thread's to read.
    if (joined_) {
        return impl_.get()->*member;
    }
    std::promise<size_t> answer;
    auto counted = answer.get_future();
    ::asio::post(*impl_->grpc_context, [state = impl_.get(), member, &answer] {
        answer.set_value(state->*member);
    });
    return counted.get();
}

size_t transport::in_flight() const {
    return read_counter(&impl::in_flight);
}

size_t transport::streams_in_flight() const {
    return read_counter(&impl::streams_in_flight);
}

} // namespace kth::node::grpc_rpc
