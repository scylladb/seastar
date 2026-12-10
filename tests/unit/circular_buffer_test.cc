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
 * Copyright (C) 2017 ScyllaDB Ltd.
 */


#define BOOST_TEST_MODULE core

#include <boost/test/unit_test.hpp>
#include <stdlib.h>
#include <chrono>
#include <deque>
#include <random>
#include <ranges>
#include <vector>
#if __has_include(<version>)
#include <version>
#endif

#include <seastar/core/circular_buffer.hh>
#include <seastar/util/assert.hh>

using namespace seastar;

static_assert(std::ranges::range<circular_buffer<int>>);

BOOST_AUTO_TEST_CASE(test_erasing) {
    circular_buffer<int> buf;

    buf.push_back(3);
    buf.erase(buf.begin(), buf.end());

    BOOST_REQUIRE(buf.size() == 0);
    BOOST_REQUIRE(buf.empty());

    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    buf.push_back(5);

    buf.erase(std::remove_if(buf.begin(), buf.end(), [] (int v) { return (v & 1) == 0; }), buf.end());

    BOOST_REQUIRE(buf.size() == 3);
    BOOST_REQUIRE(!buf.empty());
    {
        auto i = buf.begin();
        BOOST_REQUIRE_EQUAL(*i++, 1);
        BOOST_REQUIRE_EQUAL(*i++, 3);
        BOOST_REQUIRE_EQUAL(*i++, 5);
        BOOST_REQUIRE(i == buf.end());
    }
}

BOOST_AUTO_TEST_CASE(test_erasing_at_beginning_or_end_does_not_invalidate_iterators) {
    // This guarantee comes from std::deque, which circular_buffer is supposed to mimic.

    circular_buffer<int> buf;

    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    buf.push_back(5);

    int* ptr_to_3 = &buf[2];
    auto iterator_to_3 = buf.begin() + 2;
    SEASTAR_ASSERT(*ptr_to_3 == 3);
    SEASTAR_ASSERT(*iterator_to_3 == 3);

    buf.erase(buf.begin(), buf.begin() + 2);

    BOOST_REQUIRE(*ptr_to_3 == 3);
    BOOST_REQUIRE(*iterator_to_3 == 3);

    buf.erase(buf.begin() + 1, buf.end());

    BOOST_REQUIRE(*ptr_to_3 == 3);
    BOOST_REQUIRE(*iterator_to_3 == 3);

    BOOST_REQUIRE(buf.size() == 1);
}

BOOST_AUTO_TEST_CASE(test_erasing_in_the_middle) {
    circular_buffer<int> buf;

    for (int i = 0; i < 10; ++i) {
        buf.push_back(i);
    }

    auto i = buf.erase(buf.begin() + 3, buf.begin() + 6);
    BOOST_REQUIRE_EQUAL(*i, 6);

    i = buf.begin();
    BOOST_REQUIRE_EQUAL(*i++, 0);
    BOOST_REQUIRE_EQUAL(*i++, 1);
    BOOST_REQUIRE_EQUAL(*i++, 2);
    BOOST_REQUIRE_EQUAL(*i++, 6);
    BOOST_REQUIRE_EQUAL(*i++, 7);
    BOOST_REQUIRE_EQUAL(*i++, 8);
    BOOST_REQUIRE_EQUAL(*i++, 9);
    BOOST_REQUIRE(i == buf.end());
}

BOOST_AUTO_TEST_CASE(test_underflow_index_iterator_comparison) {
    circular_buffer<int> buf;

    const auto seed = std::random_device()();
    std::cout << "seed=" << seed << std::endl;
    auto rnd_engine = std::mt19937(seed);
    std::uniform_int_distribution<unsigned> count_dist(0, 20);
    std::uniform_int_distribution<unsigned> bool_dist(false, true);

    auto push_back = [&buf] (unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            buf.push_back(i);
        }
    };
    auto push_front = [&buf] (unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            buf.push_front(i);
        }
    };

    for (unsigned i = 0; i < 16; ++i) {
        const auto push_back_count = count_dist(rnd_engine);
        const auto push_front_count = count_dist(rnd_engine);
        std::cout << "round[" << i << "]: " << buf.size() << " front: " << push_front_count << " back: " << push_back_count << std::endl;
        if (bool_dist(rnd_engine)) {
            push_back(push_back_count);
            push_front(std::max(20 - push_back_count, push_front_count));
        } else {
            push_front(push_front_count);
            push_back(std::max(20 - push_front_count, push_back_count));
        }

        if (buf.empty()) {
            continue;
        }

        for (auto it1 = buf.begin(); it1 != buf.end(); ++it1) {
            bool bypass = false;
            for (auto it2 = buf.end(); it2 != buf.begin(); --it2) {
                auto itl = it1;
                auto ith = it2;
                if (bypass) {
                    std::swap(itl, ith);
                }
                if (itl == ith) {
                    bypass = true;
                } else {
                    BOOST_REQUIRE(itl < ith);
                    BOOST_REQUIRE(ith > itl);
                    BOOST_REQUIRE(!(ith < itl));
                    BOOST_REQUIRE(!(itl > ith));
                }

                BOOST_REQUIRE(itl <= ith);
                BOOST_REQUIRE(itl <= itl);
                BOOST_REQUIRE(ith <= ith);
                BOOST_REQUIRE(ith >= itl);
                BOOST_REQUIRE(itl >= itl);
                BOOST_REQUIRE(ith >= ith);
            }
        }

        const auto erase_count = count_dist(rnd_engine);
        const auto offset = count_dist(rnd_engine);
        std::cout << "round[" << i << "]: " << erase_count << " @ " << offset << std::endl;
        buf.erase(buf.begin() + offset, buf.begin() + std::min(size_t(offset + erase_count), buf.size()));
    }
}

namespace {

struct aliased_tracked_item {
    static constexpr unsigned alive_magic = 0x12345678u;
    static constexpr unsigned dead_magic = 0xdeadbeefu;
    static inline int corrupted_reads = 0;
    static inline int bad_destroys = 0;

    int value;
    unsigned state = alive_magic;

    explicit aliased_tracked_item(int v) noexcept : value(v) {}
    aliased_tracked_item(const aliased_tracked_item& o) noexcept : value(o.value) {
        if (o.state != alive_magic) {
            ++corrupted_reads;
        }
    }
    aliased_tracked_item(aliased_tracked_item&& o) noexcept : value(o.value) {
        if (o.state != alive_magic) {
            ++corrupted_reads;
        }
        o.value = -1;
    }
    ~aliased_tracked_item() {
        if (state != alive_magic) {
            ++bad_destroys;
        }
        state = dead_magic;
    }
};

struct expand_test_exception {};

struct throwing_item {
    static inline int live_count = 0;
    static inline int throw_after = -1;

    int value;

    static void check_throw() {
        if (throw_after == 0) {
            throw_after = -1;
            throw expand_test_exception{};
        }
        if (throw_after > 0) {
            --throw_after;
        }
    }

    explicit throwing_item(int v) : value(v) {
        check_throw();
        ++live_count;
    }
    throwing_item(const throwing_item& o) : value(o.value) {
        check_throw();
        ++live_count;
    }
    // Intentionally not noexcept so transfer_pass1 copies instead of moving
    throwing_item(throwing_item&& o) : value(o.value) {
        check_throw();
        ++live_count;
    }
    ~throwing_item() {
        --live_count;
    }
};

}

BOOST_AUTO_TEST_CASE(test_aliased_growing_insertions) {
    using tracked = aliased_tracked_item;

    tracked::corrupted_reads = 0;
    tracked::bad_destroys = 0;

    // push_back(const T&) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.push_back(buf.front());
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, 42);
        BOOST_REQUIRE_EQUAL(buf[1].value, 42);
    }

    // push_back(T&&) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.push_back(std::move(buf.front()));
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, -1);
        BOOST_REQUIRE_EQUAL(buf[1].value, 42);
    }

    // emplace_back(member ref) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.emplace_back(buf.front().value);
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, 42);
        BOOST_REQUIRE_EQUAL(buf[1].value, 42);
    }

    // push_front(const T&) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.push_front(buf.back());
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, 42);
        BOOST_REQUIRE_EQUAL(buf[1].value, 42);
    }

    // push_front(T&&) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.push_front(std::move(buf.back()));
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, 42);
        BOOST_REQUIRE_EQUAL(buf[1].value, -1);
    }

    // emplace_front(member ref) on full buffer
    {
        circular_buffer<tracked> buf;
        buf.emplace_back(42);
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        buf.emplace_front(buf.back().value);
        BOOST_REQUIRE_EQUAL(buf.size(), 2u);
        BOOST_REQUIRE_EQUAL(buf[0].value, 42);
        BOOST_REQUIRE_EQUAL(buf[1].value, 42);
    }

    // Wrapped-around full buffer expanding at back and front
    auto make_wrapped = [] {
        circular_buffer<tracked> buf;
        buf.reserve(4);
        buf.emplace_back(1);
        buf.emplace_back(2);
        buf.emplace_back(3);
        buf.pop_front();
        buf.pop_front();
        // Now begin == 2, end == 3 (contains [3])
        buf.emplace_back(4);
        buf.emplace_back(5);
        buf.emplace_back(6);
        // Wrapped across storage boundary: logical [3, 4, 5, 6], full (size == capacity == 4)
        BOOST_REQUIRE_EQUAL(buf.size(), buf.capacity());
        return buf;
    };

    {
        auto buf = make_wrapped();
        buf.push_back(buf.front());
        std::vector<int> expected = {3, 4, 5, 6, 3};
        BOOST_REQUIRE_EQUAL(buf.size(), expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            BOOST_REQUIRE_EQUAL(buf[i].value, expected[i]);
        }
    }

    {
        auto buf = make_wrapped();
        buf.push_front(buf.back());
        std::vector<int> expected = {6, 3, 4, 5, 6};
        BOOST_REQUIRE_EQUAL(buf.size(), expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            BOOST_REQUIRE_EQUAL(buf[i].value, expected[i]);
        }
    }

    BOOST_REQUIRE_EQUAL(tracked::corrupted_reads, 0);
    BOOST_REQUIRE_EQUAL(tracked::bad_destroys, 0);
}

BOOST_AUTO_TEST_CASE(test_expand_and_emplace_exception_safety) {
    auto verify_case = [] (bool at_front, int fail_at_step) {
        throwing_item::live_count = 0;
        throwing_item::throw_after = -1;
        {
            circular_buffer<throwing_item> buf;
            buf.reserve(4);
            buf.emplace_back(10);
            buf.emplace_back(20);
            buf.emplace_back(30);
            buf.emplace_back(40);
            BOOST_REQUIRE_EQUAL(buf.size(), 4u);
            BOOST_REQUIRE_EQUAL(buf.capacity(), 4u);
            BOOST_REQUIRE_EQUAL(throwing_item::live_count, 4);

            throwing_item::throw_after = fail_at_step;
            if (at_front) {
                BOOST_REQUIRE_THROW(buf.emplace_front(buf.back().value), expand_test_exception);
            } else {
                BOOST_REQUIRE_THROW(buf.emplace_back(buf.front().value), expand_test_exception);
            }

            // Old buffer must remain intact and no leaked objects
            BOOST_REQUIRE_EQUAL(buf.size(), 4u);
            BOOST_REQUIRE_EQUAL(buf.capacity(), 4u);
            BOOST_REQUIRE_EQUAL(throwing_item::live_count, 4);
            BOOST_REQUIRE_EQUAL(buf[0].value, 10);
            BOOST_REQUIRE_EQUAL(buf[1].value, 20);
            BOOST_REQUIRE_EQUAL(buf[2].value, 30);
            BOOST_REQUIRE_EQUAL(buf[3].value, 40);
        }
        BOOST_REQUIRE_EQUAL(throwing_item::live_count, 0);
    };

    // Fail while constructing the new element (step 0)
    verify_case(false, 0);
    verify_case(true, 0);

    // Fail partway through transferring existing elements (step 3: after new_elem + 2 copies)
    verify_case(false, 3);
    verify_case(true, 3);
}
