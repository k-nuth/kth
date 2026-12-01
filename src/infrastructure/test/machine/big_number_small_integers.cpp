// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// big_number_gmp keeps a value that fits in an int64_t without the library.
// Which form a value is in must not show: every operation is checked here
// against big_number_boost, which has one form only, on values at and around
// the limits where a result stops fitting.

#include <test_helpers.hpp>

#include <kth/infrastructure/machine/big_number.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace kth::infrastructure::machine;

namespace {

constexpr auto lowest = std::numeric_limits<int64_t>::min();
constexpr auto highest = std::numeric_limits<int64_t>::max();

// Decimal values at the limits of each serialized size, at the limits of
// int32_t and int64_t, and past them on both sides.
std::vector<std::string> const values{
    "0", "1", "-1", "2", "-2", "3", "-3", "7", "-7", "10", "-10",
    "127", "-127", "128", "-128", "129", "-129", "255", "-255", "256", "-256",
    "32767", "-32767", "32768", "-32768", "65535", "-65535", "65536", "-65536",
    "2147483647", "-2147483647", "2147483648", "-2147483648", "2147483649", "-2147483649",
    "4294967295", "-4294967295", "4294967296", "-4294967296",
    "3037000499", "-3037000499", "3037000500", "-3037000500",
    "4611686018427387903", "-4611686018427387903", "4611686018427387904", "-4611686018427387904",
    "9223372036854775806", "-9223372036854775806",
    "9223372036854775807", "-9223372036854775807",
    "9223372036854775808", "-9223372036854775808",
    "9223372036854775809", "-9223372036854775809",
    "18446744073709551615", "-18446744073709551615",
    "18446744073709551616", "-18446744073709551616",
    "340282366920938463463374607431768211455", "-340282366920938463463374607431768211456",
};

// What can be seen of a number, whichever backend it is in.
struct observed {
    std::string text;
    kth::data_chunk bytes;
    int sign;
    size_t byte_count;
    std::optional<int64_t> int64;
    int32_t int32;

    bool operator==(observed const&) const = default;
};

template <typename T>
observed observe(T const& number) {
    return {number.to_string(), number.serialize(), number.sign(), number.byte_count(),
            number.to_int64(), number.to_int32_saturating()};
}

std::ostream& operator<<(std::ostream& out, observed const& o) {
    out << o.text << " (" << o.bytes.size() << " bytes, sign " << o.sign << ", count " << o.byte_count
        << ", int64 " << (o.int64 ? std::to_string(*o.int64) : std::string("none")) << ", int32 " << o.int32 << ')';
    return out;
}

} // anonymous namespace

TEST_CASE("big_number_gmp: a value reads the same in either form", "[bigint][small]") {
    for (auto const& text : values) {
        CAPTURE(text);
        big_number_gmp const gmp(text);
        big_number_boost const boost(text);
        auto const seen = observe(gmp);
        REQUIRE(seen == observe(boost));
        CHECK(seen.text == text);

        // Round trips through the serialized form and through a copy.
        big_number_gmp parsed;
        REQUIRE(parsed.deserialize(seen.bytes));
        CHECK(observe(parsed) == seen);
        big_number_gmp const copy(gmp);
        CHECK(observe(copy) == seen);
        big_number_gmp assigned("123456789012345678901234567890");
        assigned = gmp;
        CHECK(observe(assigned) == seen);
        assigned = big_number_gmp("-123456789012345678901234567890");
        CHECK(assigned.to_string() == "-123456789012345678901234567890");
        assigned = big_number_gmp(gmp);
        CHECK(observe(assigned) == seen);
        CHECK(gmp.to_hex() == big_number_gmp::from_hex(gmp.to_hex()).to_hex());
        CHECK(observe(big_number_gmp::from_hex(gmp.to_hex())) == seen);
    }
}

TEST_CASE("big_number_gmp: a value built from an int64_t is the value built from its text", "[bigint][small]") {
    for (int64_t const value : {int64_t(0), int64_t(1), int64_t(-1), int64_t(127), int64_t(-128), int64_t(255),
                                int64_t(2147483647), int64_t(-2147483648), int64_t(4294967296),
                                highest - 1, highest, lowest + 1, lowest}) {
        CAPTURE(value);
        big_number_gmp const from_int(value);
        big_number_gmp const from_text(std::to_string(value));
        CHECK(observe(from_int) == observe(from_text));
        CHECK(observe(from_int) == observe(big_number_boost(value)));
        CHECK(from_int == from_text);
        CHECK(from_int == value);
        REQUIRE(from_int.to_int64().has_value());
        CHECK(*from_int.to_int64() == value);
    }
}

TEST_CASE("big_number_gmp: serialized numbers of every size up to nine bytes", "[bigint][small]") {
    // Each size with its lowest and highest magnitude, both signs, and padded
    // forms that are not minimal: deserialize takes them all.
    std::vector<kth::data_chunk> encodings{{}, {0x00}, {0x80}, {0x00, 0x00}, {0x00, 0x80}};
    for (size_t size = 1; size <= 9; ++size) {
        for (uint8_t const fill : {uint8_t(0x00), uint8_t(0x01), uint8_t(0xff)}) {
            for (uint8_t const top : {uint8_t(0x00), uint8_t(0x01), uint8_t(0x7f), uint8_t(0x80), uint8_t(0x81), uint8_t(0xff)}) {
                kth::data_chunk bytes(size, fill);
                bytes.back() = top;
                encodings.push_back(bytes);
            }
        }
    }
    for (auto const& bytes : encodings) {
        CAPTURE(bytes);
        big_number_gmp gmp;
        big_number_boost boost;
        REQUIRE(gmp.deserialize(bytes));
        REQUIRE(boost.deserialize(bytes));
        CHECK(observe(gmp) == observe(boost));
        CHECK(big_number_gmp::is_minimally_encoded(bytes, 9) == big_number_boost::is_minimally_encoded(bytes, 9));

        // A number that held a value of the other form takes the new one.
        big_number_gmp reused("-340282366920938463463374607431768211456");
        REQUIRE(reused.deserialize(bytes));
        CHECK(observe(reused) == observe(boost));
    }
}

TEST_CASE("big_number_gmp: arithmetic agrees with the one-form backend across the int64_t limits", "[bigint][small]") {
    for (auto const& left : values) {
        for (auto const& right : values) {
            CAPTURE(left, right);
            big_number_gmp const a(left);
            big_number_gmp const b(right);
            big_number_boost const x(left);
            big_number_boost const y(right);

            CHECK(observe(a + b) == observe(x + y));
            CHECK(observe(a - b) == observe(x - y));
            CHECK(observe(a * b) == observe(x * y));
            CHECK(observe(a & b) == observe(x & y));
            CHECK(observe(a | b) == observe(x | y));
            CHECK(observe(a ^ b) == observe(x ^ y));
            if (b.is_zero()) {
                CHECK_THROWS(a / b);
                CHECK_THROWS(a % b);
            } else {
                CHECK(observe(a / b) == observe(x / y));
                CHECK(observe(a % b) == observe(x % y));
            }

            CHECK((a == b) == (x == y));
            CHECK((a <=> b) == (x <=> y));
            CHECK((a.compare(b) < 0) == (x.compare(y) < 0));
            CHECK((a.compare(b) > 0) == (x.compare(y) > 0));

            // The compound forms, on a number that changes form in place.
            auto sum = a;
            sum += b;
            CHECK(observe(sum) == observe(x + y));
            auto difference = a;
            difference -= b;
            CHECK(observe(difference) == observe(x - y));
            auto product = a;
            product *= b;
            CHECK(observe(product) == observe(x * y));
            if ( ! b.is_zero()) {
                auto quotient = a;
                quotient /= b;
                CHECK(observe(quotient) == observe(x / y));
                auto remainder = a;
                remainder %= b;
                CHECK(observe(remainder) == observe(x % y));
            } else {
                auto quotient = a;
                CHECK_THROWS(quotient /= b);
                CHECK_THROWS(quotient %= b);
                CHECK(observe(quotient) == observe(x));
            }
            auto conjunction = a;
            conjunction &= b;
            CHECK(observe(conjunction) == observe(x & y));
            auto disjunction = a;
            disjunction |= b;
            CHECK(observe(disjunction) == observe(x | y));
            auto exclusive = a;
            exclusive ^= b;
            CHECK(observe(exclusive) == observe(x ^ y));
        }

        // A number as its own operand.
        CAPTURE(left);
        big_number_gmp const a(left);
        big_number_boost const x(left);
        auto doubled = a;
        doubled += doubled;
        CHECK(observe(doubled) == observe(x + x));
        auto nothing = a;
        nothing -= nothing;
        CHECK(observe(nothing) == observe(x - x));
        auto squared = a;
        squared *= squared;
        CHECK(observe(squared) == observe(x * x));
        if ( ! a.is_zero()) {
            auto one = a;
            one /= one;
            CHECK(observe(one) == observe(x / x));
        }
    }
}

TEST_CASE("big_number_gmp: one-operand operations agree with the one-form backend", "[bigint][small]") {
    for (auto const& text : values) {
        CAPTURE(text);
        big_number_gmp const a(text);
        big_number_boost const x(text);

        CHECK(observe(-a) == observe(-x));
        CHECK(observe(a.abs()) == observe(x.abs()));
        auto negated = a;
        negated.negate();
        CHECK(observe(negated) == observe(-x));

        auto up = a;
        auto up_boost = x;
        CHECK(observe(++up) == observe(++up_boost));
        CHECK(observe(up++) == observe(up_boost++));
        CHECK(observe(up) == observe(up_boost));
        auto down = a;
        auto down_boost = x;
        CHECK(observe(--down) == observe(--down_boost));
        CHECK(observe(down--) == observe(down_boost--));
        CHECK(observe(down) == observe(down_boost));

        for (int const shift : {0, 1, 7, 8, 31, 32, 62, 63, 64, 65, 100}) {
            CAPTURE(shift);
            CHECK(observe(a << shift) == observe(x << shift));
            CHECK(observe(a >> shift) == observe(x >> shift));
            auto left = a;
            left <<= shift;
            CHECK(observe(left) == observe(x << shift));
            auto right = a;
            right >>= shift;
            CHECK(observe(right) == observe(x >> shift));
        }
    }
}

TEST_CASE("big_number_gmp: a result that stops fitting, and one that fits again", "[bigint][small]") {
    big_number_gmp const high(highest);
    big_number_gmp const low(lowest);
    big_number_gmp const one(int64_t(1));

    // One past each limit, and back.
    CHECK((high + one).to_string() == "9223372036854775808");
    CHECK_FALSE((high + one).to_int64().has_value());
    CHECK(((high + one) - one) == high);
    CHECK(*((high + one) - one).to_int64() == highest);
    CHECK((low - one).to_string() == "-9223372036854775809");
    CHECK_FALSE((low - one).to_int64().has_value());
    CHECK(*((low - one) + one).to_int64() == lowest);

    // The lowest value has no opposite of its size, and divides by -1 past it.
    CHECK((-low).to_string() == "9223372036854775808");
    CHECK(low.abs().to_string() == "9223372036854775808");
    CHECK((low / big_number_gmp(int64_t(-1))).to_string() == "9223372036854775808");
    CHECK((low % big_number_gmp(int64_t(-1))).is_zero());
    CHECK(*(-(-low)).to_int64() == lowest);

    // A product past the limit, divided back into it.
    auto const squared = high * high;
    CHECK(squared.to_string() == "85070591730234615847396907784232501249");
    CHECK(*(squared / high).to_int64() == highest);

    // Truncation toward zero, and a remainder with the sign of the dividend.
    CHECK(*(big_number_gmp(int64_t(-7)) / big_number_gmp(int64_t(2))).to_int64() == -3);
    CHECK(*(big_number_gmp(int64_t(-7)) % big_number_gmp(int64_t(2))).to_int64() == -1);
    CHECK(*(big_number_gmp(int64_t(7)) / big_number_gmp(int64_t(-2))).to_int64() == -3);
    CHECK(*(big_number_gmp(int64_t(7)) % big_number_gmp(int64_t(-2))).to_int64() == 1);

    // The size of a value is the size of its magnitude.
    CHECK(big_number_gmp(int64_t(0)).byte_count() == 0);
    CHECK(big_number_gmp(int64_t(255)).byte_count() == 1);
    CHECK(big_number_gmp(int64_t(-256)).byte_count() == 2);
    CHECK(high.byte_count() == 8);
    CHECK(low.byte_count() == 8);
    CHECK((high + one).byte_count() == 8);
    CHECK(big_number_gmp("18446744073709551616").byte_count() == 9);

    // The serialized form adds a byte when the top bit is taken.
    CHECK(big_number_gmp(int64_t(127)).serialize() == kth::data_chunk{0x7f});
    CHECK(big_number_gmp(int64_t(128)).serialize() == kth::data_chunk{0x80, 0x00});
    CHECK(big_number_gmp(int64_t(-128)).serialize() == kth::data_chunk{0x80, 0x80});
    CHECK(high.serialize().size() == 8);
    CHECK(low.serialize().size() == 9);
}
