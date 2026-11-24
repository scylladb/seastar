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
 *  Copyright (C) 2018 Scylladb, Ltd.
 */

#include <seastar/testing/thread_test_case.hh>

#include <seastar/core/shard_id.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/smp.hh>
#include <seastar/util/assert.hh>
#include <seastar/util/defer.hh>

#include <atomic>
#include <ranges>

using namespace seastar;

namespace {
class invoke_on_during_stop final : public peering_sharded_service<invoke_on_during_stop> {
    bool flag = false;

public:
    future<> stop() {
        return container().invoke_on(0, [] (invoke_on_during_stop& instance) {
            instance.flag = true;
        });
    }

    ~invoke_on_during_stop() {
        if (this_shard_id() == 0) {
            SEASTAR_ASSERT(flag);
        }
    }
};
}

SEASTAR_THREAD_TEST_CASE(invoke_on_during_stop_test) {
    sharded<invoke_on_during_stop> s;
    s.start().get();
    s.stop().get();
}

class peering_counter : public peering_sharded_service<peering_counter> {
public:
    future<int> count() const {
        return container().map_reduce(adder<int>(), [] (auto& pc) { return 1; });
    }

    future<int> count_from(int base) const {
        return container().map_reduce0([] (auto& pc) { return 1; }, base, std::plus<int>());
    }

    future<int> count_from_const(int base) const {
        return container().map_reduce0(&peering_counter::get_1_c, base, std::plus<int>());
    }

    future<int> count_from_mutate(int base) {
        return container().map_reduce0(&peering_counter::get_1_m, base, std::plus<int>());
    }

    future<int> count_const() const {
        return container().map_reduce(adder<int>(), &peering_counter::get_1_c);
    }

    future<int> count_mutate() {
        return container().map_reduce(adder<int>(), &peering_counter::get_1_m);
    }

private:
    future<int> get_1_c() const {
        return make_ready_future<int>(1);
    }

    future<int> get_1_m() {
        return make_ready_future<int>(1);
    }
};

SEASTAR_THREAD_TEST_CASE(test_const_map_reduces) {
    sharded<peering_counter> c;
    c.start().get();

    BOOST_REQUIRE_EQUAL(c.local().count().get(), this_smp_shard_count());
    BOOST_REQUIRE_EQUAL(c.local().count_from(1).get(), this_smp_shard_count() + 1);

    c.stop().get();
}

SEASTAR_THREAD_TEST_CASE(test_member_map_reduces) {
    sharded<peering_counter> c;
    c.start().get();

    BOOST_REQUIRE_EQUAL(std::as_const(c.local()).count_const().get(), this_smp_shard_count());
    BOOST_REQUIRE_EQUAL(c.local().count_mutate().get(), this_smp_shard_count());
    BOOST_REQUIRE_EQUAL(std::as_const(c.local()).count_from_const(1).get(), this_smp_shard_count() + 1);
    BOOST_REQUIRE_EQUAL(c.local().count_from_mutate(1).get(), this_smp_shard_count() + 1);
    c.stop().get();
}

class mydata {
public:
    int x = 1;
    future<> stop() {
        return make_ready_future<>();
    }
};

SEASTAR_THREAD_TEST_CASE(invoke_on_preserves_lvalues_and_moves_rvalues) {
    sharded<mydata> s;
    s.start().get();
    auto stop = defer([&s] () noexcept { s.stop().get(); });

    for (unsigned shard = 0; shard < this_smp_shard_count(); ++shard) {
        sstring value = "preserved argument";
        const auto receive = [] (mydata&, sstring arg) { return arg; };
        BOOST_REQUIRE_EQUAL(s.invoke_on(shard, receive, value).get(), "preserved argument");
        BOOST_REQUIRE_EQUAL(value, "preserved argument");
        BOOST_REQUIRE_EQUAL(s.invoke_on(shard, smp_submit_to_options{}, receive, value).get(), "preserved argument");
        BOOST_REQUIRE_EQUAL(value, "preserved argument");

        const auto consume = [] (mydata&, std::unique_ptr<int> arg) { return *arg; };
        auto owned = std::make_unique<int>(42);
        BOOST_REQUIRE_EQUAL(s.invoke_on(shard, consume, std::move(owned)).get(), 42);
        BOOST_REQUIRE(!owned);
        owned = std::make_unique<int>(43);
        BOOST_REQUIRE_EQUAL(s.invoke_on(shard, smp_submit_to_options{}, consume, std::move(owned)).get(), 43);
        BOOST_REQUIRE(!owned);
    }
}

SEASTAR_THREAD_TEST_CASE(invoke_map_returns_non_future_value) {
    seastar::sharded<mydata> s;
    s.start().get();
    s.map([] (mydata& m) {
        return m.x;
    }).then([] (std::vector<int> results) {
        for (auto& x : results) {
            SEASTAR_ASSERT(x == 1);
        }
    }).get();
    s.stop().get();
};

SEASTAR_THREAD_TEST_CASE(invoke_map_returns_future_value) {
    seastar::sharded<mydata> s;
    s.start().get();
    s.map([] (mydata& m) {
        return make_ready_future<int>(m.x);
    }).then([] (std::vector<int> results) {
        for (auto& x : results) {
            SEASTAR_ASSERT(x == 1);
        }
    }).get();
    s.stop().get();
}

SEASTAR_THREAD_TEST_CASE(invoke_map_returns_future_value_from_thread) {
    seastar::sharded<mydata> s;
    s.start().get();
    s.map([] (mydata& m) {
        return seastar::async([&m] {
            return m.x;
        });
    }).then([] (std::vector<int> results) {
        for (auto& x : results) {
            SEASTAR_ASSERT(x == 1);
        }
    }).get();
    s.stop().get();
}

SEASTAR_THREAD_TEST_CASE(failed_sharded_start_doesnt_hang) {
    class fail_to_start {
    public:
        fail_to_start() { throw 0; }
    };

    seastar::sharded<fail_to_start> s;
    s.start().then_wrapped([] (auto&& fut) { fut.ignore_ready_future(); }).get();
}

// If constructing the service fails on just one shard, start() should stop
// and destroy the instances it already constructed on the other shards, and
// fail with the constructor's exception.
SEASTAR_THREAD_TEST_CASE(failed_sharded_start_stops_started_instances) {
    static std::atomic<unsigned> constructed;
    static std::atomic<unsigned> stopped;
    static std::atomic<unsigned> destroyed;
    class fail_on_last_shard {
    public:
        fail_on_last_shard() {
            if (this_shard_id() == this_smp_shard_count() - 1) {
                throw std::runtime_error("fail_on_last_shard");
            }
            ++constructed;
        }
        ~fail_on_last_shard() { ++destroyed; }
        future<> stop() {
            ++stopped;
            return make_ready_future<>();
        }
    };

    seastar::sharded<fail_on_last_shard> s;
    BOOST_REQUIRE_EXCEPTION(s.start().get(), std::runtime_error, [] (const std::runtime_error& e) {
        return std::string_view(e.what()) == "fail_on_last_shard";
    });
    BOOST_REQUIRE_EQUAL(constructed.load(), this_smp_shard_count() - 1);
    BOOST_REQUIRE_EQUAL(stopped.load(), this_smp_shard_count() - 1);
    BOOST_REQUIRE_EQUAL(destroyed.load(), this_smp_shard_count() - 1);
}

// A service with an overloaded stop() must still have stop() called by
// sharded<>::stop(), even though &Service::stop is ambiguous.
SEASTAR_THREAD_TEST_CASE(overloaded_stop_is_called) {
    static std::atomic<unsigned> stopped;
    class overloaded_stop {
    public:
        future<> stop() {
            ++stopped;
            return make_ready_future<>();
        }
        future<> stop(bool) {
            return stop();
        }
    };
    static_assert(internal::sharded_has_stop<overloaded_stop>);

    struct unique_stop {
        // Declare a valid, unambiguous stop signature for the trait check.
        future<> stop();
    };
    struct stop_requires_argument {
        // Require an argument to preserve detection of invalid stop signatures.
        future<> stop(bool);
    };
    struct stop_returns_void {
        // Return void to preserve detection of invalid stop return types.
        void stop();
    };
    struct without_stop {};
    static_assert(internal::sharded_has_stop<unique_stop>);
    // Invalid unique signatures must be detected so invoking stop() fails.
    static_assert(internal::sharded_has_stop<stop_requires_argument>);
    static_assert(internal::sharded_has_stop<stop_returns_void>);
    static_assert(!internal::sharded_has_stop<without_stop>);

    seastar::sharded<overloaded_stop> s;
    s.start().get();
    s.stop().get();
    BOOST_REQUIRE_EQUAL(stopped.load(), this_smp_shard_count());
}

class argument {
    int _x;
public:
    argument() : _x(this_shard_id()) {}
    int get() const { return _x; }
};

class service {
public:
    void fn_local(argument& arg) {
        BOOST_REQUIRE_EQUAL(arg.get(), this_shard_id());
    }

    void fn_sharded(sharded<argument>& arg) {
        BOOST_REQUIRE_EQUAL(arg.local().get(), this_shard_id());
    }

    void fn_sharded_param(int arg) {
        BOOST_REQUIRE_EQUAL(arg, this_shard_id());
    }
};

SEASTAR_THREAD_TEST_CASE(invoke_on_all_sharded_arg) {
    seastar::sharded<service> srv;
    srv.start().get();
    seastar::sharded<argument> arg;
    arg.start().get();

    srv.invoke_on_all(&service::fn_local, std::ref(arg)).get();
    srv.invoke_on_all(&service::fn_sharded, std::ref(arg)).get();
    srv.invoke_on_all(&service::fn_sharded_param, sharded_parameter([&arg] { return arg.local().get(); })).get();

    srv.stop().get();
    arg.stop().get();
}

SEASTAR_THREAD_TEST_CASE(invoke_on_modifiers) {
    class checker {
    public:
        future<> fn(int a) {
            return make_ready_future<>();
        }
    };

    seastar::sharded<checker> srv;
    srv.start().get();
    int a = 42;

    srv.invoke_on_all([a] (checker& s) { return s.fn(a); }).get();
    srv.invoke_on_all([a] (checker& s) mutable { return s.fn(a); }).get();
    srv.invoke_on_others([a] (checker& s) { return s.fn(a); }).get();
    srv.invoke_on_others([a] (checker& s) mutable { return s.fn(a); }).get();

    srv.stop().get();
}

class coordinator_synced_shard_map : public peering_sharded_service<coordinator_synced_shard_map> {
    std::vector<unsigned> unsigned_per_shard;
    unsigned coordinator_id;

public:
    coordinator_synced_shard_map(unsigned coordinator_id) : unsigned_per_shard(this_smp_shard_count()), coordinator_id(coordinator_id) {}

    future<> sync(unsigned value) {
        return container().invoke_on(coordinator_id, [shard_id = this_shard_id(), value] (coordinator_synced_shard_map& s) {
            s.unsigned_per_shard[shard_id] = value;
        });
    }

    unsigned get_synced(int shard_id) {
        SEASTAR_ASSERT(this_shard_id() == coordinator_id);
        return unsigned_per_shard[shard_id];
    }
};

SEASTAR_THREAD_TEST_CASE(invoke_on_range_contiguous) {
    sharded<coordinator_synced_shard_map> s;
    auto coordinator_id = this_shard_id();
    s.start(coordinator_id).get();

    auto mid = this_smp_shard_count() / 2;
    auto half1 = std::views::iota(0u, mid);
    auto half1_id = 1;
    auto half2 = std::views::iota(mid, this_smp_shard_count());
    auto half2_id = 2;

    auto f1 = s.invoke_on(half1, [half1_id] (coordinator_synced_shard_map& s) { return s.sync(half1_id); });
    auto f2 = s.invoke_on(half2, [half2_id] (coordinator_synced_shard_map& s) { return s.sync(half2_id); });
    f1.get();
    f2.get();

    auto f3 = s.invoke_on(coordinator_id, [mid, half1_id, half2_id] (coordinator_synced_shard_map& s) {
        for (unsigned i = 0; i < mid; ++i) {
            BOOST_REQUIRE_EQUAL(half1_id, s.get_synced(i));
        }
        for (unsigned i = mid; i < this_smp_shard_count(); ++i) {
            BOOST_REQUIRE_EQUAL(half2_id, s.get_synced(i));
        }
    });
    f3.get();

    s.stop().get();
}

SEASTAR_THREAD_TEST_CASE(invoke_on_range_fragmented) {
    sharded<coordinator_synced_shard_map> s;
    auto coordinator_id = this_shard_id();
    s.start(coordinator_id).get();

    // TODO: migrate to C++23 std::views::stride
    auto even = std::views::iota(0u, this_smp_shard_count()) | std::views::filter([](int i) { return i % 2 == 0; });
    auto even_id = 1;
    auto odd = std::views::iota(1u, this_smp_shard_count()) | std::views::filter([](int i) { return i % 2 == 1; });
    auto odd_id = 2;

    auto f1 = s.invoke_on(even, [even_id] (coordinator_synced_shard_map& s) { return s.sync(even_id); });
    auto f2 = s.invoke_on(odd, [odd_id] (coordinator_synced_shard_map& s) { return s.sync(odd_id); });
    f1.get();
    f2.get();

    auto f3 = s.invoke_on(coordinator_id, [even_id, odd_id] (coordinator_synced_shard_map& s) {
        for (unsigned i = 0; i < this_smp_shard_count(); i += 2) {
            BOOST_REQUIRE_EQUAL(even_id, s.get_synced(i));
        }
        for (unsigned i = 1; i < this_smp_shard_count(); i += 2) {
            BOOST_REQUIRE_EQUAL(odd_id, s.get_synced(i));
        }
    });
    f3.get();

    s.stop().get();
}
