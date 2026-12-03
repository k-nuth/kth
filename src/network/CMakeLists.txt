# Copyright (c) 2016-present Knuth Project developers.
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

cmake_minimum_required(VERSION 3.20)

project(network VERSION 0 LANGUAGES CXX C)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ENABLE_SHARED "" OFF)
option(ENABLE_POSITION_INDEPENDENT_CODE "Enable POSITION_INDEPENDENT_CODE property" ON)

option(GLOBAL_BUILD "" ON)


set(MARCH_ID "" CACHE STRING "Specify the Microarchitecture ID (x86_64|...).")
message( STATUS "Knuth: Compiling for Microarchitecture ID ${MARCH_ID}")

message( STATUS "Knuth: CONAN_CXX_FLAGS ${CONAN_CXX_FLAGS}")
message( STATUS "Knuth: CONAN_C_FLAGS ${CONAN_C_FLAGS}")

set(CURRENCY "BCH" CACHE STRING "Specify the Cryptocurrency (BCH|BTC|LTC).")

if (${CURRENCY} STREQUAL "BCH")
  add_definitions(-DKTH_CURRENCY_BCH)
elseif (${CURRENCY} STREQUAL "BTC")
  add_definitions(-DKTH_CURRENCY_BTC)
elseif (${CURRENCY} STREQUAL "LTC")
  add_definitions(-DKTH_CURRENCY_LTC)
else()
  message(FATAL_ERROR "Invalid Cryptocurrency: ${CURRENCY}")
endif()

message(STATUS "Knuth: Cryptocurrency: ${CURRENCY}")

if (NOT GLOBAL_BUILD)
  find_package(domain REQUIRED)
endif()


include(CheckCXXCompilerFlag)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CMAKE_CURRENT_SOURCE_DIR}/ci_utils/cmake)
include(KnuthTools)


if (MINGW)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wa,-mbig-obj")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wa,-mbig-obj")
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


# Modern coroutine-based headers (KEEP)
set(kth_headers
  include/kth/network/banlist.hpp
  include/kth/network/define.hpp
  include/kth/network/net_permissions.hpp
  include/kth/network/peer_record.hpp
  include/kth/network/peer_database.hpp
  include/kth/network/peer_session.hpp
  include/kth/network/peer_identity.hpp
  include/kth/network/tx_inventory.hpp
  include/kth/network/peer_manager.hpp
  include/kth/network/protocols_coro.hpp
  include/kth/network/settings.hpp
  include/kth/network.hpp
  include/kth/network/hosts.hpp  # Legacy - will be replaced by peer_database

  # Message handlers (one per message type)

  # =========================================================================
  # LEGACY FILES - MOVED TO deprecated/ FOLDER
  # These files have been moved to src/network/deprecated/ and marked
  # with DEPRECATED headers. They are kept for reference during migration.
  # See doc/asio.md for migration details.
  # =========================================================================
  # Legacy core headers - MOVED TO deprecated/
  # deprecated/acceptor.hpp
  # deprecated/channel.hpp
  # deprecated/connector.hpp
  # deprecated/message_subscriber.hpp
  # deprecated/p2p.hpp
  # deprecated/proxy.hpp
  # Legacy sessions - MOVED TO deprecated/sessions/
  # deprecated/sessions/session.hpp
  # deprecated/sessions/session_batch.hpp
  # deprecated/sessions/session_inbound.hpp
  # deprecated/sessions/session_manual.hpp
  # deprecated/sessions/session_outbound.hpp
  # deprecated/sessions/session_seed.hpp
  # Legacy protocols - MOVED TO deprecated/protocols/
  # deprecated/protocols/protocol.hpp
  # deprecated/protocols/protocol_events.hpp
  # deprecated/protocols/protocol_timer.hpp
  # deprecated/protocols/protocol_address_31402.hpp
  # deprecated/protocols/protocol_ping_31402.hpp
  # deprecated/protocols/protocol_ping_60001.hpp
  # deprecated/protocols/protocol_reject_70002.hpp
  # deprecated/protocols/protocol_seed_31402.hpp
  # deprecated/protocols/protocol_version_31402.hpp
  # deprecated/protocols/protocol_version_70002.hpp
)

# Modern coroutine-based sources (KEEP)
set(kth_sources
  src/banlist.cpp
  src/net_permissions.cpp
  src/ws_discovery.cpp
  src/peer_database.cpp
  src/peer_session.cpp
  src/tx_inventory.cpp
  src/peer_manager.cpp
  src/protocols_coro.cpp
  src/settings.cpp
  src/hosts.cpp  # Legacy - will be replaced by peer_database

  # Message handlers (one per message type)

  # =========================================================================
  # LEGACY FILES - MOVED TO deprecated/ FOLDER
  # These files have been moved to src/network/deprecated/ and marked
  # with DEPRECATED headers. They are kept for reference during migration.
  # See doc/asio.md for migration details.
  # =========================================================================
  # Legacy core - MOVED TO deprecated/
  # deprecated/acceptor.cpp
  # deprecated/channel.cpp
  # deprecated/connector.cpp
  # deprecated/message_subscriber.cpp
  # deprecated/p2p.cpp
  # deprecated/proxy.cpp
  # Legacy sessions - MOVED TO deprecated/sessions/
  # deprecated/sessions/session.cpp
  # deprecated/sessions/session_batch.cpp
  # deprecated/sessions/session_inbound.cpp
  # deprecated/sessions/session_manual.cpp
  # deprecated/sessions/session_outbound.cpp
  # deprecated/sessions/session_seed.cpp
  # Legacy protocols - MOVED TO deprecated/protocols/
  # deprecated/protocols/protocol.cpp
  # deprecated/protocols/protocol_events.cpp
  # deprecated/protocols/protocol_timer.cpp
  # deprecated/protocols/protocol_address_31402.cpp
  # deprecated/protocols/protocol_ping_31402.cpp
  # deprecated/protocols/protocol_ping_60001.cpp
  # deprecated/protocols/protocol_reject_70002.cpp
  # deprecated/protocols/protocol_seed_31402.cpp
  # deprecated/protocols/protocol_version_31402.cpp
  # deprecated/protocols/protocol_version_70002.cpp
)

add_library(${PROJECT_NAME} ${MODE} ${kth_sources} ${kth_headers})
add_library(${PROJECT_NAME}::${PROJECT_NAME} ALIAS ${PROJECT_NAME})
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX CXX_STANDARD 23 CXX_STANDARD_REQUIRED TRUE)


if (ENABLE_POSITION_INDEPENDENT_CODE)
  set_property(TARGET ${PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
endif(ENABLE_POSITION_INDEPENDENT_CODE)

target_include_directories(${PROJECT_NAME} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)

if (NOT ENABLE_SHARED)
    target_compile_definitions(${PROJECT_NAME} PUBLIC -DKN_STATIC)
endif()

target_link_libraries(${PROJECT_NAME} PUBLIC domain::domain)

# simdjson for JSON parsing in peer_database
find_package(simdjson REQUIRED)
target_link_libraries(${PROJECT_NAME} PUBLIC simdjson::simdjson)

# Outbound connections through a SOCKS5 proxy. An optional feature: built only
# when asked for (docs/optional-features.md). Not in the browser node, whose
# connections are the browser's.
if(KTH_WITH_SOCKS5 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_SOCKS5)
    target_sources(${PROJECT_NAME} PRIVATE
        src/socks5.cpp
        include/kth/network/socks5.hpp)
endif()

# I2P peers through the SAM bridge of a router. An optional feature: built only when
# asked for (docs/optional-features.md). Not in the browser node.
if(KTH_WITH_I2P AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_I2P)
    target_sources(${PROJECT_NAME} PRIVATE
        src/sam.cpp
        include/kth/network/sam.hpp)
endif()

if(KTH_WITH_WEBSOCKET)
    find_package(wslay 1.1.1 REQUIRED)
    target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_WEBSOCKET)
    target_sources(${PROJECT_NAME} PRIVATE src/websocket_transport.cpp)
    target_link_libraries(${PROJECT_NAME} PRIVATE wslay)
endif()

if (MINGW)
  target_link_libraries(${PROJECT_NAME} PUBLIC ws2_32 wsock32)
endif()

_group_sources(${PROJECT_NAME} "${CMAKE_CURRENT_LIST_DIR}")

# Tests
# ------------------------------------------------------------------------------
# Skip tests for WebAssembly (Catch2 incompatible with shared-memory/threads)
if (ENABLE_TEST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  enable_testing()
  find_package(Catch2 3 REQUIRED)

  add_executable(kth_network_test
    test/message_waits.cpp
    test/peer_database.cpp
    test/peer_manager.cpp
    test/peer_session.cpp
    test/protocols_coro.cpp
    test/ws_discovery.cpp
    test/ws_negotiation.cpp
  )

  target_include_directories(kth_network_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)

  target_link_libraries(kth_network_test PUBLIC ${PROJECT_NAME})
  target_link_libraries(kth_network_test PRIVATE Catch2::Catch2WithMain)

  _group_sources(kth_network_test "${CMAKE_CURRENT_LIST_DIR}/test")

  include(CTest)
  kth_register_tests(kth_network_test TEST_SPEC "~[integration]")

  # The tests of an optional feature are an executable of their own, so that
  # its workflow builds and runs them and nothing else.
  if (KTH_WITH_SOCKS5 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_network_socks5_test
      test/socks5.cpp)
    target_include_directories(kth_network_socks5_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_network_socks5_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_network_socks5_test PRIVATE Catch2::Catch2WithMain)
    kth_register_tests(kth_network_socks5_test)
  endif()
  if (KTH_WITH_I2P AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_network_i2p_test
      test/sam.cpp)
    target_include_directories(kth_network_i2p_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_network_i2p_test PUBLIC ${PROJECT_NAME})
    target_link_libraries(kth_network_i2p_test PRIVATE Catch2::Catch2WithMain)
    kth_register_tests(kth_network_i2p_test)
  endif()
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
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# Generate and install a CMake package configuration file
install(EXPORT ${PROJECT_NAME}-targets
    FILE ${PROJECT_NAME}-config.cmake
    NAMESPACE ${PROJECT_NAME}::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
)


if(ENABLE_TEST AND KTH_WITH_WEBSOCKET AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    add_executable(kth_ws_transport_test test/websocket_transport.cpp)
    target_link_libraries(kth_ws_transport_test PRIVATE network Catch2::Catch2WithMain)
    add_test(NAME kth_ws_transport_test COMMAND kth_ws_transport_test)
endif()
