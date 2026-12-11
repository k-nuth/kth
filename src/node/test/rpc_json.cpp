// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <kth/node/rpc/json.hpp>

using namespace kth::node::rpc;

// Start Test Suite: rpc json tests

TEST_CASE("writer scalar number", "[rpc json]") {
    writer w;
    w.value(uint64_t(42));
    REQUIRE(w.str() == "42");
}

TEST_CASE("writer object with mixed fields", "[rpc json]") {
    writer w;
    w.begin_object();
    w.field("name", "kth");
    w.field("height", int64_t(7));
    w.field("ok", true);
    w.end_object();
    REQUIRE(w.str() == R"({"name":"kth","height":7,"ok":true})");
}

TEST_CASE("writer nested array of objects", "[rpc json]") {
    writer w;
    w.begin_object();
    w.key("items").begin_array();
    w.begin_object().field("id", int64_t(1)).end_object();
    w.begin_object().field("id", int64_t(2)).end_object();
    w.end_array();
    w.end_object();
    REQUIRE(w.str() == R"({"items":[{"id":1},{"id":2}]})");
}

TEST_CASE("writer escapes strings", "[rpc json]") {
    writer w;
    w.value(std::string_view("a\"b\\c"));
    REQUIRE(w.str() == R"("a\"b\\c")");
}

TEST_CASE("parse_request extracts method params id", "[rpc json]") {
    auto req = parse_request(R"({"jsonrpc":"2.0","id":7,"method":"getblockcount","params":[1,2]})");
    REQUIRE(req.has_value());
    REQUIRE(req->method == "getblockcount");
    REQUIRE(req->params == "[1,2]");
    REQUIRE(req->id == "7");
}

TEST_CASE("parse_request defaults id to null", "[rpc json]") {
    auto req = parse_request(R"({"method":"getblockcount"})");
    REQUIRE(req.has_value());
    REQUIRE(req->id == "null");
    REQUIRE(req->params.empty());
}

TEST_CASE("parse_request echoes string id verbatim", "[rpc json]") {
    auto req = parse_request(R"({"method":"m","id":"abc"})");
    REQUIRE(req.has_value());
    REQUIRE(req->id == "\"abc\"");
}

TEST_CASE("parse_request rejects malformed json", "[rpc json]") {
    // Cut short at every point of a request, with the id before and after
    // the method, and with text after the object.
    for (auto const body : {"{", "{bad", R"({"id":[1,)", R"({"id":"a)", R"({"id":1,"method")",
                            R"({"id":1,"method":"m","params":[1,)", R"({"method":"m","id":1)",
                            R"({"method":"m","id":1}x)", R"({"method":"m","id":1,"params":})",
                            R"({"method":"m","id":1 "params":[]})"}) {
        CAPTURE(body);
        auto const req = parse_request(body);
        REQUIRE_FALSE(req.has_value());
        CHECK(req.error().error.code == int(error_code::parse_error));
        CHECK(req.error().id == "null");
    }
}

TEST_CASE("parse_request rejects missing method", "[rpc json]") {
    REQUIRE_FALSE(parse_request(R"({"id":1})").has_value());
}

TEST_CASE("parse_request keeps the id of a request it refuses", "[rpc json]") {
    // No method, or one that is not a string: the error carries the id.
    auto const missing = parse_request(R"({"id":7})");
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().error.code == int(error_code::invalid_request));
    CHECK(missing.error().id == "7");
    auto const not_string = parse_request(R"({"method":5,"params":[],"id":"a"})");
    REQUIRE_FALSE(not_string.has_value());
    CHECK(not_string.error().id == R"("a")");
    // The id may come before or after the method, and may be any JSON value.
    auto const after = parse_request(R"({"params":[1],"method":null,"id":[1,{"x":2}]})");
    REQUIRE_FALSE(after.has_value());
    CHECK(after.error().id == R"([1,{"x":2}])");
    // Without an id, or when the body is not an object, it is null.
    CHECK(parse_request(R"({"params":[]})").error().id == "null");
    CHECK(parse_request("7").error().id == "null");
    CHECK(parse_request(R"(["id"])").error().id == "null");
}

TEST_CASE("is_batch looks at the first character after whitespace", "[rpc json]") {
    REQUIRE(is_batch("[]"));
    REQUIRE(is_batch(" \r\n\t[{\"method\":\"m\"}]"));
    REQUIRE_FALSE(is_batch(R"({"method":"m"})"));
    REQUIRE_FALSE(is_batch("  {\"method\":\"m\"}"));
    REQUIRE_FALSE(is_batch(""));
    REQUIRE_FALSE(is_batch("   "));
    REQUIRE_FALSE(is_batch("x["));
}

TEST_CASE("parse_batch keeps each member's raw text and whether it is an object", "[rpc json]") {
    auto const members = parse_batch(
        R"([{"method":"a","id":1}, 5, "s", [{"method":"b"}], null, {"id":2}])");
    REQUIRE(members.has_value());
    REQUIRE(members->size() == 6);
    CHECK((*members)[0].object);
    CHECK((*members)[0].raw == R"({"method":"a","id":1})");
    CHECK_FALSE((*members)[1].object);
    CHECK_FALSE((*members)[2].object);
    // A nested array is a member that is not a request, not a batch of its own.
    CHECK_FALSE((*members)[3].object);
    CHECK_FALSE((*members)[4].object);
    CHECK((*members)[5].object);
    CHECK((*members)[5].raw == R"({"id":2})");
    // Each object member parses as the request it is.
    auto const req = parse_request((*members)[0].raw);
    REQUIRE(req.has_value());
    CHECK(req->method == "a");
    CHECK(req->id == "1");
}

TEST_CASE("parse_batch takes an empty array and refuses malformed bodies", "[rpc json]") {
    auto const empty = parse_batch("[]");
    REQUIRE(empty.has_value());
    REQUIRE(empty->empty());
    for (auto const* bad : {"[", "[{\"method\":\"a\"}", "[1,]", "[1] 2", "[{\"method\":}]", "{}"}) {
        CAPTURE(bad);
        auto const members = parse_batch(bad);
        REQUIRE_FALSE(members.has_value());
        REQUIRE(members.error().code == int(error_code::parse_error));
    }
}

TEST_CASE("build_success wraps result", "[rpc json]") {
    REQUIRE(build_success("1", "0") == R"({"result":0,"error":null,"id":1})");
}

TEST_CASE("build_error wraps code and message", "[rpc json]") {
    REQUIRE(build_error("null", -32601, "Method not found") ==
        R"({"result":null,"error":{"code":-32601,"message":"Method not found"},"id":null})");
}

TEST_CASE("params_strings reads a string array", "[rpc json]") {
    auto const p = params_strings(R"(["aa","bb"])");
    REQUIRE(p.size() == 2u);
    REQUIRE(p[0] == "aa");
    REQUIRE(p[1] == "bb");
}

TEST_CASE("params_strings yields empty slots for non-strings", "[rpc json]") {
    auto const p = params_strings(R"([1,"x"])");
    REQUIRE(p.size() == 2u);
    REQUIRE(p[0].empty());
    REQUIRE(p[1] == "x");
}

TEST_CASE("params_strings tolerates empty and non-array params", "[rpc json]") {
    REQUIRE(params_strings("").empty());
    REQUIRE(params_strings("[]").empty());
    REQUIRE(params_strings("{}").empty());
}

TEST_CASE("SHV scalar params retain JSON types and integer bounds", "[rpc json][shv]") {
    REQUIRE(params_array_size("[]") == 0u);
    REQUIRE(params_array_size(R"(["root",0,true])") == 3u);
    REQUIRE(params_array_size("[18446744073709551616,{},[]]") == 3u);
    for (auto const* invalid : {"", "{}", "{bad", "[1,]", "[1] 2", "[tru]"}) {
        CAPTURE(invalid);
        REQUIRE_FALSE(params_array_size(invalid));
    }

    REQUIRE(params_string(R"(["",0])", 0) == "");
    REQUIRE(params_string(R"([0,"root"])", 1) == "root");
    REQUIRE(params_int32("[-2147483648,2147483647]", 0) == -2147483647 - 1);
    REQUIRE(params_int32("[-2147483648,2147483647]", 1) == 2147483647);

    auto const zero_comm = params_shv_commitment("[0,18446744073709551615,-1]", 0);
    REQUIRE(zero_comm);
    CHECK_FALSE(zero_comm->negative);
    CHECK(zero_comm->height == 0u);
    auto const max_comm = params_shv_commitment("[0,18446744073709551615,-1]", 1);
    REQUIRE(max_comm);
    CHECK_FALSE(max_comm->negative);
    CHECK(max_comm->height == UINT64_MAX);
    auto const neg_comm = params_shv_commitment("[0,18446744073709551615,-1]", 2);
    REQUIRE(neg_comm);
    CHECK(neg_comm->negative);

    auto const sel_h = params_shv_selector("[0,18446744073709551615]", 1);
    REQUIRE(sel_h);
    CHECK_FALSE(sel_h->by_hash);
    CHECK(sel_h->height == UINT64_MAX);

    std::string const hex_mixed = "AB" + std::string(60, '0') + "cd";
    auto const sel_hash = params_shv_selector("[\"" + hex_mixed + "\"]", 0);
    REQUIRE(sel_hash);
    CHECK(sel_hash->by_hash);
    CHECK(sel_hash->hash.front() == 0xcd);
    CHECK(sel_hash->hash.back() == 0xab);

    for (auto const* invalid : {"", "{bad", "{}", "[]", "[,1]", "[null]", "[false]", "[{}]", "[[]]"}) {
        CAPTURE(invalid);
        REQUIRE_FALSE(params_string(invalid, 0));
        REQUIRE_FALSE(params_int32(invalid, 0));
        REQUIRE_FALSE(params_shv_commitment(invalid, 0));
        REQUIRE_FALSE(params_shv_selector(invalid, 0));
    }
    REQUIRE_FALSE(params_string("[0]", 0));
    REQUIRE_FALSE(params_string(R"(["root"])", 1));
    for (auto const* invalid : {R"(["0"])", "[0.5]", "[18446744073709551616]"}) {
        CAPTURE(invalid);
        REQUIRE_FALSE(params_shv_commitment(invalid, 0));
    }
    for (auto const* invalid : {R"(["0"])", "[-1]", "[0.5]", "[18446744073709551616]",
                                R"(["abcd"])", R"(["zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"])"}) {
        CAPTURE(invalid);
        REQUIRE_FALSE(params_shv_selector(invalid, 0));
    }
    for (auto const* invalid : {R"(["0"])", "[0.5]", "[2147483648]", "[-2147483649]", "[18446744073709551616]"}) {
        CAPTURE(invalid);
        REQUIRE_FALSE(params_int32(invalid, 0));
    }
    REQUIRE_FALSE(params_int32("[0]", 1));
    REQUIRE_FALSE(params_int32("[0,,1]", 1));
    REQUIRE_FALSE(params_string("[0,,1]", 1));
}

TEST_CASE("params_uint reads a JSON number or numeric string", "[rpc json]") {
    REQUIRE(params_uint("[0]", 0) == 0u);
    REQUIRE(params_uint("[42]", 0) == 42u);
    REQUIRE(params_uint(R"(["7"])", 0) == 7u);
    REQUIRE(params_uint("[1,2,3]", 2) == 3u);
}

TEST_CASE("params_uint rejects missing or non-integer params", "[rpc json]") {
    REQUIRE_FALSE(params_uint("[]", 0).has_value());
    REQUIRE_FALSE(params_uint("[0]", 1).has_value());     // out of range
    REQUIRE_FALSE(params_uint(R"(["x"])", 0).has_value());
    REQUIRE_FALSE(params_uint("[1.5]", 0).has_value());
    REQUIRE_FALSE(params_uint("", 0).has_value());
}

TEST_CASE("params_bool reads a JSON boolean", "[rpc json]") {
    REQUIRE(params_bool(R"(["00ff", false])", 1, true) == false);
    REQUIRE(params_bool(R"(["00ff", true])", 1, false) == true);
}

TEST_CASE("params_bool falls back when the param is absent or null", "[rpc json]") {
    REQUIRE(params_bool(R"(["00ff"])", 1, true) == true);
    REQUIRE(params_bool(R"(["00ff", null])", 1, true) == true);
    REQUIRE(params_bool("", 1, false) == false);
}

TEST_CASE("params_bool rejects a param that is not a boolean", "[rpc json]") {
    REQUIRE_FALSE(params_bool(R"(["00ff", "false"])", 1, true).has_value());
    REQUIRE_FALSE(params_bool(R"(["00ff", 0])", 1, true).has_value());
    REQUIRE_FALSE(params_bool(R"(["00ff", {}])", 1, true).has_value());
}

TEST_CASE("params_int reads signed integers and falls back when absent", "[rpc json]") {
    REQUIRE(params_int("[-1]", 0, 7) == -1);
    REQUIRE(params_int("[120,42]", 1, 7) == 42);
    REQUIRE(params_int(R"(["-3"])", 0, 7) == -3);
    REQUIRE(params_int("[]", 0, 7) == 7);
    REQUIRE(params_int("[1]", 1, 7) == 7);
    REQUIRE(params_int("[null]", 0, 7) == 7);
    REQUIRE(params_int("", 0, 7) == 7);
    REQUIRE_FALSE(params_int("[1.5]", 0, 7).has_value());
    REQUIRE_FALSE(params_int(R"(["x"])", 0, 7).has_value());
    REQUIRE_FALSE(params_int("[true]", 0, 7).has_value());
}
