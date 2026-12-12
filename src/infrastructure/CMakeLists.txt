# Copyright (c) 2016-present Knuth Project developers.
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

cmake_minimum_required(VERSION 3.20)

project(infrastructure VERSION 0 LANGUAGES CXX C)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(KTH_SHA256_DISPATCH "runtime" CACHE STRING "SHA-256 selection: runtime or compile_time")
set_property(CACHE KTH_SHA256_DISPATCH PROPERTY STRINGS runtime compile_time)
if(NOT KTH_SHA256_DISPATCH MATCHES "^(runtime|compile_time)$")
    message(FATAL_ERROR "KTH_SHA256_DISPATCH must be runtime or compile_time")
endif()

option(ENABLE_SHARED "" OFF)
option(KTH_WASM_SIMD "Enable SIMD128 Base64 kernels for WebAssembly" ON)
option(KTH_WASM_CODEC_TESTS "Build standalone WebAssembly codec checks" OFF)
option(GLOBAL_BUILD "" ON)
option(ENABLE_POSITION_INDEPENDENT_CODE "Enable POSITION_INDEPENDENT_CODE property" ON)
option(WITH_EXAMPLES "Compile with examples." OFF)
option(WITH_ICU "Compile with International Components for Unicode." OFF)
option(KTH_WITH_PNG "Compile with Libpng support." OFF)
option(KTH_WITH_QRENCODE "Compile with QREncode." OFF)
option(KTH_ASIO_STANDALONE "Use standalone Asio instead of Boost.Asio" ON)
option(JUST_KTH_SOURCES "Just Knuth source code to be linted." OFF)


if (WITH_ICU)
  add_definitions(-DWITH_ICU)
endif()

if (KTH_WITH_PNG)
  add_definitions(-DKTH_WITH_PNG)
endif()

if (KTH_WITH_QRENCODE)
  add_definitions(-DKTH_WITH_QRENCODE)
endif()

if (KTH_ASIO_STANDALONE)
  add_definitions(-DKTH_ASIO_STANDALONE)
  add_definitions(-DASIO_STANDALONE)
endif()


if (JUST_KTH_SOURCES)
  message(STATUS "Knuth: Just Knuth source code to be linted: enabled")
endif()


set(MICROARCHITECTURE "x86_64" CACHE STRING "Specify the Microarchitecture (x86_64|...).")
message( STATUS "Knuth: Compiling for ${MICROARCHITECTURE}")

set(MARCH_ID "" CACHE STRING "Specify the Microarchitecture ID (x86_64|...).")
message( STATUS "Knuth: Compiling for Microarchitecture ID ${MARCH_ID}")

message( STATUS "Knuth: CONAN_CXX_FLAGS ${CONAN_CXX_FLAGS}")
message( STATUS "Knuth: CONAN_C_FLAGS ${CONAN_C_FLAGS}")

set(Boost_DEBUG ON)


find_package(Threads REQUIRED)

if (NOT GLOBAL_BUILD)
  find_package(secp256k1 REQUIRED)
endif()

set(KTH_SIGNATURE_VERIFICATION "secp256k1" CACHE STRING "Signature verification: secp256k1 | secp256k1_turbo")
if (KTH_SIGNATURE_VERIFICATION STREQUAL "secp256k1_turbo")
  add_definitions(-DKTH_SIGVERIFY_TURBO_BATCH)
  if (NOT TARGET secp256k1-turbo::secp256k1-turbo)
    find_package(secp256k1-turbo REQUIRED)
  endif()
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  # Boost.Program_options is gone — the CLI is now built on CLI11.
  find_package(Boost COMPONENTS thread REQUIRED)
else()
  find_package(Boost REQUIRED)
endif()

find_package(CLI11 REQUIRED)

find_package(fmt REQUIRED)
find_package(spdlog REQUIRED)
find_package(ctre REQUIRED)
find_package(GMP REQUIRED)

if (WITH_ICU)
  find_package(ICU COMPONENTS uc REQUIRED)
endif()

if (KTH_WITH_PNG)
  find_package(PNG REQUIRED)
endif()

if (KTH_WITH_QRENCODE)
  find_package(libqrencode REQUIRED)
endif()

if (KTH_ASIO_STANDALONE)
  find_package(asio REQUIRED)
endif()

# jemalloc support for memory tracking
option(KTH_WITH_JEMALLOC "Use jemalloc for memory allocation" OFF)
if (KTH_WITH_JEMALLOC)
  find_package(jemalloc REQUIRED)
  add_definitions(-DKTH_WITH_JEMALLOC)
endif()

include(CheckCXXCompilerFlag)

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CMAKE_CURRENT_SOURCE_DIR}/ci_utils/cmake)
include(KnuthTools)

# Unicode conversion on all platforms; native Base64 also uses this backend.
find_package(simdutf REQUIRED)

if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  if(KTH_WASM_SIMD)
    set_property(SOURCE src/formats/base_64.cpp APPEND PROPERTY COMPILE_OPTIONS "-msimd128")
  else()
    set_property(SOURCE src/formats/base_64.cpp APPEND PROPERTY COMPILE_DEFINITIONS KTH_DISABLE_WASM_SIMD)
  endif()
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

set(MODE STATIC)
if (ENABLE_SHARED)
  set(MODE SHARED)
endif()

set(kth_sources_just_legacy
        src/machine/number.cpp
        src/machine/big_number.cpp

        src/config/authority.cpp
        src/config/base16.cpp
        src/config/base2.cpp
        src/config/base58.cpp
        src/config/base64.cpp
        src/config/checkpoint.cpp
        src/config/endpoint.cpp
        src/config/hash160.cpp
        src/config/hash256.cpp


        src/config/sodium.cpp

        src/error.cpp

        src/formats/base_10.cpp
        src/formats/base_16.cpp
        src/formats/base_58.cpp
        src/formats/base_64.cpp
        src/formats/base_85.cpp

        src/math/checksum.cpp
        src/math/crypto.cpp
        src/math/elliptic_curve.cpp
        src/math/hash.cpp
        src/math/hash_batch.cpp
        src/math/hash_dispatch.cpp
        src/math/secp256k1_initializer.cpp
        src/math/secp256k1_initializer.hpp
        src/math/sip_hash.cpp

        src/math/external/aes256.h
        src/math/external/crypto_scrypt.h
        src/math/external/hmac_sha256.h
        src/math/external/hmac_sha512.h
        src/math/external/lax_der_parsing.h
        src/math/external/pbkdf2_sha256.h
        src/math/external/pkcs5_pbkdf2.h
        src/math/external/ripemd160.h
        # src/math/external/scrypt.h
        src/math/external/sha1.h
        src/math/external/sha256.h
        src/math/external/sha512.h
        src/math/external/zeroize.h
        src/math/external/aes256.c
        src/math/external/crypto_scrypt.c
        src/math/external/hmac_sha256.c
        src/math/external/hmac_sha512.c
        src/math/external/lax_der_parsing.c
        src/math/external/pbkdf2_sha256.c
        src/math/external/pkcs5_pbkdf2.c
        src/math/external/ripemd160.c
        src/math/external/sha1.c
        src/math/external/sha256.c
        src/math/external/sha512.c
        src/math/external/zeroize.c

        src/message/message_tools.cpp
        src/message/network_address.cpp

        src/unicode/console_streambuf.cpp
        src/unicode/ifstream.cpp
        src/unicode/ofstream.cpp
        src/unicode/unicode.cpp
        src/unicode/unicode_istream.cpp
        src/unicode/unicode_ostream.cpp
        src/unicode/unicode_streambuf.cpp

        src/utility/conditional_lock.cpp
        src/utility/flush_lock.cpp
        src/utility/interprocess_lock.cpp
        src/utility/monitor.cpp
        src/utility/prioritized_mutex.cpp
        src/utility/scope_lock.cpp

        src/utility/sequential_lock.cpp
        src/utility/stats.cpp
        src/utility/string.cpp
        src/utility/system_memory.cpp
        src/utility/thread.cpp


        src/wallet/uri.cpp

        src/utility/pseudo_random.cpp
    )

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}

    src/utility/deadline.cpp
    src/utility/socket.cpp

    src/utility/duration_jitter.cpp
  )
endif()


set(kth_sources_just_legacy
  ${kth_sources_just_legacy}
  src/log/sink.cpp
)

if (KTH_WITH_PNG)
  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/utility/png.cpp
  )
endif()

if (KTH_WITH_QRENCODE)
  set(kth_sources_just_legacy
    ${kth_sources_just_legacy}
    src/wallet/qrcode.cpp
  )
endif()

set(kth_sources_just_knuth
    # src/math/external/scrypt.cpp
    # src/math/external/scrypt-sse2.cpp
)

if (NOT JUST_KTH_SOURCES)
  set(kth_sources
    ${kth_sources_just_legacy}
  )
endif()

set(kth_sources ${kth_sources} ${kth_sources_just_knuth})

set(kth_headers
    include/kth/infrastructure/compiler_constraints.hpp
    include/kth/infrastructure/compat.h
    include/kth/infrastructure/expect.hpp
    include/kth/infrastructure/compat.hpp
    include/kth/infrastructure/constants.hpp
    include/kth/infrastructure/concepts.hpp
    include/kth/infrastructure/define.hpp
    include/kth/infrastructure/error.hpp
    include/kth/infrastructure/handlers.hpp
    include/kth/infrastructure/path.hpp

    include/kth/infrastructure/machine/number.hpp
    include/kth/infrastructure/machine/sighash_algorithm.hpp
    include/kth/infrastructure/machine/script_version.hpp

    include/kth/infrastructure/config/authority.hpp
    include/kth/infrastructure/config/base2.hpp
    include/kth/infrastructure/config/base16.hpp
    include/kth/infrastructure/config/base58.hpp
    include/kth/infrastructure/config/base64.hpp
    include/kth/infrastructure/config/checkpoint.hpp
    include/kth/infrastructure/config/directory.hpp
    include/kth/infrastructure/config/endpoint.hpp
    include/kth/infrastructure/config/hash160.hpp
    include/kth/infrastructure/config/hash256.hpp
    include/kth/infrastructure/config/sodium.hpp

    include/kth/infrastructure/formats/bitcoin.hpp
    include/kth/infrastructure/impl/formats/base_64_wasm.hpp
    include/kth/infrastructure/impl/formats/base_64.ipp
    include/kth/infrastructure/impl/formats/base_10.ipp
    include/kth/infrastructure/utility/fixed_string.hpp
    include/kth/infrastructure/formats/base_10.hpp
    include/kth/infrastructure/formats/base_16.hpp
    include/kth/infrastructure/formats/base_58.hpp
    include/kth/infrastructure/formats/base_64.hpp
    include/kth/infrastructure/formats/base_85.hpp

    include/kth/infrastructure/impl/formats/base_16.ipp
    include/kth/infrastructure/impl/formats/base_58.ipp

    include/kth/infrastructure/impl/math/checksum.ipp
    include/kth/infrastructure/impl/math/hash.ipp

    include/kth/infrastructure/impl/machine/number.ipp

    include/kth/infrastructure/math/checksum.hpp
    include/kth/infrastructure/math/crypto.hpp
    include/kth/infrastructure/math/elliptic_curve.hpp
    include/kth/infrastructure/math/hash.hpp
    include/kth/infrastructure/math/murmur_hash.hpp
    include/kth/infrastructure/math/sip_hash.hpp
    include/kth/infrastructure/math/uint256.hpp

    include/kth/infrastructure/impl/utility/collection.ipp
    include/kth/infrastructure/impl/utility/data.ipp
    include/kth/infrastructure/impl/utility/serializer.ipp
    include/kth/infrastructure/impl/utility/track.ipp

    include/kth/infrastructure/message/message_tools.hpp

    include/kth/infrastructure/unicode/console_streambuf.hpp
    include/kth/infrastructure/unicode/file_lock.hpp
    include/kth/infrastructure/unicode/ifstream.hpp
    include/kth/infrastructure/unicode/ofstream.hpp
    include/kth/infrastructure/unicode/unicode.hpp
    include/kth/infrastructure/unicode/unicode_istream.hpp
    include/kth/infrastructure/unicode/unicode_ostream.hpp
    include/kth/infrastructure/unicode/unicode_streambuf.hpp

    include/kth/infrastructure/utility/asio.hpp
    include/kth/infrastructure/utility/assert.hpp
    include/kth/infrastructure/utility/atomic.hpp
    include/kth/infrastructure/utility/binary.hpp
    include/kth/infrastructure/utility/bit_reader.hpp
    include/kth/infrastructure/utility/bit_writer.hpp
    include/kth/infrastructure/utility/byte_reader.hpp
    include/kth/infrastructure/utility/byte_writer.hpp
    include/kth/infrastructure/utility/collection.hpp
    include/kth/infrastructure/utility/color.hpp
    include/kth/infrastructure/utility/conditional_lock.hpp
    include/kth/infrastructure/utility/data.hpp
    include/kth/infrastructure/utility/deadline.hpp
    include/kth/infrastructure/utility/decorator.hpp
    include/kth/infrastructure/utility/enable_shared_from_base.hpp
    include/kth/infrastructure/utility/endian.hpp
    include/kth/infrastructure/utility/exceptions.hpp
    include/kth/infrastructure/utility/flush_lock.hpp
    include/kth/infrastructure/utility/interprocess_lock.hpp
    include/kth/infrastructure/utility/monitor.hpp
    include/kth/infrastructure/utility/noncopyable.hpp
    include/kth/infrastructure/utility/prioritized_mutex.hpp

    include/kth/infrastructure/utility/duration_jitter.hpp
    include/kth/infrastructure/utility/pseudo_random.hpp
    include/kth/infrastructure/utility/reader.hpp
    include/kth/infrastructure/utility/salted_hashers.hpp
    include/kth/infrastructure/utility/scope_lock.hpp
    include/kth/infrastructure/utility/sequential_lock.hpp
    include/kth/infrastructure/utility/serializer.hpp
    include/kth/infrastructure/utility/socket.hpp
    include/kth/infrastructure/utility/string.hpp
    include/kth/infrastructure/utility/system_memory.hpp
    include/kth/infrastructure/utility/thread.hpp
    include/kth/infrastructure/utility/threadpool.hpp
    include/kth/infrastructure/utility/timer.hpp
    include/kth/infrastructure/utility/track.hpp
    include/kth/infrastructure/utility/writer.hpp
    include/kth/infrastructure/utility/async_channel.hpp
    include/kth/infrastructure/utility/awaitable_helpers.hpp
    include/kth/infrastructure/utility/coroutine_config.hpp

    include/kth/infrastructure/wallet/uri.hpp

    include/kth/infrastructure.hpp

)

if (KTH_WITH_PNG)
  set(kth_headers
    ${kth_headers}
    include/kth/infrastructure/utility/png.hpp
  )
endif()

if (KTH_WITH_QRENCODE)
  set(kth_headers
    ${kth_headers}
    include/kth/infrastructure/wallet/qrcode.hpp
  )
endif()

# =============================================================================
# Bitcoin Core SHA256 (third-party) - compiled directly into infrastructure
# =============================================================================
set(bitcoin_core_crypto_sources
    third-party/bitcoin-core/crypto/sha256.cpp
)

if(NOT MSVC)
    include(CheckCXXSourceCompiles)

    # Check for SSE4.1 intrinsics
    set(SSE41_CXXFLAGS -msse4.1)
    set(CMAKE_REQUIRED_FLAGS "${SSE41_CXXFLAGS}")
    check_cxx_source_compiles("
        #include <immintrin.h>
        int main() {
            __m128i a = _mm_set1_epi32(0);
            __m128i b = _mm_set1_epi32(1);
            __m128i r = _mm_blend_epi16(a, b, 0xFF);
            return _mm_extract_epi32(r, 3);
        }
    " HAVE_SSE41)
    unset(CMAKE_REQUIRED_FLAGS)

    # Check for AVX2 intrinsics
    set(AVX2_CXXFLAGS -mavx -mavx2)
    list(JOIN AVX2_CXXFLAGS " " CMAKE_REQUIRED_FLAGS)
    check_cxx_source_compiles("
        #include <immintrin.h>
        int main() {
            __m256i l = _mm256_set1_epi32(0);
            return _mm256_extract_epi32(l, 7);
        }
    " HAVE_AVX2)
    unset(CMAKE_REQUIRED_FLAGS)

    # Check for x86 SHA-NI intrinsics
    set(X86_SHANI_CXXFLAGS -msse4 -msha)
    list(JOIN X86_SHANI_CXXFLAGS " " CMAKE_REQUIRED_FLAGS)
    check_cxx_source_compiles("
        #include <immintrin.h>
        int main() {
            __m128i i = _mm_set1_epi32(0);
            __m128i j = _mm_set1_epi32(1);
            __m128i k = _mm_set1_epi32(2);
            return _mm_extract_epi32(_mm_sha256rnds2_epu32(i, j, k), 0);
        }
    " HAVE_X86_SHANI)
    unset(CMAKE_REQUIRED_FLAGS)

    # Check for ARMv8 SHA-NI intrinsics (Apple Silicon, ARM64 Linux)
    set(ARM_SHANI_CXXFLAGS -march=armv8-a+crypto)
    set(CMAKE_REQUIRED_FLAGS "${ARM_SHANI_CXXFLAGS}")
    check_cxx_source_compiles("
        #include <arm_neon.h>
        int main() {
            uint32x4_t a, b, c;
            vsha256h2q_u32(a, b, c);
            vsha256hq_u32(a, b, c);
            vsha256su0q_u32(a, b);
            vsha256su1q_u32(a, b, c);
        }
    " HAVE_ARM_SHANI)
    unset(CMAKE_REQUIRED_FLAGS)
endif()

# SSE4.1 (for SHA256D64 4-way)
if(HAVE_SSE41)
    list(APPEND bitcoin_core_crypto_sources
        third-party/bitcoin-core/crypto/sha256_sse41.cpp
    )
    set_property(SOURCE third-party/bitcoin-core/crypto/sha256_sse41.cpp
        PROPERTY COMPILE_OPTIONS ${SSE41_CXXFLAGS}
    )

    # SSE4 transform (only on x86_64)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
        list(APPEND bitcoin_core_crypto_sources
            third-party/bitcoin-core/crypto/sha256_sse4.cpp
        )
        set_property(SOURCE third-party/bitcoin-core/crypto/sha256_sse4.cpp
            PROPERTY COMPILE_OPTIONS ${SSE41_CXXFLAGS}
        )
    endif()
endif()

# AVX2 (for SHA256D64 8-way)
if(HAVE_AVX2)
    list(APPEND bitcoin_core_crypto_sources
        third-party/bitcoin-core/crypto/sha256_avx2.cpp
    )
    set_property(SOURCE third-party/bitcoin-core/crypto/sha256_avx2.cpp
        PROPERTY COMPILE_OPTIONS ${AVX2_CXXFLAGS}
    )
endif()

# x86 SHA-NI
if(HAVE_X86_SHANI)
    list(APPEND bitcoin_core_crypto_sources
        third-party/bitcoin-core/crypto/sha256_x86_shani.cpp
    )
    set_property(SOURCE third-party/bitcoin-core/crypto/sha256_x86_shani.cpp
        PROPERTY COMPILE_OPTIONS ${SSE41_CXXFLAGS} ${X86_SHANI_CXXFLAGS}
    )
    # The batch of messages through the same instructions.
    list(APPEND bitcoin_core_crypto_sources
        src/math/hash_batch_x86_shani.cpp
    )
    # No more than what sha256d_batch_x86_shani_usable asks the processor
    # for: X86_SHANI_CXXFLAGS would also allow SSE4.2.
    set_property(SOURCE src/math/hash_batch_x86_shani.cpp
        PROPERTY COMPILE_OPTIONS ${SSE41_CXXFLAGS} -msha
    )
endif()

# ARM SHA-NI (Apple Silicon, ARM64)
if(HAVE_ARM_SHANI)
    list(APPEND bitcoin_core_crypto_sources
        third-party/bitcoin-core/crypto/sha256_arm_shani.cpp
    )
    set_property(SOURCE third-party/bitcoin-core/crypto/sha256_arm_shani.cpp
        PROPERTY COMPILE_OPTIONS ${ARM_SHANI_CXXFLAGS}
    )
endif()

set(kth_sources ${kth_sources} ${bitcoin_core_crypto_sources})

# =============================================================================
# Main library
# =============================================================================
if (KTH_WITH_HYBRID_SIGNATURES)
    set(kth_sources ${kth_sources} src/math/slhdsa.cpp)
    set(kth_headers ${kth_headers} include/kth/infrastructure/math/slhdsa.hpp)
endif()

add_library(${PROJECT_NAME} ${MODE} ${kth_sources} ${kth_headers})
add_library(${PROJECT_NAME}::${PROJECT_NAME} ALIAS ${PROJECT_NAME})
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX CXX_STANDARD 23 CXX_STANDARD_REQUIRED TRUE)

if (ENABLE_POSITION_INDEPENDENT_CODE)
    set_property(TARGET ${PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
endif(ENABLE_POSITION_INDEPENDENT_CODE)

target_include_directories(${PROJECT_NAME} PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third-party/bitcoin-core>
  $<INSTALL_INTERFACE:include>)

# Enable SHA256 optimizations based on detected CPU features
if(HAVE_SSE41)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ENABLE_SSE41)
endif()
if(HAVE_AVX2)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ENABLE_AVX2)
endif()
if(HAVE_X86_SHANI)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ENABLE_X86_SHANI)
endif()
if(HAVE_ARM_SHANI)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ENABLE_ARM_SHANI)
endif()

if (NOT ENABLE_SHARED)
    target_compile_definitions(${PROJECT_NAME} PUBLIC -DKI_STATIC)
endif()

if (KTH_WITH_HYBRID_SIGNATURES)
    target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_HYBRID_SIGNATURES)
endif()

target_include_directories(${PROJECT_NAME} SYSTEM PUBLIC ${Boost_INCLUDE_DIR})

# The ciphers of the Stratum V2 Noise transport (sv2-spec 4): HKDF and
# ChaCha20-Poly1305. Part of the optional feature sv2, built only when asked
# for (docs/optional-features.md).
if(KTH_WITH_SV2 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_compile_definitions(${PROJECT_NAME} PUBLIC KTH_WITH_SV2)
  target_sources(${PROJECT_NAME} PRIVATE
    src/math/chacha20_poly1305.cpp
    src/math/hkdf.cpp
    include/kth/infrastructure/math/chacha20_poly1305.hpp
    include/kth/infrastructure/math/hkdf.hpp)
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  target_link_libraries(${PROJECT_NAME} PUBLIC Boost::thread)
elseif(NOT KTH_BROWSER_NODE)
  target_compile_options(${PROJECT_NAME} PUBLIC "-pthread")
  target_link_options(${PROJECT_NAME} PUBLIC "-pthread")
  if(KTH_WASM_SIMD)
    target_link_options(${PROJECT_NAME} INTERFACE "-msimd128")
  endif()
  set_target_properties(${PROJECT_NAME} PROPERTIES
                          COMPILE_FLAGS "-pthread"
                          LINK_FLAGS "-pthread")
endif()

target_link_libraries(${PROJECT_NAME} PUBLIC fmt::fmt-header-only)
target_link_libraries(${PROJECT_NAME} PUBLIC spdlog::spdlog_header_only)
target_link_libraries(${PROJECT_NAME} PUBLIC secp256k1::secp256k1)
if (KTH_SIGNATURE_VERIFICATION STREQUAL "secp256k1_turbo")
  target_link_libraries(${PROJECT_NAME} PUBLIC secp256k1-turbo::secp256k1-turbo)
endif()
if(KTH_SHA256_DISPATCH STREQUAL "compile_time")
    target_compile_definitions(${PROJECT_NAME} PRIVATE KTH_SHA256_COMPILE_TIME=1)

    # The implementation is the best one for the instructions of the target.
    # A target without the SHA extensions gives a binary that never uses them,
    # on any CPU, where runtime dispatch would: say so.
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("
        #if !defined(__SHA__) && !defined(__ARM_FEATURE_SHA2)
        #error the target has no SHA extensions
        #endif
        int main() { return 0; }
    " KTH_TARGET_HAS_SHA_EXTENSIONS)
    if(KTH_TARGET_HAS_SHA_EXTENSIONS)
        message(STATUS "Knuth: SHA-256 dispatch: compile time, with the SHA extensions of the target")
    else()
        message(WARNING "Knuth: SHA-256 dispatch is compile_time and the target does not enable "
            "the SHA extensions. This binary will not use them on CPUs that have them; "
            "runtime dispatch (KTH_SHA256_DISPATCH=runtime) would.")
    endif()
else()
    message(STATUS "Knuth: SHA-256 dispatch: runtime")
endif()

target_link_libraries(${PROJECT_NAME} PUBLIC ctre::ctre)
target_link_libraries(${PROJECT_NAME} PUBLIC gmp::gmp)
target_link_libraries(${PROJECT_NAME} PUBLIC CLI11::CLI11)

target_link_libraries(${PROJECT_NAME} PUBLIC simdutf::simdutf)

if (WITH_ICU)
  target_compile_definitions(${PROJECT_NAME} PUBLIC WITH_ICU)
  target_link_libraries(${PROJECT_NAME} PUBLIC ICU::uc)
endif()

if (KTH_WITH_PNG)
  target_link_libraries(${PROJECT_NAME} PUBLIC PNG::PNG)
endif()

if (KTH_WITH_QRENCODE)
  target_link_libraries(${PROJECT_NAME} PUBLIC libqrencode::libqrencode)
endif()

if (KTH_ASIO_STANDALONE)
  target_link_libraries(${PROJECT_NAME} PUBLIC asio::asio)
endif()

if (KTH_WITH_JEMALLOC)
  target_link_libraries(${PROJECT_NAME} PUBLIC jemalloc::jemalloc)
endif()

target_link_libraries(${PROJECT_NAME} PUBLIC ${CMAKE_THREAD_LIBS_INIT})

if (MINGW)
    target_link_libraries(${PROJECT_NAME} PUBLIC ws2_32 wsock32)
endif()



_group_sources(${PROJECT_NAME} "${CMAKE_CURRENT_LIST_DIR}")

# Tests
# ------------------------------------------------------------------------------
# The standalone codec checks do not require Catch2 or a browser.
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten" AND KTH_WASM_CODEC_TESTS)
  enable_testing()
  add_executable(kth_wasm_codec_test test/formats/codec_wasm.cpp)
  target_link_libraries(kth_wasm_codec_test PRIVATE ${PROJECT_NAME})
  add_test(NAME kth_wasm_codec_test COMMAND kth_wasm_codec_test)
endif()

# Skip tests for WebAssembly (Catch2 incompatible with shared-memory/threads)
if (ENABLE_TEST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  enable_testing()
  find_package(Catch2 3 REQUIRED)
  find_package(nanobench REQUIRED)

  set(kth_test_sources
    test/config/authority.cpp
    test/config/base58.cpp
    test/config/checkpoint.cpp
    test/config/endpoint.cpp
    test/config/hash256.cpp

    test/formats/base_10.cpp
    test/formats/base_16.cpp
    test/formats/base_58.cpp
    test/formats/base_64.cpp
    test/formats/base_85.cpp


    test/machine/number.cpp

    test/math/checksum.cpp

    # IMPORTANT: Do not list big_number_gen_*.cpp files here.
    # They are auto-generated and added via file(GLOB) below.
    test/math/elliptic_curve.cpp
    test/math/hash.cpp
    test/math/hash_batch.cpp
    test/math/hash_dispatch.cpp
    test/math/murmur_hash.cpp
    test/math/uint256.cpp

    test/path.cpp
    test/network_address.cpp

    test/unicode/utf.cpp
    test/unicode/unicode.cpp
    test/unicode/unicode_istream.cpp
    test/unicode/unicode_ostream.cpp

    test/utility/binary.cpp
    test/utility/collection.cpp
    test/utility/data.cpp
    test/utility/endian.cpp
    test/utility/limits.cpp
    test/utility/operators.cpp
    test/utility/pseudo_random.cpp
    test/utility/string_algorithms.cpp
    test/utility/parse_integer.cpp
    test/utility/serializer.cpp
    test/utility/bit_reader.cpp
    test/utility/bit_writer.cpp
    test/utility/byte_reader.cpp
    test/unicode/streambuf.cpp
    test/utility/byte_writer.cpp
    test/utility/thread.cpp
    test/utility/threadpool.cpp
    test/utility/coroutine_smoke_test.cpp
    test/utility/awaitable_helpers.cpp
    test/utility/async_channel.cpp
    test/task_group.cpp

    test/wallet/uri.cpp

    # test/utility/pseudo_random.cpp
  )

  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(kth_test_sources
      ${kth_test_sources}
      test/utility/duration_jitter.cpp
    )
  endif()

  if (KTH_WITH_PNG)
    set(kth_test_sources
        ${kth_test_sources}
        test/utility/png.cpp
    )
  endif()

  if (KTH_WITH_QRENCODE)
    set(kth_test_sources
        ${kth_test_sources}
        test/wallet/qrcode.cpp
    )
  endif()

  add_executable(kth_infrastructure_test
    ${kth_test_sources}
    test/machine/big_number_generated_tests.cpp
    test/machine/big_number_openssl_tests.cpp
    test/machine/big_number_small_integers.cpp
  )

  target_include_directories(kth_infrastructure_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)

  target_link_libraries(kth_infrastructure_test PRIVATE ${PROJECT_NAME})
  target_link_libraries(kth_infrastructure_test PRIVATE simdutf::simdutf Catch2::Catch2WithMain)

  include(CTest)
  kth_register_tests(kth_infrastructure_test)

  if (KTH_WITH_HYBRID_SIGNATURES)
    add_executable(kth_infrastructure_hybrid_signatures_test
        test/math/slhdsa.cpp)
    target_include_directories(kth_infrastructure_hybrid_signatures_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_infrastructure_hybrid_signatures_test PRIVATE ${PROJECT_NAME})
    target_link_libraries(kth_infrastructure_hybrid_signatures_test PRIVATE Catch2::Catch2WithMain)
    kth_register_tests(kth_infrastructure_hybrid_signatures_test)

    # The GPU kernel that verifies SLH-DSA lives with the other GPU kernels, in
    # secp256k1-turbo. Its host version is checked here, where the verifier
    # and the vectors are, and so is the device where there is one.
    if (TARGET secp256k1-turbo)
      target_sources(kth_infrastructure_hybrid_signatures_test PRIVATE test/math/slhdsa_gpu.cpp)
      target_include_directories(kth_infrastructure_hybrid_signatures_test PRIVATE
          ${CMAKE_CURRENT_SOURCE_DIR}/../secp256k1-turbo/gpu)
      target_link_libraries(kth_infrastructure_hybrid_signatures_test PRIVATE secp256k1-turbo::secp256k1-turbo)

      # The collection of deferred checks, in the builds that defer them.
      if (KTH_SIGNATURE_VERIFICATION STREQUAL "secp256k1_turbo")
        target_sources(kth_infrastructure_hybrid_signatures_test PRIVATE test/math/slhdsa_deferred.cpp)
      endif()

      add_executable(kth_infrastructure_bench_slhdsa_gpu test/math/slhdsa_gpu_benchmark.cpp)
      target_link_libraries(kth_infrastructure_bench_slhdsa_gpu PRIVATE ${PROJECT_NAME} secp256k1-turbo::secp256k1-turbo)
    endif()
  endif()

  # The tests of an optional feature are an executable of their own, so that
  # its workflow builds and runs them and nothing else.
  if(KTH_WITH_SV2)
    add_executable(kth_infrastructure_sv2_test
      test/math/chacha20_poly1305.cpp
      test/math/hkdf.cpp)
    target_include_directories(kth_infrastructure_sv2_test PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
    target_link_libraries(kth_infrastructure_sv2_test PRIVATE ${PROJECT_NAME})
    target_link_libraries(kth_infrastructure_sv2_test PRIVATE Catch2::Catch2WithMain)
    kth_register_tests(kth_infrastructure_sv2_test)
  endif()

  _group_sources(kth_infrastructure_test "${CMAKE_CURRENT_LIST_DIR}/test")

  # Compile-time failure tests
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    # Use the same dependency headers/definitions as the real test target.
    # Positive controls ensure missing dependencies cannot masquerade as a
    # successful negative-literal test.
    set(kth_literal_options "${CMAKE_CURRENT_BINARY_DIR}/literal_compile_options_$<CONFIG>.rsp")
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/KthCompileTests.cmake")
    kth_compile_test_options(kth_infrastructure_test "${kth_literal_options}")
    add_test(
      NAME kth_compile_check_driver_tests
      COMMAND ${CMAKE_COMMAND} -E env "CMAKE_COMMAND=${CMAKE_COMMAND}"
        ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../../cmake/tests/test_compile_checks.py
    )
    add_test(
      NAME kth_infrastructure_compile_fail_tests
      COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/compile_fail/test_compile_failures.py
        --compiler ${CMAKE_CXX_COMPILER}
        --include-dir ${CMAKE_CURRENT_SOURCE_DIR}/include
        --compiler-options-file ${kth_literal_options}
        --with-success-tests
    )
  endif()

  # Forced-CSPRNG-failure test. Proves pseudo_random::check_available() detects a
  # missing system CSPRNG, and that a draw aborts rather than returning bytes
  # that are not random -- neither of which can be observed on a machine whose
  # CSPRNG works, so the test takes it away with LD_PRELOAD interposition.
  # Linux/glibc only; it exits 77 (skip) wherever interposition cannot take hold.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(
      NAME kth_infrastructure_no_csprng_test
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/utility/no_csprng/run.sh
              $<TARGET_FILE:kth_infrastructure_test>
    )
    set_tests_properties(kth_infrastructure_no_csprng_test
      PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  # Benchmark executable (separate from tests)
  add_executable(kth_infrastructure_benchmarks test/formats/base_encoding_benchmarks.cpp)
  target_include_directories(kth_infrastructure_benchmarks PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/test>)
  target_link_libraries(kth_infrastructure_benchmarks PRIVATE ${PROJECT_NAME})
  target_link_libraries(kth_infrastructure_benchmarks PRIVATE nanobench::nanobench)

  _group_sources(kth_infrastructure_benchmarks "${CMAKE_CURRENT_LIST_DIR}/test")
endif()

# Examples
# ------------------------------------------------------------------------------
if (WITH_EXAMPLES)
  add_executable(kth_infrastructure_examples
    examples/main.cpp)

  target_link_libraries(kth_infrastructure_examples PUBLIC ${PROJECT_NAME})

  _group_sources(kth_infrastructure_examples "${CMAKE_CURRENT_LIST_DIR}/examples")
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

