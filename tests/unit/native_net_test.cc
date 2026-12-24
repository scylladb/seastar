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
/*
 * Copyright (C) 2026 ScyllaDB Ltd.
 */

#include <algorithm>
#include <chrono>
#include <memory>
#include <string_view>
#include <seastar/core/byteorder.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/queue.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/with_timeout.hh>
#include <seastar/net/api.hh>
#include <seastar/net/arp.hh>
#include <seastar/net/ip.hh>
#include <seastar/net/ip_checksum.hh>
#include <seastar/net/net.hh>
#include <seastar/net/tcp-stack.hh>
#include <seastar/net/tcp.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/util/bool_class.hh>

using namespace seastar;
using namespace net;
using namespace std::chrono_literals;

namespace {

const ethernet_address our_mac{0x02, 0, 0, 0, 0, 0x01};
const ethernet_address peer_mac{0x02, 0, 0, 0, 0, 0x02};
const ipv4_address our_ip("10.0.0.1");
const ipv4_address peer_ip("10.0.0.2");
const ipv4_address netmask("255.255.255.0");

using loopback = bool_class<struct loopback_tag>;

// Like a real wire, doesn't share memory between the sender and the receiver
packet copy_frame(const packet& p) {
    temporary_buffer<char> buf(p.len());
    auto out = buf.get_write();
    for (auto&& f : p.fragments()) {
        out = std::copy_n(f.base, f.size, out);
    }
    return packet(std::move(buf));
}

// Collects the frames the stack transmits, or, if given the device to loop
// back to, makes that device receive them
class fake_qp : public net::qp {
    net::device* _loopback_to;
    queue<packet> _sent{16};
    size_t _nr_sent = 0;
public:
    explicit fake_qp(net::device* loopback_to) : _loopback_to(loopback_to) {}
    using net::qp::send;
    virtual future<> send(packet p) override {
        _nr_sent++;
        if (_loopback_to) {
            _loopback_to->l2receive(copy_frame(p));
        } else {
            BOOST_REQUIRE(_sent.push(std::move(p)));
        }
        return make_ready_future<>();
    }
    size_t nr_sent() const noexcept { return _nr_sent; }
    future<packet> next_sent() {
        return with_timeout(lowres_clock::now() + 10s, _sent.pop_eventually());
    }
};

// Owns its only queue, so that everything is torn down with the test case.
// device::set_local_queue() would keep the queue until the reactor exits.
class fake_device : public net::device {
    fake_qp _qp;
public:
    explicit fake_device(loopback lo) : _qp(lo ? this : nullptr) {
        _queues[this_shard_id()] = &_qp;
    }
    virtual ethernet_address hw_address() override { return our_mac; }
    virtual net::hw_features hw_features() override { return {}; }
    virtual std::unique_ptr<net::qp> init_local_queue(const program_options::option_group&, uint16_t) override {
        abort();
    }
    future<packet> next_sent() { return _qp.next_sent(); }
    size_t nr_sent() const noexcept { return _qp.nr_sent(); }
};

struct fake_host {
    std::shared_ptr<fake_device> dev;
    net::interface netif{dev};
    ipv4 inet{&netif};

    explicit fake_host(loopback lo = loopback::no) : dev(std::make_shared<fake_device>(lo)) {
        inet.set_host_address(our_ip);
        inet.set_netmask_address(netmask);
    }

    // Deliver a frame from the peer, the way NIC drivers do it
    void receive(packet p, ethernet_address to, eth_protocol_num proto) {
        auto eh = p.prepend_header<eth_hdr>();
        eh->dst_mac = to;
        eh->src_mac = peer_mac;
        eh->eth_proto = uint16_t(proto);
        *eh = hton(*eh);
        dev->l2receive(std::move(p));
    }

    // Wait for a frame sent to the peer and strip its ethernet header.
    // Must be called from a seastar thread.
    packet next_reply(eth_protocol_num proto) {
        auto p = dev->next_sent().get();
        auto eh = p.get_header<eth_hdr>();
        BOOST_REQUIRE(eh);
        auto h = ntoh(*eh);
        BOOST_REQUIRE(h.dst_mac.mac == peer_mac.mac);
        BOOST_REQUIRE(h.src_mac.mac == our_mac.mac);
        BOOST_REQUIRE_EQUAL(uint16_t(h.eth_proto), uint16_t(proto));
        p.trim_front(sizeof(eth_hdr));
        return p;
    }

    // Wait for the stack to stop transmitting. TCP finishes closing connections
    // in the background, and the host must not be destroyed before that.
    // Must be called from a seastar thread.
    void wait_quiet() {
        size_t seen;
        do {
            seen = dev->nr_sent();
            seastar::sleep(10ms).get();
        } while (dev->nr_sent() != seen);
    }
};

uint16_t checksum(const char* data, size_t len) {
    checksummer csum;
    csum.sum(data, len);
    return csum.get();
}

}

SEASTAR_THREAD_TEST_CASE(test_arp_request_is_replied) {
    constexpr size_t arp_len = 28;
    constexpr uint16_t op_request = 1;
    constexpr uint16_t op_reply = 2;
    fake_host host;

    packet req;
    auto out = req.prepend_uninitialized_header(arp_len);
    produce_be<uint16_t>(out, ethernet::arp_hardware_type());
    produce_be<uint16_t>(out, ipv4::arp_protocol_type());
    produce_be<uint8_t>(out, ethernet_address::size());
    produce_be<uint8_t>(out, ipv4_address::size());
    produce_be<uint16_t>(out, op_request);
    peer_mac.produce(out);
    peer_ip.produce(out);
    ethernet_address().produce(out);
    our_ip.produce(out);
    host.receive(std::move(req), ethernet::broadcast_address(), eth_protocol_num::arp);

    auto reply = host.next_reply(eth_protocol_num::arp);
    const char* in = reply.get_header(0, arp_len);
    BOOST_REQUIRE(in);
    BOOST_REQUIRE_EQUAL(consume_be<uint16_t>(in), ethernet::arp_hardware_type());
    BOOST_REQUIRE_EQUAL(consume_be<uint16_t>(in), ipv4::arp_protocol_type());
    BOOST_REQUIRE_EQUAL(consume_be<uint8_t>(in), ethernet_address::size());
    BOOST_REQUIRE_EQUAL(consume_be<uint8_t>(in), ipv4_address::size());
    BOOST_REQUIRE_EQUAL(consume_be<uint16_t>(in), op_reply);
    BOOST_REQUIRE(ethernet_address::consume(in).mac == our_mac.mac);
    BOOST_REQUIRE_EQUAL(ipv4_address::consume(in), our_ip);
    BOOST_REQUIRE(ethernet_address::consume(in).mac == peer_mac.mac);
    BOOST_REQUIRE_EQUAL(ipv4_address::consume(in), peer_ip);
}

SEASTAR_THREAD_TEST_CASE(test_icmp_echo_is_replied) {
    constexpr std::string_view payload = "ping-pong";
    constexpr size_t icmp_len = sizeof(icmp_hdr) + payload.size();
    fake_host host;

    // Several rounds, to check that the stack keeps receiving
    for (uint32_t seq = 0; seq < 3; seq++) {
        packet req(payload.data(), payload.size());
        auto icmph = req.prepend_header<icmp_hdr>();
        icmph->type = icmp_hdr::msg_type::echo_request;
        icmph->code = 0;
        icmph->csum = 0;
        icmph->rest = seq;
        icmph->csum = checksum(req.get_header(0, icmp_len), icmp_len);

        auto iph = req.prepend_header<ip_hdr>();
        iph->ihl = sizeof(ip_hdr) / 4;
        iph->ver = 4;
        iph->dscp = 0;
        iph->ecn = 0;
        iph->len = sizeof(ip_hdr) + icmp_len;
        iph->id = 0;
        iph->frag = 0;
        iph->ttl = 64;
        iph->ip_proto = uint8_t(ip_protocol_num::icmp);
        iph->csum = 0;
        iph->src_ip = peer_ip;
        iph->dst_ip = our_ip;
        *iph = hton(*iph);
        iph->csum = checksum(reinterpret_cast<const char*>(iph), sizeof(ip_hdr));
        host.receive(std::move(req), our_mac, eth_protocol_num::ipv4);

        auto reply = host.next_reply(eth_protocol_num::ipv4);
        auto rip = reply.get_header<ip_hdr>();
        BOOST_REQUIRE(rip);
        BOOST_REQUIRE_EQUAL(checksum(reinterpret_cast<const char*>(rip), sizeof(ip_hdr)), 0);
        auto h = ntoh(*rip);
        BOOST_REQUIRE_EQUAL(h.ip_proto, uint8_t(ip_protocol_num::icmp));
        BOOST_REQUIRE_EQUAL(h.src_ip, our_ip);
        BOOST_REQUIRE_EQUAL(h.dst_ip, peer_ip);
        reply.trim_front(sizeof(ip_hdr));

        BOOST_REQUIRE_EQUAL(reply.len(), icmp_len);
        auto data = reply.get_header(0, icmp_len);
        BOOST_REQUIRE(data);
        BOOST_REQUIRE_EQUAL(checksum(data, icmp_len), 0);
        auto ricmp = reinterpret_cast<const icmp_hdr*>(data);
        BOOST_REQUIRE(ricmp->type == icmp_hdr::msg_type::echo_reply);
        BOOST_REQUIRE_EQUAL(uint32_t(ricmp->rest), seq);
        BOOST_REQUIRE_EQUAL(std::string_view(data + sizeof(icmp_hdr), payload.size()), payload);
    }
}

SEASTAR_THREAD_TEST_CASE(test_tcp_loopback) {
    constexpr uint16_t port = 10000;
    fake_host host(loopback::yes);
    auto& tcp = host.inet.get_tcp();

    auto listener = tcpv4_listen(tcp, port, listen_options());
    auto accepted = listener.accept();
    auto client = tcpv4_socket(tcp).connect(make_ipv4_address(our_ip.ip, port)).get();
    auto server = accepted.get().connection;

    auto client_in = client.input();
    auto client_out = client.output();
    auto server_in = server.input();
    auto server_out = server.output();

    auto check_transfer = [] (output_stream<char>& out, input_stream<char>& in, std::string_view msg) {
        out.write(msg.data(), msg.size()).get();
        out.flush().get();
        auto buf = in.read_exactly(msg.size()).get();
        BOOST_REQUIRE_EQUAL(std::string_view(buf.get(), buf.size()), msg);
    };

    for (int i = 0; i < 3; i++) {
        check_transfer(client_out, server_in, "ping");
        check_transfer(server_out, client_in, "pong");
    }

    // Each side must see EOF once the other one closes
    client_out.close().get();
    BOOST_REQUIRE(server_in.read().get().empty());
    server_out.close().get();
    BOOST_REQUIRE(client_in.read().get().empty());
    client_in.close().get();
    server_in.close().get();
    host.wait_quiet();
}
