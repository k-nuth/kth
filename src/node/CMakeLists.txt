# Copyright (c) 2016-present Knuth Project developers.
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

cmake_minimum_required(VERSION 3.20)

project(node VERSION 0 LANGUAGES CXX C)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/KthRpcBackend.cmake)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ENABLE_SHARED "" OFF)
option(ENABLE_POSITION_INDEPENDENT_CODE "Enable POSITION_INDEPENDENT_CODE property" ON)
option(DB_READONLY_MODE "Readonly DB mode enabled." OFF)
option(JUST_KTH_SOURCES "Just Knuth source code to be linted." OFF)
option(STATISTICS "Collect statistics." OFF)

option(GLOBAL_BUILD "" ON)

if (DB_READONLY_MODE)
  message(STATUS "Knuth: Readonly DB mode enabled")
  add_definitions(-DKTH_DB_READONLY)
endif()

if (JUST_KTH_SOURCES)
  message(STATUS "Knuth: Just Knuth source code to be linted: enabled")
endif()

if (STATISTICS)
  add_definitions(-DKTH_STATISTICS_ENABLED)
endif()

add_definitions(-DKTH_MICROARCHITECTURE_STR="${MARCH_ID}")
set(MARCH_ID "" CACHE STRING "Specify the Microarchitecture ID (x86_64|...).")
message( STATUS "Knuth: Compiling for Microarchitecture ID ${MARCH_ID}")

add_definitions(-DKTH_MARCH_NAMES_FULL_STR="${MARCH_NAMES_FULL_STR}")
set(MARCH_NAMES_FULL_STR "" CACHE STRING "String with full list of CPU instructions/extensions.")
message( STATUS "Knuth: Built for CPU instructions/extensions: ${MARCH_NAMES_FULL_STR}")

message( STATUS "Knuth: CONAN_CXX_FLAGS ${CONAN_CXX_FLAGS}")
message( STATUS "Knuth: CONAN_C_FLAGS ${CONAN_C_FLAGS}")

set(CURRENCY "BCH" CACHE STRING "Specify the Cryptocurrency (BCH|BTC|LTC).")

if (${CURRENCY} STREQUAL "BCH")
  add_definitions(-DKTH_CURRENCY_BCH)
  add_definitions(-DKTH_CURRENCY_SYMBOL_STR="BCH")
  add_definitions(-DKTH_CURRENCY_STR="Bitcoin Cash")
elseif (${CURRENCY} STREQUAL "BTC")
  add_definitions(-DKTH_CURRENCY_BTC)
  add_definitions(-DKTH_CURRENCY_SYMBOL_STR="BTC")
  add_definitions(-DKTH_CURRENCY_STR="Bitcoin Legacy")
elseif (${CURRENCY} STREQUAL "LTC")
  add_definitions(-DKTH_CURRENCY_LTC)
  add_definitions(-DKTH_CURRENCY_SYMBOL_STR="LTC")
  add_definitions(-DKTH_CURRENCY_STR="Litecoin")
else()
  message(FATAL_ERROR "Invalid Cryptocurrency: ${CURRENCY}")
endif()

message(STATUS "Knuth: Cryptocurrency: ${CURRENCY}")

# --------------------------------------------------------------------------------
string(TIMESTAMP KTH_NODE_BUILD_TIMESTAMP "%s" UTC)
message(STATUS "KTH_NODE_BUILD_TIMESTAMP: ${KTH_NODE_BUILD_TIMESTAMP}")
add_definitions(-DKTH_NODE_BUILD_TIMESTAMP=${KTH_NODE_BUILD_TIMESTAMP})
# --------------------------------------------------------------------------------



if (NOT GLOBAL_BUILD)
  find_package(blockchain REQUIRED)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten" OR KTH_BROWSER_NODE)
    find_package(network REQUIRED)
  endif()
endif()

include(CheckCXXCompilerFlag)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CMAKE_CURRENT_SOURCE_DIR}/ci_utils/cmake)
include(KnuthTools)

if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  # set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -matomics -mbulk-memory")
  _add_cxx_compile_flag(-matomics _has_matomics_flag)
  _add_cxx_compile_flag(-mbulk-memory _has_mbulk_memory_flag)
endif()

if (NOT MSVC)
  _add_c_compile_flag(-Wall _has_all_warning_flag)
else()
  _add_c_compile_flag(-W4 _has_all_warning_flag)
  add_definitions(-D_SCL_SECURE_NO_WARNINGS)
  add_definitions(-D_CRT_SECURE_NO_WARNINGS)
endif()

if (NOT MSVC)
  _add_c_compile_flag(-Wextra _has_extra_warning_flag)
endif()

_add_c_compile_flag(-Wpedantic _has_pedantic_warning_flag)
if (_has_pedantic_warning_flag)
  _add_c_compile_flag(-pedantic _has_pedantic_flag)
endif()

_add_cxx_compile_flag(-Wno-missing-braces _has_no_missing_braces_warning_flag)
_add_cxx_compile_flag(-Wno-mismatched-tags _has_no_mismatched_tags_warning_flag)
_add_c_compile_flag(-Wno-deprecated-declarations _has_no_deprecated_declarations_warning_flag)
_add_link_flag(-fstack-protector _has_stack_protector_flag)
_add_link_flag(-fstack-protector-all _has_stack_protector_all_flag)
_add_cxx_compile_flag(-fvisibility-hidden _has_visibility_hidden_flag)
_add_cxx_compile_flag(-fvisibility-inlines-hidden _has_visibility_inlines_hidden_flag)

if (MSVC)
  add_definitions(-D_WIN32_WINNT=0x0600)
endif()

# Build
# ------------------------------------------------------------------------------

set(MODE STATIC)
if (ENABLE_SHARED)
  set(MODE SHARED)
endif()

set(kth_sources_just_legacy
  src/configuration.cpp
  src/executor/executor_info.cpp
  src/parser.cpp
  src/settings.cpp
  src/user_agent.cpp
)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/full_node.cpp
    src/detail/configured_peers.cpp
    src/detail/block_announcements.cpp
    src/detail/fee_filter.cpp
    src/detail/header_ingest.cpp
    src/detail/header_walk.cpp
    src/detail/header_walk_tasks.cpp
    src/detail/local_admission_tasks.cpp
    src/detail/tx_announcements.cpp
    src/detail/tx_relay.cpp
    src/executor/executor.cpp

    # P2P node orchestration (moved from the network module: it bridges
    # networking and the blockchain, which only the node module depends on).
    src/p2p_node.cpp
    src/handlers/chain_data.cpp
    src/p2p_websocket.cpp
    src/detail/ws_discovery_task.cpp
    src/handlers/ping.cpp
    src/handlers/pong.cpp

    # CSP-based sync system
    src/sync/chunk_coordinator.cpp
    src/sync/header_tasks.cpp
    src/sync/download_ownership.cpp
    src/sync/block_tasks.cpp
    src/sync/orchestrator.cpp
    src/sync/reorg.cpp
    src/sync/tip_announcement.cpp
    src/sync/compact_blocks.cpp

    # Mining helpers shared by the JSON-RPC server and other template consumers.
    src/mining/job_store.cpp
    src/mining/block_submit.cpp
    src/mining/work_changes.cpp
  )
endif()

# A browser node compiles what an ordinary WebAssembly node does, plus the
# headers-only client and the network layer it runs on.
if(KTH_BROWSER_NODE)
  list(APPEND kth_sources_just_legacy src/header_sync.cpp)
endif()

# Optional JSON-RPC server (llhttp transport). Compiled only when KTH_WITH_RPC is
# set (conan option rpc=jsonrpc) and never for WebAssembly.
if(KTH_WITH_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/rpc/json.cpp
    src/rpc/dispatch.cpp
    src/rpc/mining.cpp
    src/rpc/query.cpp
    src/rpc/methods.cpp
    src/rpc/server.cpp
  )
endif()

# Optional gRPC + Protobuf server (conan option rpc=grpc), never for WebAssembly.
# The schema in proto/ is compiled at build time with protoc and grpc_cpp_plugin,
# which must be runnable on the BUILD machine (conan puts the build-context
# tool_requires on PATH; override with -DKTH_PROTOC= / -DKTH_GRPC_CPP_PLUGIN=).
if(KTH_WITH_GRPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  find_package(gRPC CONFIG REQUIRED)
  find_package(protobuf CONFIG REQUIRED)
  find_package(asio-grpc CONFIG REQUIRED)
  find_program(KTH_PROTOC NAMES protoc NO_CMAKE_FIND_ROOT_PATH REQUIRED)
  find_program(KTH_GRPC_CPP_PLUGIN NAMES grpc_cpp_plugin NO_CMAKE_FIND_ROOT_PATH REQUIRED)

  set(kth_proto_root ${CMAKE_CURRENT_LIST_DIR}/proto)
  set(kth_proto_file ${kth_proto_root}/kth/rpc/v1/node.proto)
  set(kth_proto_gen ${CMAKE_CURRENT_BINARY_DIR}/generated)
  set(kth_proto_outputs
    ${kth_proto_gen}/kth/rpc/v1/node.pb.cc
    ${kth_proto_gen}/kth/rpc/v1/node.pb.h
    ${kth_proto_gen}/kth/rpc/v1/node.grpc.pb.cc
    ${kth_proto_gen}/kth/rpc/v1/node.grpc.pb.h)
  add_custom_command(
    OUTPUT ${kth_proto_outputs}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${kth_proto_gen}
    COMMAND ${KTH_PROTOC}
            --proto_path=${kth_proto_root}
            --cpp_out=${kth_proto_gen}
            --grpc_out=${kth_proto_gen}
            --plugin=protoc-gen-grpc=${KTH_GRPC_CPP_PLUGIN}
            ${kth_proto_file}
    DEPENDS ${kth_proto_file}
    COMMENT "Generating kth.rpc.v1 protobuf and gRPC sources"
    VERBATIM)

  # One generation step shared by every target that compiles the output, so
  # parallel builds never run protoc twice into the same files.
  add_custom_target(kth_node_proto DEPENDS ${kth_proto_outputs})

  # Generated code is not ours to lint: keep its warnings out of the build.
  if(MSVC)
    set_source_files_properties(${kth_proto_outputs} PROPERTIES COMPILE_OPTIONS "/W0")
  else()
    set_source_files_properties(${kth_proto_outputs} PROPERTIES COMPILE_OPTIONS "-w")
  endif()

  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/grpc_rpc/transport.cpp
    src/grpc_rpc/chain_handlers.cpp
    src/grpc_rpc/server.cpp
    ${kth_proto_outputs}
  )
endif()

# Optional Cap'n Proto RPC server (KJ transport thread + asio owner). Compiled
# only for rpc=capnproto and never for WebAssembly. The generated schema code is
# appended below, once CapnProto has been found.
if(KTH_WITH_CAPNPROTO_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  find_package(CapnProto REQUIRED)

  # Generate into the build tree. Schemas are compiled by the *build machine's*
  # capnp/capnpc-c++: CapnProtoMacros.cmake takes them from PATH when
  # cross-compiling (Conan's tool_requires supplies them), otherwise from the
  # package next to the library.
  set(KTH_CAPNP_SCHEMA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/schema)
  set(KTH_CAPNP_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/capnp_gen)
  file(MAKE_DIRECTORY ${KTH_CAPNP_GEN_DIR})
  set(CAPNPC_SRC_PREFIX ${KTH_CAPNP_SCHEMA_DIR})
  set(CAPNPC_OUTPUT_DIR ${KTH_CAPNP_GEN_DIR})
  capnp_generate_cpp(kth_capnp_sources kth_capnp_headers
    ${KTH_CAPNP_SCHEMA_DIR}/kth/rpc/v1/chain.capnp)

  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/capnp_rpc/chain_reader.cpp
    src/capnp_rpc/kj_service.cpp
    src/capnp_rpc/server.cpp
    ${kth_capnp_sources}
  )
endif()

if (NOT JUST_KTH_SOURCES)
  set(kth_sources
    ${kth_sources_just_legacy}
  )
endif()

set(kth_sources
  ${kth_sources}
  ${kth_sources_just_kth}
)

set(kth_headers
  include/kth/node.hpp
  include/kth/node/p2p_node.hpp
  include/kth/node/handlers/chain_data.hpp
  include/kth/node/handlers/ping.hpp
  include/kth/node/handlers/pong.hpp
  include/kth/node/configuration.hpp
  include/kth/node/user_agent.hpp
  include/kth/node/executor/executor.hpp
  include/kth/node/executor/executor_info.hpp
  include/kth/node/define.hpp
  include/kth/node/settings.hpp
  include/kth/node/full_node.hpp
  include/kth/node/parser.hpp

  # Mining helpers shared by the JSON-RPC server and other template consumers.
  include/kth/node/mining/job_store.hpp
  include/kth/node/mining/block_submit.hpp
  include/kth/node/mining/work_changes.hpp

  # Optional JSON-RPC server (compiled only when KTH_WITH_RPC is set).
  include/kth/node/rpc/error.hpp
  include/kth/node/rpc/json.hpp
  include/kth/node/rpc/dispatch.hpp
  include/kth/node/rpc/mining.hpp
  include/kth/node/rpc/query.hpp
  include/kth/node/rpc/chain_progress.hpp
  include/kth/node/rpc/tx_refusal.hpp
  include/kth/node/rpc/server.hpp

  # Optional gRPC server (compiled only when KTH_WITH_GRPC is set).
  include/kth/node/grpc_rpc/transport.hpp
  include/kth/node/grpc_rpc/chain_handlers.hpp
  include/kth/node/grpc_rpc/server.hpp

  # Optional Cap'n Proto RPC server (compiled only for rpc=capnproto).
  include/kth/node/capnp_rpc/reader.hpp
  include/kth/node/capnp_rpc/server.hpp

  # CSP-based sync system
  include/kth/node/sync.hpp
  include/kth/node/sync/messages.hpp
  include/kth/node/sync/chunk_coordinator.hpp
  include/kth/node/sync/header_tasks.hpp
  include/kth/node/sync/block_tasks.hpp
  include/kth/node/sync/orchestrator.hpp
  include/kth/node/sync/tip_announcement.hpp
  include/kth/node/sync/compact_blocks.hpp
)

if(KTH_BROWSER_NODE)
  list(APPEND kth_headers include/kth/node/header_sync.hpp)
endif()

add_library(${PROJECT_NAME} ${MODE} ${kth_sources} ${kth_headers})
add_library(${PROJECT_NAME}::${PROJECT_NAME} ALIAS ${PROJECT_NAME})
if(TARGET kth_node_proto)
  add_dependencies(${PROJECT_NAME} kth_node_proto)
endif()
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX CXX_STANDARD 23 CXX_STANDARD_REQUIRED TRUE)


if (ENABLE_POSITION_INDEPENDENT_CODE)
  set_property(TARGET ${PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
endif(ENABLE_POSITION_INDEPENDENT_CODE)

target_include_directories(${PROJECT_NAME} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)

if (NOT ENABLE_SHARED)
  target_compile_definitions(${PROJECT_NAME} PUBLIC -DKND_STATIC)
  # Note: Conan should propagate KB_STATIC and KN_STATIC from blockchain and network components
  # target_compile_definitions(${PROJECT_NAME} PUBLIC -DKB_STATIC -DKN_STATIC)
endif()

if (NOT MSVC)
  target_compile_definitions(${PROJECT_NAME} PUBLIC -DSYSCONFDIR=\"${SYSCONFDIR}\")
endif()

target_link_libraries(${PROJECT_NAME} PUBLIC blockchain::blockchain)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten" OR KTH_BROWSER_NODE)
  target_link_libraries(${PROJECT_NAME} PUBLIC network::network)
endif()

if (MINGW)
  target_link_libraries(${PROJECT_NAME} PUBLIC ws2_32 wsock32)
endif()

# Serving wallets that load a bloom filter (BIP37). An optional feature: built
# only when asked for (docs/optional-features.md).
if(KTH_WITH_BLOOM_FILTERS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_BLOOM_FILTERS)
  target_sources(${PROJECT_NAME} PRIVATE
    src/detail/bloom_filters.cpp
    include/kth/node/detail/bloom_filters.hpp)
endif()

# Stratum V2 for pools and miners. An optional feature: built only when asked
# for (docs/optional-features.md).
if(KTH_WITH_SV2 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_SV2)
  target_sources(${PROJECT_NAME} PRIVATE
    src/sv2/framing.cpp
    src/sv2/primitives.cpp
    src/sv2/messages.cpp
    src/sv2/connection.cpp
    src/sv2/noise.cpp
    src/sv2/noise_credentials.cpp
    src/sv2/template_provider.cpp
    src/sv2/mining_messages.cpp
    src/sv2/mining_session.cpp
    src/sv2/jd_settings.cpp
    src/sv2/jd_failover.cpp
    src/sv2/jd_connection.cpp
    src/sv2/jd_session.cpp
    src/sv2/jd_messages.cpp
    src/sv2/jd_declaration.cpp
    src/sv2/jd_client.cpp
    src/mining/work.cpp
    include/kth/node/detail/noise_file.hpp
    include/kth/node/sv2/feature.hpp
    include/kth/node/sv2/framing.hpp
    include/kth/node/sv2/primitives.hpp
    include/kth/node/sv2/messages.hpp
    include/kth/node/sv2/connection.hpp
    include/kth/node/sv2/noise.hpp
    include/kth/node/sv2/noise_credentials.hpp
    include/kth/node/sv2/template_provider.hpp
    include/kth/node/sv2/mining_messages.hpp
    include/kth/node/sv2/mining_session.hpp
    include/kth/node/sv2/jd_settings.hpp
    include/kth/node/sv2/jd_failover.hpp
    include/kth/node/sv2/jd_connection.hpp
    include/kth/node/sv2/jd_session.hpp
    include/kth/node/sv2/jd_messages.hpp
    include/kth/node/sv2/jd_declaration.hpp
    include/kth/node/sv2/jd_client.hpp
    include/kth/node/mining/work.hpp)
endif()

# Serving compact block filters to light wallets (Neutrino, BIP157/158). An
# optional feature: built only when asked for (docs/optional-features.md).
if(KTH_WITH_NEUTRINO AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_sources(${PROJECT_NAME} PRIVATE
    src/detail/compact_filter_store.cpp
    src/detail/compact_filters.cpp
    include/kth/node/detail/compact_filter_store.hpp
    include/kth/node/detail/compact_filters.hpp)
endif()

# JSON-RPC server: link the llhttp HTTP parser and enable the feature macro.
if(KTH_WITH_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  find_package(llhttp REQUIRED)
  target_link_libraries(${PROJECT_NAME} PUBLIC llhttp::llhttp)
  target_compile_definitions(${PROJECT_NAME} PUBLIC -DKTH_WITH_RPC)
endif()

# gRPC server: link the foreign runtime, enable the feature macro, and expose the
# generated protobuf headers (kth/rpc/v1/node.pb.h) to this target and its users.
if(KTH_WITH_GRPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_link_libraries(${PROJECT_NAME} PUBLIC
    gRPC::grpc++_unsecure protobuf::libprotobuf asio-grpc::asio-grpc)
  target_include_directories(${PROJECT_NAME} PUBLIC
    $<BUILD_INTERFACE:${kth_proto_gen}>)
  target_compile_definitions(${PROJECT_NAME} PUBLIC
    KTH_WITH_GRPC KTH_ASIO_STANDALONE ASIO_STANDALONE)
endif()

# Cap'n Proto RPC: link the KJ/capnp runtime and enable the feature macro. The
# generated schema headers (kth/rpc/v1/chain.capnp.h) are public: they are what
# a client compiles against, so they are installed with the other headers.
if(KTH_WITH_CAPNPROTO_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_link_libraries(${PROJECT_NAME} PUBLIC CapnProto::capnp-rpc)
  target_compile_definitions(${PROJECT_NAME} PUBLIC
    KTH_WITH_CAPNPROTO_RPC KTH_ASIO_STANDALONE ASIO_STANDALONE)
  target_include_directories(${PROJECT_NAME} PUBLIC
    $<BUILD_INTERFACE:${KTH_CAPNP_GEN_DIR}>
    $<INSTALL_INTERFACE:include>)
  target_include_directories(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
endif()

_group_sources(${PROJECT_NAME} "${CMAKE_CURRENT_LIST_DIR}")

# Smoke client for the gRPC API: talks to a running node through the generated
# stubs only, so it links no node code.
if(KTH_WITH_GRPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  add_executable(kth-grpc-smoke-client examples/grpc_smoke_client.cpp ${kth_proto_outputs})
  set_target_properties(kth-grpc-smoke-client PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED TRUE)
  add_dependencies(kth-grpc-smoke-client kth_node_proto)
  target_include_directories(kth-grpc-smoke-client PRIVATE ${kth_proto_gen})
  find_package(fmt REQUIRED)
  target_link_libraries(kth-grpc-smoke-client PRIVATE gRPC::grpc++_unsecure protobuf::libprotobuf fmt::fmt-header-only)
endif()

# Tests
# ------------------------------------------------------------------------------
# Skip tests for WebAssembly (Catch2 incompatible with shared-memory/threads)
if (ENABLE_TEST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  enable_testing()
  find_package(Catch2 3 REQUIRED)

  add_executable(kth_node_test
          test/user_agent.cpp
          test/chain_view.cpp
          test/chunk_coordinator.cpp
          test/fatal_shutdown.cpp
          test/mempool_admission.cpp
          test/mempool_connect_wiring.cpp
          test/download_supervisor.cpp
          test/download_ownership.cpp
          test/body_range_extension.cpp
          test/body_range_reopen.cpp
          test/body_range_genesis_checkpoint.cpp
          test/connected_tip_remainder.cpp
          test/utxo_build_remainder.cpp
          test/resume_stored_bodies.cpp
          test/resume_stored_bodies_decision.cpp
          test/directory_probe.cpp
          test/executor_lifecycle.cpp
          test/internal_shutdown_exit.cpp
          test/scope_action.cpp
          test/bip30_integration.cpp
          test/header_durability.cpp
          test/utxo_batch_atomicity.cpp
          test/utxo_build_wake.cpp
          test/validated_finality.cpp
          test/fatal_outside_window.cpp
          test/slow_sync_ordering.cpp
          test/reorg_cycle.cpp
          test/block_reads.cpp
          test/chain_data.cpp
          test/tip_announcement.cpp
          test/compact_blocks.cpp
          test/reorg_deferred_sweep.cpp
          test/reorg_stale_chunk_drop.cpp
          test/reorg_storage_wakeup.cpp
          test/select_sync.cpp
          test/configuration.cpp
          test/full_validation.cpp
          test/in_place_directory.cpp
        test/full_node_network.cpp
          test/template_prevout_refresh.cpp
          test/p2p_websocket_config.cpp
          test/header_walk.cpp
          test/header_ingest.cpp
          test/block_announcements.cpp
          test/tx_relay.cpp
          test/fee_filter.cpp
          test/tx_announcements.cpp
          test/header_tip_block_sync.cpp
          test/header_announcement_attribution.cpp
          test/local_block_admission.cpp
          test/local_admission_tasks.cpp
          test/result_bridge.cpp
          test/stored_chunks.cpp
          test/local_admission_range.cpp
          test/main.cpp
          test/node.cpp
          test/configured_peers.cpp
          test/p2p_node.cpp
          test/p2p_connection_close.cpp
          test/outbound_retry.cpp
          test/self_announcement.cpp
          test/p2p_status_timer.cpp
          test/sync_decisions.cpp
          test/mining_job_store.cpp
          test/mining_block_submit.cpp
          test/mining_work_changes.cpp
          test/settings.cpp)

  # JSON-RPC unit tests build only when the server is compiled in.
  if(KTH_WITH_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_sources(kth_node_test PRIVATE
      test/rpc_json.cpp test/rpc_mining.cpp test/rpc_query.cpp test/rpc_dispatch.cpp
      test/rpc_server.cpp)
  endif()

  # gRPC transport tests run a real generated client against the real transport.
  if(KTH_WITH_GRPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_sources(kth_node_test PRIVATE
      test/grpc_transport.cpp test/grpc_chain_handlers.cpp test/grpc_full_node.cpp test/grpc_cookie.cpp test/grpc_real_chain.cpp)
  endif()

  # Cap'n Proto RPC tests drive the real transport with generated clients.
  if(KTH_WITH_CAPNPROTO_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_sources(kth_node_test PRIVATE test/capnp_rpc.cpp)

    # Client example; built here so API drift in the generated headers fails CI.
    add_executable(kth_capnp_chain_client examples/capnp_chain_client.cpp)
    target_link_libraries(kth_capnp_chain_client PRIVATE ${PROJECT_NAME})
  endif()

  add_executable(kth_p2p_close_test test/p2p_connection_close.cpp)
  target_link_libraries(kth_p2p_close_test PRIVATE ${PROJECT_NAME} Catch2::Catch2WithMain)
  target_include_directories(kth_p2p_close_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test)
  target_compile_definitions(kth_p2p_close_test PRIVATE KTH_NODE_TEST_BINARY="$<TARGET_FILE:kth_p2p_close_test>")
  add_test(NAME kth_p2p_close_test COMMAND kth_p2p_close_test)

  add_executable(kth_ws_config_test test/p2p_websocket_config.cpp)
  target_link_libraries(kth_ws_config_test PRIVATE ${PROJECT_NAME} Catch2::Catch2WithMain)
  target_include_directories(kth_ws_config_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test)
  add_test(NAME kth_ws_config_test COMMAND kth_ws_config_test)

  if(KTH_WITH_WEBSOCKET)
    add_executable(kth_ws_fixture test/websocket_fixture.cpp)
    target_link_libraries(kth_ws_fixture PRIVATE ${PROJECT_NAME})
  endif()

  target_include_directories(kth_node_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)

  target_link_libraries(kth_node_test PUBLIC ${PROJECT_NAME})
  target_link_libraries(kth_node_test PRIVATE Catch2::Catch2WithMain)

  # test/executor_lifecycle.cpp runs some of its own cases as subprocesses: the
  # failure it pins is abnormal termination, which cannot be observed from inside
  # the process it terminates. This is how those cases find the binary to re-run.
  target_compile_definitions(kth_node_test PRIVATE
    KTH_NODE_TEST_BINARY="$<TARGET_FILE:kth_node_test>")

  # Compile the real refresh worker with a test-only entry observer and TSan.
  # Keep the observer out of production, and keep this focused instrumentation
  # separate from a full sanitizer build. The runner consumes Makefiles recipes.
  string(FIND "${CMAKE_CXX_FLAGS}" "-fsanitize=address" _kth_node_asan_flags)
  if(ENABLE_TSAN_TESTS AND Python3_Interpreter_FOUND AND UNIX
     AND CURRENCY STREQUAL "BCH" AND CMAKE_GENERATOR STREQUAL "Unix Makefiles"
     AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND _kth_node_asan_flags EQUAL -1)
    add_test(NAME kth_template_cancellation_owner
      COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/check_template_cancellation.py ${CMAKE_BINARY_DIR})
    set_tests_properties(kth_template_cancellation_owner PROPERTIES TIMEOUT 600)
  endif()

  _group_sources(kth_node_test "${CMAKE_CURRENT_LIST_DIR}/test")

  # The tests of an optional feature are an executable of their own, so that
  # its workflow builds and runs them and nothing else.
  if(KTH_WITH_NEUTRINO AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_node_neutrino_test
      test/compact_filter_store.cpp
      test/compact_filters.cpp)
    target_include_directories(kth_node_neutrino_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_node_neutrino_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_node_neutrino_test PRIVATE Catch2::Catch2WithMain)
  endif()
  if(KTH_WITH_SOCKS5 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_node_socks5_test
      test/socks5.cpp)
    target_include_directories(kth_node_socks5_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_node_socks5_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_node_socks5_test PRIVATE Catch2::Catch2WithMain)
  endif()
  if(KTH_WITH_I2P AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_node_i2p_test
      test/i2p.cpp)
    target_include_directories(kth_node_i2p_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_node_i2p_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_node_i2p_test PRIVATE Catch2::Catch2WithMain)
    # Some cases run as subprocesses of this executable (child_process_harness.hpp).
    target_compile_definitions(kth_node_i2p_test PRIVATE
      KTH_NODE_TEST_BINARY="$<TARGET_FILE:kth_node_i2p_test>")
  endif()
  if(KTH_WITH_BLOOM_FILTERS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_node_bloom_filters_test
      test/bloom_filters.cpp)
    target_include_directories(kth_node_bloom_filters_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_node_bloom_filters_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_node_bloom_filters_test PRIVATE Catch2::Catch2WithMain)
  endif()

  if(KTH_WITH_SV2 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_node_sv2_test
      test/sv2_framing.cpp
      test/sv2_primitives.cpp
      test/sv2_messages.cpp
      test/sv2_configuration.cpp
      test/sv2_connection.cpp
      test/sv2_full_node.cpp
      test/sv2_noise.cpp
      test/sv2_noise_credentials.cpp
      test/sv2_template_provider.cpp
      test/sv2_mining.cpp
      test/sv2_mining_session.cpp
      test/sv2_mining_work.cpp
      test/sv2_jd_settings.cpp
      test/sv2_jd_failover.cpp
      test/sv2_jd_connection.cpp
      test/sv2_jd_session.cpp
      test/sv2_jd_messages.cpp
      test/sv2_jd_work.cpp
      test/sv2_jd_declaration.cpp
      test/sv2_jd_client.cpp)
    target_include_directories(kth_node_sv2_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_node_sv2_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_node_sv2_test PRIVATE Catch2::Catch2WithMain)
    # test/sv2_full_node.cpp runs a node in a child process, as
    # test/executor_lifecycle.cpp does: this is how it finds the binary.
    target_compile_definitions(kth_node_sv2_test PRIVATE
      KTH_NODE_TEST_BINARY="$<TARGET_FILE:kth_node_sv2_test>")
  endif()

  include(CTest)
  kth_register_tests(kth_node_test TIMEOUT 600)
  if(TARGET kth_node_sv2_test)
    kth_register_tests(kth_node_sv2_test TIMEOUT 600)
  endif()
  if(TARGET kth_node_bloom_filters_test)
    kth_register_tests(kth_node_bloom_filters_test TIMEOUT 600)
  endif()
  if(TARGET kth_node_neutrino_test)
    kth_register_tests(kth_node_neutrino_test TIMEOUT 600)
  endif()
  if(TARGET kth_node_socks5_test)
    kth_register_tests(kth_node_socks5_test TIMEOUT 600)
  endif()
  if(TARGET kth_node_i2p_test)
    kth_register_tests(kth_node_i2p_test TIMEOUT 600)
  endif()

  # README C++ snippet checks disabled: v1.0 switched the public API
  # to coroutines (start/run/stop/join), so the legacy start_chain /
  # chain().fetch_last_height / close snippet no longer compiles. Re-enable
  # once README.md and the snippet have been rewritten for the new API.
  # add_executable(kth_readme_cpp_compile_check test/readme_cpp_compile_check.cpp)
  # target_link_libraries(kth_readme_cpp_compile_check PRIVATE ${PROJECT_NAME})
  # add_executable(kth_readme_cpp_runtime test/readme_cpp_runtime.cpp)
  # target_link_libraries(kth_readme_cpp_runtime PRIVATE ${PROJECT_NAME})
  # Temporarily disabled — see issue #342. After `100% tests passed`
  # the docker exec the runner uses disappears ~19 min later and the
  # step ends with `Process completed with exit code 1`. The executable
  # still builds so any drift in public symbols still fails the build.
  # Re-enable once #342 isolates the root cause. Original rationale for
  # the test-properties below is preserved for when it goes back on:
  #
  # add_test(NAME kth_readme_cpp_runtime COMMAND kth_readme_cpp_runtime)
  # # Spins up a full `kth::node::full_node` instance with an LMDB
  # # chain database and a network thread pool — peak memory is
  # # large enough that ctest scheduling it concurrently with other
  # # tests on the GHA hosted runner (7 GB ceiling) tipped the
  # # post-merge master CI into runner-OOM kills since 2026-05-03.
  # # PROCESSORS 4 reserves the full CPU slot count, so ctest
  # # serialises this against every other test on a 4-core runner
  # # without forcing the rest of the suite to run serially.
  # set_tests_properties(kth_readme_cpp_runtime PROPERTIES
  #     TIMEOUT 60
  #     PROCESSORS 4
  #     RUN_SERIAL TRUE)

  # Chunk coordinator simulation tool
  add_executable(chunk_sim tools/chunk_sim.cpp)
  target_link_libraries(chunk_sim PRIVATE ${PROJECT_NAME})
endif()



# Install
# ------------------------------------------------------------------------------

include(GNUInstallDirs)
install(TARGETS ${PROJECT_NAME}
    EXPORT ${PROJECT_NAME}-targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
# `detail/` is internal: helpers the tests in this tree include by path so a
# decision worth testing on its own does not have to become a public symbol.
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        PATTERN "detail" EXCLUDE)

# gRPC backend: the public headers include the generated protobuf messages, so
# those are installed with it, and the schema is exported for other languages.
if(KTH_WITH_GRPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  install(FILES ${kth_proto_gen}/kth/rpc/v1/node.pb.h ${kth_proto_gen}/kth/rpc/v1/node.grpc.pb.h
          DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/kth/rpc/v1)
  install(FILES ${kth_proto_file}
          DESTINATION ${CMAKE_INSTALL_DATADIR}/kth/proto/kth/rpc/v1)
endif()

if(KTH_WITH_CAPNPROTO_RPC AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  # Generated C++ for clients, and the schema itself for other languages.
  install(DIRECTORY ${KTH_CAPNP_GEN_DIR}/kth DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
          FILES_MATCHING PATTERN "*.capnp.h")
  install(FILES ${KTH_CAPNP_SCHEMA_DIR}/kth/rpc/v1/chain.capnp
          DESTINATION ${CMAKE_INSTALL_DATADIR}/kth/schema/kth/rpc/v1)
endif()

# Generate and install a CMake package configuration file
install(EXPORT ${PROJECT_NAME}-targets
    FILE ${PROJECT_NAME}-config.cmake
    NAMESPACE ${PROJECT_NAME}::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
)

if (ENABLE_TEST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  add_executable(kth_node_bench_coinbase_merkle bench/coinbase_merkle_branch.cpp)
  target_link_libraries(kth_node_bench_coinbase_merkle PRIVATE ${PROJECT_NAME})
endif()
