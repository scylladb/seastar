/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0. See the NOTICE file distributed
 * with this work for additional information regarding copyright
 * ownership.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define BOOST_TEST_MODULE core

#include <boost/test/unit_test.hpp>

#include <span>
#include <vector>

#include <seastar/net/packet.hh>
#include "net/virtio-tx.hh"

using namespace seastar;
using namespace seastar::net;
using namespace seastar::virtio;

namespace {

packet make_fragmented_packet(std::size_t nr_frags) {
    std::vector<temporary_buffer<char>> buffers;
    buffers.reserve(nr_frags);

    for (std::size_t i = 0; i < nr_frags; ++i) {
        temporary_buffer<char> buf(1);
        buf.get_write()[0] = static_cast<char>(i % 128);
        buffers.push_back(std::move(buf));
    }

    return packet(std::span<temporary_buffer<char>>(buffers.data(), buffers.size()));
}

packet make_packet_with_trailing_empty_fragments(std::size_t nr_empty_frags) {
    std::vector<temporary_buffer<char>> buffers;
    buffers.reserve(nr_empty_frags + 1);

    temporary_buffer<char> payload(1);
    payload.get_write()[0] = 0x5a;
    buffers.push_back(std::move(payload));

    for (std::size_t i = 0; i < nr_empty_frags; ++i) {
        buffers.emplace_back(0);
    }

    return packet(std::span<temporary_buffer<char>>(buffers.data(), buffers.size()));
}

}

BOOST_AUTO_TEST_CASE(test_virtio_tx_linearizes_packet_with_only_empty_fragments) {
    constexpr std::size_t ring_size = 256;
    std::vector<temporary_buffer<char>> buffers;
    buffers.reserve(ring_size);

    for (std::size_t i = 0; i < ring_size; ++i) {
        buffers.emplace_back(0);
    }

    packet p(std::span<temporary_buffer<char>>(buffers.data(), buffers.size()));

    BOOST_REQUIRE_EQUAL(p.len(), 0u);
    BOOST_REQUIRE_EQUAL(p.nr_frags(), ring_size);

    const auto admission = prepare_tx_packet(p, ring_size, ring_size);

    BOOST_REQUIRE(admission.linearized);
    BOOST_CHECK(admission.ready);
    BOOST_CHECK_EQUAL(p.len(), 0u);
    BOOST_CHECK_EQUAL(p.nr_frags(), 1u);
    BOOST_CHECK_EQUAL(p.frag(0).size, 0u);

    const auto retry = prepare_tx_packet(p, ring_size, ring_size);
    BOOST_CHECK(!retry.linearized);
    BOOST_CHECK(retry.ready);
}

BOOST_AUTO_TEST_CASE(test_virtio_tx_linearizes_packet_with_trailing_empty_fragments) {
    constexpr std::size_t ring_size = 256;
    auto p = make_packet_with_trailing_empty_fragments(ring_size);

    BOOST_REQUIRE_EQUAL(p.len(), 1u);
    BOOST_REQUIRE_EQUAL(p.nr_frags(), ring_size + 1);

    const auto admission = prepare_tx_packet(p, ring_size, ring_size);

    BOOST_REQUIRE(admission.linearized);
    BOOST_CHECK(admission.ready);
    BOOST_CHECK_EQUAL(p.nr_frags(), 1u);
    BOOST_REQUIRE_EQUAL(p.frag(0).size, 1u);
    BOOST_CHECK_EQUAL(p.frag(0).base[0], static_cast<char>(0x5a));

    // Retrying admission must not linearize the packet again.
    const auto retry = prepare_tx_packet(p, ring_size, ring_size);
    BOOST_CHECK(!retry.linearized);
    BOOST_CHECK(retry.ready);
}

BOOST_AUTO_TEST_CASE(test_virtio_tx_linearizes_packet_exceeding_ring_capacity) {
    constexpr std::size_t ring_size = 256;
    auto p = make_fragmented_packet(ring_size);

    offload_info oi;
    oi.protocol = ip_protocol_num::udp;
    oi.needs_csum = true;
    oi.udp_hdr_len = 8;
    p.set_offload_info(oi);

    constexpr uint32_t rss_hash = 0x12345678;
    p.set_rss_hash(rss_hash);

    BOOST_REQUIRE_EQUAL(p.nr_frags(), ring_size);

    // The original packet can never fit, even when every descriptor is free.
    BOOST_REQUIRE_GT(static_cast<std::size_t>(p.nr_frags()) + 1, ring_size);

    const auto admission = prepare_tx_packet(p, ring_size, ring_size);
    BOOST_REQUIRE(admission.linearized);
    BOOST_REQUIRE(admission.ready);
    BOOST_REQUIRE_EQUAL(p.nr_frags(), 1u);
    BOOST_REQUIRE_EQUAL(p.len(), ring_size);

    const auto linearized_offload = p.get_offload_info();
    BOOST_CHECK(linearized_offload.protocol == ip_protocol_num::udp);
    BOOST_CHECK(linearized_offload.needs_csum);
    BOOST_CHECK_EQUAL(static_cast<unsigned>(linearized_offload.udp_hdr_len), 8u);
    BOOST_REQUIRE(p.rss_hash().has_value());
    BOOST_CHECK_EQUAL(*p.rss_hash(), rss_hash);

    // Model the extra Virtio header fragment prepended by txq::post().
    char header[12] = {};
    packet framed(fragment{header, sizeof(header)}, std::move(p));

    BOOST_REQUIRE_EQUAL(framed.nr_frags(), 2u);
    BOOST_CHECK_LE(framed.nr_frags(), ring_size);

    const auto framed_offload = framed.get_offload_info();
    BOOST_CHECK(framed_offload.protocol == ip_protocol_num::udp);
    BOOST_CHECK(framed_offload.needs_csum);
    BOOST_REQUIRE(framed.rss_hash().has_value());
    BOOST_CHECK_EQUAL(*framed.rss_hash(), rss_hash);

    auto fragments = framed.fragments();
    BOOST_REQUIRE_EQUAL(fragments[1].size, ring_size);
    for (std::size_t i = 0; i < ring_size; ++i) {
        BOOST_CHECK_EQUAL(fragments[1].base[i], static_cast<char>(i % 128));
    }
}

BOOST_AUTO_TEST_CASE(test_virtio_tx_does_not_linearize_packet_that_fits) {
    constexpr std::size_t ring_size = 256;
    auto p = make_fragmented_packet(ring_size - 1);

    BOOST_REQUIRE_EQUAL(p.nr_frags(), ring_size - 1);

    const auto waiting = prepare_tx_packet(p, ring_size, ring_size - 1);
    BOOST_CHECK(!waiting.linearized);
    BOOST_CHECK(!waiting.ready);
    BOOST_REQUIRE_EQUAL(p.nr_frags(), ring_size - 1);

    const auto ready = prepare_tx_packet(p, ring_size, ring_size);
    BOOST_CHECK(!ready.linearized);
    BOOST_CHECK(ready.ready);

    char header[12] = {};
    packet framed(fragment{header, sizeof(header)}, std::move(p));
    BOOST_CHECK_EQUAL(framed.nr_frags(), ring_size);
}

BOOST_AUTO_TEST_CASE(test_virtio_tx_waits_for_descriptors_after_linearization) {
    BOOST_CHECK_THROW(validate_ring_size(0), std::invalid_argument);
    BOOST_CHECK_THROW(validate_ring_size(1), std::invalid_argument);
    constexpr std::size_t ring_size = 2;
    BOOST_CHECK_EQUAL(validate_ring_size(ring_size), ring_size);

    auto p = make_fragmented_packet(2);

    // The oversized packet is linearized, but still waits if only one
    // descriptor is free. A later retry can now admit the same packet.
    const auto waiting = prepare_tx_packet(p, ring_size, 1);
    BOOST_REQUIRE(waiting.linearized);
    BOOST_CHECK(!waiting.ready);
    BOOST_REQUIRE_EQUAL(p.nr_frags(), 1u);

    const auto retry = prepare_tx_packet(p, ring_size, ring_size);
    BOOST_CHECK(!retry.linearized);
    BOOST_CHECK(retry.ready);

    char header[12] = {};
    packet framed(fragment{header, sizeof(header)}, std::move(p));
    BOOST_CHECK_EQUAL(framed.nr_frags(), ring_size);
}
