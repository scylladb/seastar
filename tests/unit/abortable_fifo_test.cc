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
 * Copyright (C) 2022 ScyllaDB
 */

#include <array>
#include <chrono>
#include <exception>
#include <functional>
#include <stdexcept>

#include <seastar/core/thread.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/core/abortable_fifo.hh>
#include <seastar/core/abort_on_expiry.hh>
#include <seastar/core/manual_clock.hh>
#include <seastar/core/memory.hh>
#include <seastar/core/timed_out_error.hh>
#include <seastar/util/later.hh>

using namespace seastar;
using namespace std::chrono_literals;

#ifndef SEASTAR_DEFAULT_ALLOCATOR
SEASTAR_TEST_CASE(test_expired_storage_is_bounded_behind_live_entries) {
    // Initialize the thread-local default abort exception outside the samples.
    {
        abort_source as;
        as.request_abort();
    }
    const auto initially_live = memory::stats().live_objects();
    internal::abortable_fifo<int> fifo;
    fifo.push_back(1);
    fifo.push_back(2);

    auto expire_one = [&fifo] {
        abort_source as;
        fifo.push_back(3, as);
        as.request_abort();
    };
    // Cross a full 128-slot chunk before sampling so a bounded spare chunk is
    // already available. No reactor yield or assertion runs in the samples.
    for (unsigned i = 0; i < 256; ++i) {
        expire_one();
    }
    const auto before = memory::stats().live_objects();
    for (unsigned i = 0; i < 256; ++i) {
        expire_one();
    }
    const auto after = memory::stats().live_objects();

    const auto surviving_size = fifo.size();
    const auto first = fifo.front();
    fifo.pop_front();
    const auto second = fifo.front();
    fifo.pop_front();
    const auto after_cleanup = memory::stats().live_objects();

    BOOST_REQUIRE_LE(after, before);
    BOOST_REQUIRE_LE(after_cleanup, initially_live);
    BOOST_REQUIRE_EQUAL(surviving_size, 2u);
    BOOST_REQUIRE_EQUAL(first, 1);
    BOOST_REQUIRE_EQUAL(second, 2);
    BOOST_REQUIRE(fifo.empty());
    return make_ready_future<>();
}
#endif

#ifndef SEASTAR_DEFAULT_ALLOCATOR
SEASTAR_TEST_CASE(test_expired_storage_is_bounded_with_rotating_survivors) {
    {
        abort_source as;
        as.request_abort();
    }
    internal::abortable_fifo<int> fifo;
    fifo.push_back(1);
    fifo.push_back(2);
    std::array<std::array<abort_source, 256>, 2> banks;
    abort_source* survivor = nullptr;
    unsigned round = 0;
    int next = 3;
    auto rotate = [&] (unsigned rounds) {
        for (unsigned r = 0; r < rounds; ++r, ++round) {
            auto& bank = banks[round % 2];
            for (auto& as : bank) {
                as = abort_source();
                fifo.push_back(next++, as);
            }
            if (survivor) {
                survivor->request_abort();
            }
            const unsigned keep = round % bank.size();
            for (unsigned i = 0; i < bank.size(); ++i) {
                const auto index = (i * 73 + round) % bank.size();
                if (index != keep) {
                    bank[index].request_abort();
                }
            }
            survivor = &bank[keep];
        }
    };
    // Two permanent survivors pin the old FIFO. A third survivor moves between
    // chunks while interior cancellations arrive in a permuted order.
    rotate(4);
    const auto before = memory::stats().live_objects();
    rotate(64);
    const auto after = memory::stats().live_objects();
    const auto size = fifo.size();
    fifo.pop_front();
    fifo.pop_front();
    const auto last = fifo.front();
    survivor->request_abort();
    BOOST_REQUIRE_LE(after, before + 1);
    BOOST_REQUIRE_EQUAL(size, 3u);
    BOOST_REQUIRE_EQUAL(last, next - 256 + (round - 1) % 256);
    BOOST_REQUIRE(fifo.empty());
    return make_ready_future<>();
}
#endif

SEASTAR_TEST_CASE(test_after_abort_can_enqueue_after_expiry) {
    std::function<void()> after_abort;
    unsigned abort_count = 0;
    struct on_abort {
        std::function<void()>& after;
        unsigned& count;
        void operator()(int&) noexcept { ++count; }
        void after_abort() noexcept { after(); }
    };
    internal::abortable_fifo<int, on_abort> fifo(on_abort{after_abort, abort_count});
    fifo.reserve(2);
    abort_source as;
    fifo.push_back(1);
    fifo.push_back(2, as);
    fifo.push_back(3);

    size_t size_after_abort = 0;
    int front_after_abort = 0;
    after_abort = [&] {
        size_after_abort = fifo.size();
        front_after_abort = fifo.front();
        fifo.push_back(4);
    };
    as.request_abort();

    BOOST_REQUIRE_EQUAL(abort_count, 1u);
    BOOST_REQUIRE_EQUAL(size_after_abort, 2u);
    BOOST_REQUIRE_EQUAL(front_after_abort, 1);
    for (int expected : {1, 3, 4}) {
        BOOST_REQUIRE_EQUAL(fifo.front(), expected);
        fifo.pop_front();
    }
    BOOST_REQUIRE(fifo.empty());
    return make_ready_future<>();
}

// after_abort may enqueue a new subscription while the expired entry's
// callback is still unwinding, including when its chunk became empty.
SEASTAR_TEST_CASE(test_after_abort_can_subscribe_after_chunk_empties) {
    std::function<void()> after_abort;
    unsigned abort_count = 0;
    struct on_abort {
        std::function<void()>& after;
        unsigned& count;
        void operator()(int&) noexcept { ++count; }
        void after_abort() noexcept { after(); }
    };
    internal::abortable_fifo<int, on_abort> fifo(on_abort{after_abort, abort_count});
    fifo.reserve(2);
    abort_source first;
    abort_source next;
    fifo.push_back(1);
    fifo.push_back(2, first);
    after_abort = [&] {
        if (abort_count == 1) {
            fifo.push_back(4, next);
        }
    };
    first.request_abort();
    BOOST_REQUIRE_EQUAL(abort_count, 1u);
    BOOST_REQUIRE_EQUAL(fifo.size(), 2u);
    next.request_abort();
    BOOST_REQUIRE_EQUAL(abort_count, 2u);
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    for (int expected : {1}) {
        BOOST_REQUIRE_EQUAL(fifo.front(), expected);
        fifo.pop_front();
    }
    BOOST_REQUIRE(fifo.empty());
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_payload_construction_failure_releases_pooled_entry) {
    struct payload {
        int value;
        unsigned& live;
        bool fail_move = false;
        payload(int value, unsigned& live) : value(value), live(live) {
            if (value < 0) {
                throw std::runtime_error("payload construction failed");
            }
            ++live;
        }
        payload(payload&& other) : value(other.value), live(other.live) {
            if (other.fail_move) {
                throw std::runtime_error("payload move failed");
            }
            ++live;
        }
        ~payload() { --live; }
    };
    struct on_abort {
        void operator()(payload&) noexcept {}
    };
    unsigned live = 0;
    {
        internal::abortable_fifo<payload, on_abort> fifo;
        fifo.emplace_back(1, live);
        // The singleton exists, so these failures occur after acquiring a
        // pooled node. Exercise both emplace and append's rollback paths.
        BOOST_REQUIRE_THROW(fifo.emplace_back(-1, live), std::runtime_error);
        BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
        BOOST_REQUIRE_EQUAL(live, 1u);
        {
            payload source(2, live);
            source.fail_move = true;
            BOOST_REQUIRE_THROW(fifo.push_back(std::move(source)), std::runtime_error);
            BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
            BOOST_REQUIRE_EQUAL(live, 2u);
        }
        fifo.emplace_back(2, live);
        fifo.emplace_back(3, live);
        BOOST_REQUIRE_EQUAL(fifo.size(), 3u);
        BOOST_REQUIRE_EQUAL(live, 3u);
        for (int expected : {1, 2, 3}) {
            BOOST_REQUIRE_EQUAL(fifo.front().value, expected);
            fifo.pop_front();
        }
        BOOST_REQUIRE(fifo.empty());
    }
    BOOST_REQUIRE_EQUAL(live, 0u);
    {
        // A full pooled chunk forces the failed append to acquire a new
        // chunk. Its rollback must leave subsequent FIFO operations usable.
        internal::abortable_fifo<payload, on_abort> fifo;
        for (int i = 1; i <= 129; ++i) {
            fifo.emplace_back(i, live);
        }
        BOOST_REQUIRE_THROW(fifo.emplace_back(-1, live), std::runtime_error);
        BOOST_REQUIRE_EQUAL(fifo.size(), 129u);
        BOOST_REQUIRE_EQUAL(live, 129u);
        fifo.emplace_back(130, live);
        for (int i = 1; i <= 130; ++i) {
            BOOST_REQUIRE_EQUAL(fifo.front().value, i);
            fifo.pop_front();
        }
        BOOST_REQUIRE(fifo.empty());
    }
    BOOST_REQUIRE_EQUAL(live, 0u);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_fifo_order_survives_empty_middle_chunk) {
    int last_aborted = -1;
    struct on_abort {
        int& last;
        void operator()(int& value) noexcept { last = value; }
    };
    internal::abortable_fifo<int, on_abort> fifo(on_abort{last_aborted});
    std::array<abort_source, 385> sources;
    for (unsigned i = 0; i < sources.size(); ++i) {
        fifo.push_back(int(i), sources[i]);
    }
    // Keep sparse survivors on both sides of a wholly expired middle chunk.
    // A stride coprime to 385 also expires front and back positions out of order.
    for (unsigned i = 0; i < sources.size(); ++i) {
        const unsigned index = i * 17 % sources.size();
        if (index != 0 && index != 17 && index != 127 && index != 258 && index != 384) {
            sources[index].request_abort();
        }
    }
    BOOST_REQUIRE_EQUAL(fifo.size(), 5u);
    for (int i = 385; i <= 512; ++i) {
        fifo.push_back(i);
    }
    // The last live entry may be followed by expired slots. Associating
    // another abort source must select the last live entry instead.
    abort_source last;
    fifo.make_back_abortable(last);
    last.request_abort();
    BOOST_REQUIRE_EQUAL(last_aborted, 512);
    abort_source previous;
    fifo.make_back_abortable(previous);
    previous.request_abort();
    BOOST_REQUIRE_EQUAL(last_aborted, 511);
    for (int expected : {0, 17, 127, 258, 384}) {
        BOOST_REQUIRE_EQUAL(fifo.front(), expected);
        fifo.pop_front();
    }
    for (int expected = 385; expected <= 510; ++expected) {
        BOOST_REQUIRE_EQUAL(fifo.front(), expected);
        fifo.pop_front();
    }
    BOOST_REQUIRE(fifo.empty());
    return make_ready_future<>();
}

#ifndef SEASTAR_DEFAULT_ALLOCATOR
SEASTAR_TEST_CASE(test_reserved_storage_survives_drain_and_refill) {
    internal::abortable_fifo<int> fifo;
    constexpr unsigned count = 257;
    fifo.reserve(count);
    const auto before_first = memory::stats().mallocs();
    for (unsigned i = 0; i < count; ++i) {
        fifo.push_back(i);
    }
    const auto first_allocations = memory::stats().mallocs() - before_first;
    bool ordered = true;
    for (unsigned i = 0; i < count; ++i) {
        ordered &= fifo.front() == int(i);
        fifo.pop_front();
    }
    const bool drained = fifo.empty();
    const auto before_refill = memory::stats().mallocs();
    for (unsigned i = 0; i < count; ++i) {
        fifo.push_back(i);
    }
    const auto refill_allocations = memory::stats().mallocs() - before_refill;
    for (unsigned i = 0; i < count; ++i) {
        ordered &= fifo.front() == int(i);
        fifo.pop_front();
    }
    // Reserve covers pooled storage; the separate singleton can still
    // allocate. Refilling must not need more allocations than the first fill.
    // No yield or framework assertion occurs between the allocation samples.
    BOOST_REQUIRE(drained);
    BOOST_REQUIRE(ordered);
    BOOST_REQUIRE(fifo.empty());
    BOOST_REQUIRE_LE(refill_allocations, first_allocations);
    return make_ready_future<>();
}
#endif

SEASTAR_TEST_CASE(test_destruction_detaches_live_abort_subscriptions) {
    // More than two chunks, including a partly filled chunk, exercises
    // active-chunk destruction with both constructed and unused slots.
    std::array<abort_source, 258> sources;
    unsigned abort_count = 0;
    struct on_abort {
        unsigned& count;
        void operator()(int&) noexcept { ++count; }
    };
    {
        internal::abortable_fifo<int, on_abort> fifo(on_abort{abort_count});
        for (unsigned i = 0; i < sources.size(); ++i) {
            fifo.push_back(int(i), sources[i]);
        }
        BOOST_REQUIRE_EQUAL(fifo.size(), sources.size());
    }
    // These sources outlive the queue. Destruction must have unregistered
    // every callback; no callback may access the destroyed queue afterwards.
    for (auto& as : sources) {
        as.request_abort();
    }
    BOOST_REQUIRE_EQUAL(abort_count, 0u);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(test_no_abortable_operations) {
    internal::abortable_fifo<int> fifo;

    BOOST_REQUIRE(fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);
    BOOST_REQUIRE(!bool(fifo));

    fifo.push_back(1);

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);

    fifo.push_back(2);
    fifo.push_back(3);

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 3u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);

    fifo.pop_front();

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 2u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 2);

    fifo.pop_front();

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 3);

    fifo.pop_front();

    BOOST_REQUIRE(fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);
    BOOST_REQUIRE(!bool(fifo));

    return make_ready_future<>();
}

SEASTAR_THREAD_TEST_CASE(test_abortable_operations) {
    std::vector<int> expired;
    struct my_expiry {
        std::vector<int>& e;
        void operator()(int& v) noexcept { e.push_back(v); }
    };

    internal::abortable_fifo<int, my_expiry> fifo(my_expiry{expired});
    abort_source as;

    fifo.push_back(1, as);

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);

    as.request_abort();
    yield().get();

    BOOST_REQUIRE(fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);
    BOOST_REQUIRE(!bool(fifo));
    BOOST_REQUIRE_EQUAL(expired.size(), 1u);
    BOOST_REQUIRE_EQUAL(expired[0], 1);

    expired.clear();
    as = abort_source();

    fifo.push_back(1);
    fifo.push_back(2, as);
    fifo.push_back(3);

    as.request_abort();
    yield().get();

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 2u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(expired.size(), 1u);
    BOOST_REQUIRE_EQUAL(expired[0], 2);
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE_EQUAL(fifo.front(), 3);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);

    expired.clear();

    abort_source as1, as2;

    fifo.push_back(1, as1);
    fifo.push_back(2, as1);
    fifo.push_back(3);
    fifo.push_back(4, as2);

    as1.request_abort();
    yield().get();

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 2u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(expired.size(), 2u);
    std::sort(expired.begin(), expired.end());
    BOOST_REQUIRE_EQUAL(expired[0], 1);
    BOOST_REQUIRE_EQUAL(expired[1], 2);
    BOOST_REQUIRE_EQUAL(fifo.front(), 3);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE_EQUAL(fifo.front(), 4);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);

    expired.clear();

    as = abort_source();

    fifo.push_back(1);
    fifo.push_back(2, as);
    fifo.push_back(3, as);
    fifo.push_back(4, as);

    as.request_abort();
    yield().get();

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(expired.size(), 3u);
    std::sort(expired.begin(), expired.end());
    BOOST_REQUIRE_EQUAL(expired[0], 2);
    BOOST_REQUIRE_EQUAL(expired[1], 3);
    BOOST_REQUIRE_EQUAL(expired[2], 4);
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);

    expired.clear();
    as = abort_source();

    fifo.push_back(1);
    fifo.push_back(2, as);
    fifo.push_back(3, as);
    fifo.push_back(4, as);
    fifo.push_back(5);

    as.request_abort();
    yield().get();

    BOOST_REQUIRE_EQUAL(fifo.size(), 2u);
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE_EQUAL(fifo.front(), 5);
    fifo.pop_front();
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);
}

SEASTAR_THREAD_TEST_CASE(test_abort_exception) {
    struct entry {
        int value;
        std::exception_ptr ex;
    };
    std::vector<entry> expired;
    struct my_expiry {
        std::vector<entry>& e;
        void operator()(int& v, const std::optional<std::exception_ptr>& ex) noexcept { e.push_back(entry{v, ex.value_or(nullptr)}); }
    };

    internal::abortable_fifo<int, my_expiry> fifo(my_expiry{expired});
    auto aoe = abort_on_expiry<manual_clock>(manual_clock::now() + 1s);

    fifo.push_back(1, aoe.abort_source());

    BOOST_REQUIRE(!fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 1u);
    BOOST_REQUIRE(bool(fifo));
    BOOST_REQUIRE_EQUAL(fifo.front(), 1);

    manual_clock::advance(1s);
    yield().get();

    BOOST_REQUIRE(fifo.empty());
    BOOST_REQUIRE_EQUAL(fifo.size(), 0u);
    BOOST_REQUIRE(!bool(fifo));
    BOOST_REQUIRE_EQUAL(expired.size(), 1u);
    BOOST_REQUIRE_EQUAL(expired[0].value, 1);
    BOOST_REQUIRE(expired[0].ex);
    BOOST_REQUIRE_THROW(std::rethrow_exception(expired[0].ex), timed_out_error);
}
