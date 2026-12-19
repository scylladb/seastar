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
 * Copyright (C) 2026 ScyllaDB
 */

#include <seastar/testing/thread_test_case.hh>
#include <seastar/core/thread.hh>

// Exercise the real item hooks and response writer without a server process.
#define main memcached_application_main
#include "../memcache.cc"
#undef main

namespace memcache {

struct reference_capacity_test {
    // Inspect or set a synthetic count without allocating billions of handles.
    static uint32_t& count(item& it) {
        return it._ref_count;
    }

    // Inspect request cleanup after a lookup fails partway through collection.
    static size_t collected_items(const ascii_protocol& protocol) {
        return protocol._items.size();
    }

    // Run the production response path with a reduced representational budget.
    template <bool WithVersion>
    static future<> write(output_stream<char>& out, std::vector<item_ptr> items, size_t byte_budget) {
        return futurize_invoke([&out, items = std::move(items), byte_budget] () mutable {
            return ascii_protocol::write_items<WithVersion>(out, std::move(items), byte_budget);
        });
    }
};

}

using memcache::reference_capacity_test;

SEASTAR_THREAD_TEST_CASE(test_item_reference_capacity) {
    auto reset_slab = defer([] () noexcept { memcache::slab_holder.reset(); });
    memcache::cache cache(2*MB, MB);
    memcache::item_insertion_data insertion{memcache::item_key("key"), " 0 1", "x", {}};
    cache.set(insertion);
    auto item = cache.get(memcache::item_key("key"));
    auto& count = reference_capacity_test::count(*item);
    BOOST_REQUIRE_EQUAL(count, 2);
    auto real_count = count;
    // Restore the real handle count even if an assertion throws.
    auto restore_count = defer([&] () noexcept { count = real_count; });
    count = std::numeric_limits<uint32_t>::max() - 1;
    intrusive_ptr_add_ref(item.get());
    BOOST_REQUIRE_EQUAL(count, std::numeric_limits<uint32_t>::max());
    BOOST_REQUIRE_THROW(intrusive_ptr_add_ref(item.get()), std::bad_alloc);
    BOOST_REQUIRE_EQUAL(count, std::numeric_limits<uint32_t>::max());
    BOOST_REQUIRE(!item->is_unlocked());
    intrusive_ptr_release(item.get());
    intrusive_ptr_add_ref(item.get());
    BOOST_REQUIRE_EQUAL(count, std::numeric_limits<uint32_t>::max());
}

template <bool WithVersion>
static void test_response_capacity() {
    auto reset_slab = defer([] () noexcept { memcache::slab_holder.reset(); });
    memcache::cache cache(2*MB, MB);
    memcache::item_insertion_data insertion{memcache::item_key("key"), " 0 1", "x", {}};
    cache.set(insertion);
    auto item = cache.get(memcache::item_key("key"));
    auto& count = reference_capacity_test::count(*item);
    std::vector<temporary_buffer<char>> received;
    // A one-byte stream buffer forces splits through both bytes of owner CRLFs.
    output_stream_options opts;
    opts.trim_to_size = true;
    output_stream<char> out(data_sink(std::make_unique<util::memory_data_sink>(received)), 1, opts);
    auto close = defer([&out] () noexcept {
        out.close().handle_exception([] (std::exception_ptr) {}).get();
    });
    auto make_items = [&] {
        std::vector<memcache::item_ptr> items;
        items.push_back(cache.get(memcache::item_key("key")));
        items.push_back(cache.get(memcache::item_key("missing")));
        items.push_back(cache.get(memcache::item_key("key")));
        return items;
    };
    std::string value = WithVersion ? "VALUE key 0 1 1\r\nx\r\n" : "VALUE key 0 1\r\nx\r\n";
    auto expected = value + value + "END\r\n";

    reference_capacity_test::write<WithVersion>(out, make_items(), expected.size()).get();
    out.flush().get();
    BOOST_REQUIRE_EQUAL(count, 4);
    std::string actual;
    for (auto& b : received) {
        actual.append(b.get(), b.size());
    }
    BOOST_REQUIRE_EQUAL(actual, expected);
    received.clear();
    BOOST_REQUIRE_EQUAL(count, 2);

    BOOST_REQUIRE_THROW(reference_capacity_test::write<WithVersion>(out, make_items(), expected.size() - 1).get(), std::bad_alloc);
    out.flush().get();
    BOOST_REQUIRE(received.empty());
    BOOST_REQUIRE_EQUAL(count, 2);

    // Rejection releases the response's item references and leaves output usable.
    reference_capacity_test::write<WithVersion>(out, make_items(), expected.size()).get();
    out.flush().get();
    received.clear();
    BOOST_REQUIRE_EQUAL(count, 2);
}

SEASTAR_THREAD_TEST_CASE(test_get_response_capacity) {
    test_response_capacity<false>();
}

SEASTAR_THREAD_TEST_CASE(test_gets_response_capacity) {
    test_response_capacity<true>();
}

SEASTAR_THREAD_TEST_CASE(test_failed_lookup_releases_earlier_hits) {
    sharded<memcache::cache> peers;
    sharded<memcache::system_stats> stats;
    peers.start(2*MB, MB).get();
    auto stop_peers = defer([&] () noexcept {
        peers.stop().get();
        smp::invoke_on_all([] { memcache::slab_holder.reset(); }).get();
    });
    stats.start(memcache::clock_type::now()).get();
    auto stop_stats = defer([&] () noexcept { stats.stop().get(); });
    memcache::sharded_cache cache(peers);
    auto local_key = [] (sstring key) {
        while (std::hash<sstring>()(key) % this_smp_shard_count() != this_shard_id()) {
            key += "x";
        }
        return key;
    };
    auto good_key = local_key("good");
    auto bad_key = local_key("bad");
    memcache::item_insertion_data good{memcache::item_key(good_key), " 0 1", "x", {}};
    memcache::item_insertion_data bad{memcache::item_key(bad_key), " 0 1", "y", {}};
    cache.set(good).get();
    cache.set(bad).get();
    auto good_item = peers.local().get(memcache::item_key(good_key));
    auto bad_item = peers.local().get(memcache::item_key(bad_key));
    auto& bad_count = reference_capacity_test::count(*bad_item);
    auto restore_count = defer([&] () noexcept { bad_count = 2; });
    bad_count = std::numeric_limits<uint32_t>::max();
    memcache::ascii_protocol protocol(cache, stats);
    std::vector<temporary_buffer<char>> received;
    output_stream<char> out(data_sink(std::make_unique<util::memory_data_sink>(received)));
    auto close_out = defer([&out] () noexcept {
        out.close().handle_exception([] (std::exception_ptr) {}).get();
    });
    auto command = "get " + good_key + " " + bad_key + "\r\n";
    auto in = util::as_input_stream(temporary_buffer<char>(command.data(), command.size()));
    auto close_in = defer([&in] () noexcept {
        in.close().handle_exception([] (std::exception_ptr) {}).get();
    });
    protocol.handle(in, out).get();
    out.flush().get();
    std::string reply;
    for (auto& b : received) {
        reply.append(b.get(), b.size());
    }
    BOOST_REQUIRE_EQUAL(reply, "SERVER_ERROR Out of memory allocating new item\r\n");
    BOOST_REQUIRE_EQUAL(reference_capacity_test::collected_items(protocol), 0);
    BOOST_REQUIRE_EQUAL(reference_capacity_test::count(*good_item), 2);
    BOOST_REQUIRE_EQUAL(bad_count, std::numeric_limits<uint32_t>::max());
    bad_count = 2;
    received.clear();
    auto retry = util::as_input_stream(temporary_buffer<char>(command.data(), command.size()));
    auto close_retry = defer([&retry] () noexcept {
        retry.close().handle_exception([] (std::exception_ptr) {}).get();
    });
    protocol.handle(retry, out).get();
    out.flush().get();
    reply.clear();
    for (auto& b : received) {
        reply.append(b.get(), b.size());
    }
    BOOST_REQUIRE(reply.starts_with("VALUE "));
    BOOST_REQUIRE(reply.ends_with("END\r\n"));
    received.clear();
    BOOST_REQUIRE_EQUAL(reference_capacity_test::count(*good_item), 2);
    BOOST_REQUIRE_EQUAL(bad_count, 2);
}
