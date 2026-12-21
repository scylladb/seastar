/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include <vector>

#include <seastar/net/tcp.hh>
#include <seastar/testing/thread_test_case.hh>

using namespace seastar;
using namespace net;

namespace {

// Parse the first `n` bytes of `buf` as TCP options. Bytes after `n` are in memory
// but outside the options, as the rest of a packet would be.
tcp_option parse_options(std::vector<uint8_t> buf, size_t n) {
    tcp_option o;
    o.parse(buf.data(), buf.data() + n);
    return o;
}

}

SEASTAR_THREAD_TEST_CASE(test_tcp_options_well_formed) {
    auto o = parse_options({2, 4, 0x05, 0xb4,  3, 3, 7,  4, 2,  1,  0}, 11);
    BOOST_REQUIRE(o._mss_received);
    BOOST_REQUIRE_EQUAL(o._remote_mss, 1460);
    BOOST_REQUIRE(o._win_scale_received);
    BOOST_REQUIRE_EQUAL(o._remote_win_scale, 7);
    BOOST_REQUIRE(o._sack_received);
}

// The options end on a kind byte, so its length byte is outside them.
SEASTAR_THREAD_TEST_CASE(test_tcp_options_missing_length_byte) {
    // A length byte of 1 after the window would pass the size check if it were read
    auto o = parse_options({1, 1, 1, 2,  1, 0xff, 0xff}, 4);
    BOOST_REQUIRE(!o._mss_received);
}

// A recognized option with a length other than its fixed size must not be read
// as if it had that size.
SEASTAR_THREAD_TEST_CASE(test_tcp_options_wrong_length) {
    BOOST_REQUIRE(!parse_options({1, 1, 2, 2,  0x05, 0xb4}, 4)._mss_received);
    BOOST_REQUIRE(!parse_options({3, 2, 7}, 2)._win_scale_received);
    BOOST_REQUIRE(!parse_options({4, 3, 0}, 3)._sack_received);
}

// An option that claims to be shorter than its own header must end parsing.
SEASTAR_THREAD_TEST_CASE(test_tcp_options_length_below_two) {
    BOOST_REQUIRE(!parse_options({8, 0,  2, 4, 0x05, 0xb4}, 6)._mss_received);
    BOOST_REQUIRE(!parse_options({8, 1,  2, 4, 0x05, 0xb4}, 6)._mss_received);
}

SEASTAR_THREAD_TEST_CASE(test_tcp_options_window_scale_is_capped) {
    BOOST_REQUIRE_EQUAL(parse_options({3, 3, 14}, 3)._remote_win_scale, 14);
    BOOST_REQUIRE_EQUAL(parse_options({3, 3, 15}, 3)._remote_win_scale, 14);
    BOOST_REQUIRE_EQUAL(parse_options({3, 3, 255}, 3)._remote_win_scale, 14);
}
