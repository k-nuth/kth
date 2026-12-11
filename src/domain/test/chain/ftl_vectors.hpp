// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Generated verbatim from CHIP-2025-03 v1.3.0:
// tests/ftl/ftl.json (20 vectors, 82 probes).

#ifndef KTH_DOMAIN_TEST_CHAIN_FTL_VECTORS_HPP
#define KTH_DOMAIN_TEST_CHAIN_FTL_VECTORS_HPP

#include <cstdint>
#include <vector>

namespace kth::test::ftl_vectors {

struct probe {
    int64_t time;
    bool valid;
};

struct vector {
    char const* name;
    uint64_t height;
    uint64_t activation_height;
    bool rules_active_on_parent;
    int64_t now;
    int64_t mtp_prev;
    int64_t max_time;
    int64_t valid_timestamps;
    std::vector<probe> probes;
};

inline std::vector<vector> const& vectors() {
    static std::vector<vector> const data = {
        {"pre_typical", 500ULL, 1000ULL, false, 1810382400LL, 1810379400LL, 1810389600LL, 10200LL, {{1810379400LL, false}, {1810379401LL, true}, {1810382400LL, true}, {1810383120LL, true}, {1810383121LL, true}, {1810389600LL, true}, {1810389601LL, false}}},
        {"pre_activation_block", 1000ULL, 1000ULL, false, 1810382400LL, 1810379400LL, 1810389600LL, 10200LL, {{1810383120LL, true}, {1810383121LL, true}, {1810389600LL, true}, {1810389601LL, false}}},
        {"pre_mtp_ahead_721", 1000ULL, 1000ULL, false, 1810382400LL, 1810383121LL, 1810389600LL, 6479LL, {{1810383121LL, false}, {1810383122LL, true}, {1810383123LL, true}, {1810389600LL, true}, {1810389601LL, false}}},
        {"pre_mtp_ahead_7199", 1000ULL, 1000ULL, false, 1810382400LL, 1810389599LL, 1810389600LL, 1LL, {{1810389599LL, false}, {1810389600LL, true}, {1810389601LL, false}}},
        {"pre_mtp_ahead_7200", 1000ULL, 1000ULL, false, 1810382400LL, 1810389600LL, 1810389600LL, 0LL, {{1810389599LL, false}, {1810389600LL, false}, {1810389601LL, false}}},
        {"post_first_block_typical", 1001ULL, 1000ULL, true, 1810382400LL, 1810379400LL, 1810383120LL, 3720LL, {{1810379400LL, false}, {1810379401LL, true}, {1810382400LL, true}, {1810383119LL, true}, {1810383120LL, true}, {1810383121LL, false}, {1810389600LL, false}}},
        {"post_later_block_typical", 5000ULL, 1000ULL, true, 1810382400LL, 1810382100LL, 1810383120LL, 1020LL, {{1810382100LL, false}, {1810382101LL, true}, {1810383120LL, true}, {1810383121LL, false}}},
        {"post_mtp_equals_now", 1001ULL, 1000ULL, true, 1810382400LL, 1810382400LL, 1810383120LL, 720LL, {{1810382400LL, false}, {1810382401LL, true}, {1810383120LL, true}, {1810383121LL, false}}},
        {"post_mtp_ahead_719", 1001ULL, 1000ULL, true, 1810382400LL, 1810383119LL, 1810383120LL, 1LL, {{1810383119LL, false}, {1810383120LL, true}, {1810383121LL, false}}},
        {"post_mtp_ahead_720_dead_second", 1001ULL, 1000ULL, true, 1810382400LL, 1810383120LL, 1810383120LL, 0LL, {{1810383119LL, false}, {1810383120LL, false}, {1810383121LL, false}, {1810383122LL, false}}},
        {"post_mtp_ahead_720_one_second_later", 1001ULL, 1000ULL, true, 1810382401LL, 1810383120LL, 1810383121LL, 1LL, {{1810383120LL, false}, {1810383121LL, true}, {1810383122LL, false}}},
        {"post_mtp_ahead_721", 1001ULL, 1000ULL, true, 1810382400LL, 1810383121LL, 1810383122LL, 1LL, {{1810383120LL, false}, {1810383121LL, false}, {1810383122LL, true}, {1810383123LL, false}, {1810389600LL, false}}},
        {"post_mtp_ahead_3600", 1001ULL, 1000ULL, true, 1810382400LL, 1810386000LL, 1810386001LL, 1LL, {{1810383120LL, false}, {1810386000LL, false}, {1810386001LL, true}, {1810386002LL, false}, {1810389600LL, false}}},
        {"post_mtp_ahead_7198", 1001ULL, 1000ULL, true, 1810382400LL, 1810389598LL, 1810389599LL, 1LL, {{1810389598LL, false}, {1810389599LL, true}, {1810389600LL, false}}},
        {"post_mtp_ahead_7199", 1001ULL, 1000ULL, true, 1810382400LL, 1810389599LL, 1810389600LL, 1LL, {{1810389599LL, false}, {1810389600LL, true}, {1810389601LL, false}}},
        {"post_mtp_ahead_7200", 1001ULL, 1000ULL, true, 1810382400LL, 1810389600LL, 1810389600LL, 0LL, {{1810389599LL, false}, {1810389600LL, false}, {1810389601LL, false}}},
        {"post_mtp_ahead_7201", 1001ULL, 1000ULL, true, 1810382400LL, 1810389601LL, 1810389600LL, 0LL, {{1810389600LL, false}, {1810389601LL, false}, {1810389602LL, false}}},
        {"post_mtp_far_ahead", 1001ULL, 1000ULL, true, 1810382400LL, 1810482400LL, 1810389600LL, 0LL, {{1810389600LL, false}, {1810482400LL, false}, {1810482401LL, false}}},
        {"seam_block_Ha_legacy", 1000ULL, 1000ULL, false, 1810382400LL, 1810384200LL, 1810389600LL, 5400LL, {{1810384200LL, false}, {1810384201LL, true}, {1810384202LL, true}, {1810389600LL, true}, {1810389601LL, false}}},
        {"seam_block_Ha_plus_1_floor", 1001ULL, 1000ULL, true, 1810382400LL, 1810384200LL, 1810384201LL, 1LL, {{1810384200LL, false}, {1810384201LL, true}, {1810384202LL, false}, {1810389600LL, false}}},
    };
    return data;
}

} // namespace kth::test::ftl_vectors

#endif // KTH_DOMAIN_TEST_CHAIN_FTL_VECTORS_HPP
