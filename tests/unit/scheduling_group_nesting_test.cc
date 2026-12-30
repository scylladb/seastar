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
 * Copyright (C) 2025 ScyllaDB Ltd.
 */

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/chrono.h>
#include <array>
#include <vector>
#include <chrono>

#include <seastar/core/thread.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/testing/test_runner.hh>
#include <seastar/testing/random.hh>
#include <seastar/core/when_all.hh>
#include <seastar/core/with_scheduling_group.hh>
#include <seastar/core/reactor.hh>
#include <seastar/core/metrics_api.hh>
#include <seastar/core/sleep.hh>
#include <seastar/util/later.hh>

using namespace seastar;

struct layout {
    std::vector<seastar::scheduling_supergroup> sgroups;
    std::vector<seastar::scheduling_group> groups;

    static future<layout> create();
    future<> destroy();
};

future<layout> layout::create() {
    layout ret;

    fmt::print("Creating supergroups\n");
    ret.sgroups.resize(2);
    ret.sgroups[0] = co_await seastar::create_scheduling_supergroup(100);
    ret.sgroups[1] = co_await seastar::create_scheduling_supergroup(100);

    fmt::print("Creating groups\n");
    ret.groups.resize(9);
    ret.groups[0] = co_await seastar::create_scheduling_group("g1", 100);
    ret.groups[1] = co_await seastar::create_scheduling_group("g2", 100);
    ret.groups[2] = co_await seastar::create_scheduling_group("g3", 100);
    ret.groups[3] = co_await seastar::create_scheduling_group("g11", "g11", 100, ret.sgroups[0]);
    ret.groups[4] = co_await seastar::create_scheduling_group("g21", "g21", 100, ret.sgroups[0]);
    ret.groups[5] = co_await seastar::create_scheduling_group("g31", "g31", 100, ret.sgroups[0]);
    ret.groups[6] = co_await seastar::create_scheduling_group("g12", "g12", 100, ret.sgroups[1]);
    ret.groups[7] = co_await seastar::create_scheduling_group("g22", "g22", 100, ret.sgroups[1]);
    ret.groups[8] = co_await seastar::create_scheduling_group("g32", "g32", 100, ret.sgroups[1]);

    co_return ret;
}

future<> layout::destroy() {
    for (auto sg : groups) {
        co_await seastar::destroy_scheduling_group(sg);
    }
    for (auto sg : sgroups) {
        co_await seastar::destroy_scheduling_supergroup(sg);
    }
}

SEASTAR_TEST_CASE(test_basic_ops) {
    auto l = co_await layout::create();
    BOOST_CHECK_EXCEPTION(co_await seastar::destroy_scheduling_supergroup(l.sgroups[0]), std::runtime_error, [] (const std::runtime_error& e) {
        return e.what() == sstring("Supergroup is still populated, destroy all subgroups first");
    });
    auto ssg = internal::scheduling_supergroup_for(l.groups[0]);
    BOOST_CHECK(ssg == scheduling_supergroup());
    ssg = internal::scheduling_supergroup_for(l.groups[6]);
    BOOST_CHECK(!ssg.is_root());
    BOOST_CHECK(ssg.index() == 1);
    BOOST_CHECK(ssg == l.sgroups[1]);
    co_await l.destroy();
}

static metrics::histogram reactor_stalls() {
    const auto& values = metrics::impl::get_value_map();
    auto mf = values.find("reactor_stalls");
    if (mf == values.end()) {
        return {};
    }
    BOOST_REQUIRE_EQUAL(mf->second.size(), 1);
    return mf->second.begin()->second->get_function()().get_histogram();
}

static uint64_t stalls_longer_than(const metrics::histogram& h, std::chrono::microseconds duration) {
    uint64_t shorter = 0;
    for (const auto& b : h.buckets) {
        if (b.upper_bound <= duration.count()) {
            shorter = b.count;
        }
    }
    return h.sample_count - shorter;
}

static future<uint64_t> long_stalls_in(scheduling_group sg) {
    constexpr auto busy = std::chrono::milliseconds(50);
    auto before = stalls_longer_than(reactor_stalls(), busy / 2);
    co_await with_scheduling_group(sg, [busy] {
        auto stop = std::chrono::steady_clock::now() + busy;
        while (std::chrono::steady_clock::now() < stop) ;
    });
    co_return stalls_longer_than(reactor_stalls(), busy / 2) - before;
}

// Reproduces scylladb/seastar#3763
SEASTAR_TEST_CASE(test_stall_in_nested_group_is_counted_once) {
    auto ssg = co_await create_scheduling_supergroup(100);
    auto flat = co_await create_scheduling_group("flat", "flat", 100);
    auto nested = co_await create_scheduling_group("nested", "nstd", 100, ssg);

    auto flat_stalls = co_await long_stalls_in(flat);
    auto nested_stalls = co_await long_stalls_in(nested);

    co_await destroy_scheduling_group(nested);
    co_await destroy_scheduling_group(flat);
    co_await destroy_scheduling_supergroup(ssg);

    BOOST_REQUIRE_EQUAL(flat_stalls, 1);
    BOOST_CHECK_EQUAL(nested_stalls, 1);
}

#ifndef SEASTAR_SHUFFLE_TASK_QUEUE
// Describes how a scheduling group loads the CPU
struct worker {
    std::chrono::microseconds task_time; // for how long a single task spins
    unsigned concurrency; // how many tasks run in the group
    bool in_thread; // run tasks in seastar threads, not in continuations
    std::chrono::milliseconds busy = std::chrono::milliseconds(0); // for how long tasks keep running before going idle
    std::chrono::milliseconds idle = std::chrono::milliseconds(0); // for how long tasks sleep then, zero for always busy
};

static future<> run_busyloops(std::vector<seastar::scheduling_group> groups, std::vector<worker> workers, std::vector<float> expected, float tolerance = 0.07) {
    using clock = std::chrono::steady_clock;
    std::vector<clock::duration> runtimes;
    std::vector<future<>> f;
    bool keep_going = true;

    auto spin_and_account = [] (clock::duration& runtime, worker w) {
        auto start = clock::now();
        auto stop = start + w.task_time;
        while (clock::now() < stop) ;
        runtime += clock::now() - start;
    };
    auto run_and_account = [&keep_going, &spin_and_account] (clock::duration& runtime, worker w) -> future<> {
        auto busy_until = clock::now() + w.busy;
        do {
            spin_and_account(runtime, w);
            co_await yield();
            if (w.idle != std::chrono::milliseconds(0) && clock::now() >= busy_until) {
                co_await seastar::sleep(w.idle);
                busy_until = clock::now() + w.busy;
            }
        } while (keep_going);
    };
    auto run_and_account_in_thread = [&keep_going, &spin_and_account] (seastar::scheduling_group sg, clock::duration& runtime, worker w) {
        seastar::thread_attributes attr;
        attr.sched_group = sg;
        return seastar::async(attr, [&keep_going, &spin_and_account, &runtime, w] {
            auto busy_until = clock::now() + w.busy;
            do {
                spin_and_account(runtime, w);
                seastar::thread::yield();
                if (w.idle != std::chrono::milliseconds(0) && clock::now() >= busy_until) {
                    seastar::sleep(w.idle).get();
                    busy_until = clock::now() + w.busy;
                }
            } while (keep_going);
        });
    };
    runtimes.reserve(groups.size());
    for (unsigned i = 0; i < groups.size(); i++) {
        runtimes.push_back(clock::duration::zero());
        for (unsigned t = 0; t < workers[i].concurrency; t++) {
            if (workers[i].in_thread) {
                f.push_back(run_and_account_in_thread(groups[i], runtimes.back(), workers[i]));
            } else {
                f.push_back(with_scheduling_group(groups[i], [&r = runtimes.back(), w = workers[i], &run_and_account] { return run_and_account(r, w); }));
            }
        }
    }

    auto warmup = std::chrono::milliseconds(20);
    fmt::print("Warmup for {}\n", warmup);
    co_await seastar::sleep(warmup);
    for (auto& r : runtimes) {
        r = clock::duration::zero();
    }

    auto sample_period = std::chrono::milliseconds(100);
    auto stop_at = clock::now() + std::chrono::minutes(2);
    bool ok = true;

  do {
    fmt::print("Do counting for {}\n", sample_period);
    co_await seastar::sleep(sample_period);

    auto adjusted_runtime = [&] (unsigned i) {
        return std::chrono::duration<double, std::micro>(runtimes[i]).count() / expected[i];
    };
    double average_adjusted_runtime = 0;
    for (unsigned i = 0; i < groups.size(); i++) {
        average_adjusted_runtime += adjusted_runtime(i);
    }
    average_adjusted_runtime /= groups.size();

    ok = true;
    fmt::print("--------8<--------\n");
    for (unsigned i = 0; i < groups.size(); i++) {
        auto dev = std::abs(adjusted_runtime(i) - average_adjusted_runtime) / average_adjusted_runtime;
        fmt::print("{}: runtime={} expected={:.2f} adjusted={:.0f}us deviation={:.2f}\n", i,
                std::chrono::duration_cast<std::chrono::microseconds>(runtimes[i]), expected[i], adjusted_runtime(i), dev);
        ok &= (dev < tolerance);
    }
    sample_period = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::duration_cast<std::chrono::duration<double>>(sample_period) * 1.618);
  } while (!ok && (clock::now() <= stop_at));

    keep_going = false;
    co_await when_all(f.begin(), f.end());
    BOOST_REQUIRE(ok);
}

static future<> do_test_fairness(layout& l) {
    std::default_random_engine random_engine(testing::local_random_engine());
    std::uniform_int_distribution<unsigned> ng_dist(2, 5);
    std::uniform_int_distribution<unsigned> shares_dist(1, 5);
    static constexpr std::array<std::chrono::microseconds, 4> task_times = {
        std::chrono::microseconds(10),
        std::chrono::microseconds(100),
        std::chrono::microseconds(400),
        std::chrono::microseconds(1000),
    };
    std::uniform_int_distribution<unsigned> task_time_dist(0, task_times.size() - 1);
    std::uniform_int_distribution<unsigned> concurrency_dist(1, 4);
    std::bernoulli_distribution in_thread_dist(0.2);

    for (int test = 0; test < 32; test++) {
        fmt::print("=== TEST-{} ===\n", test);
        unsigned ngroups = ng_dist(random_engine);

        std::vector<unsigned> indices;
        indices.reserve(l.groups.size());
        for (unsigned i = 0; i < l.groups.size(); i++) {
            indices.push_back(i);
        }
        std::shuffle(indices.begin(), indices.end(), random_engine);
        indices.resize(ngroups);

        fmt::print("Running in {} groups: {}\n", ngroups, indices);

        std::vector<unsigned> run_shares;
        run_shares.reserve(ngroups);
        unsigned sg1_shares = 0, sg1_total_shares = 0;
        unsigned sg2_shares = 0, sg2_total_shares = 0;

        std::vector<seastar::scheduling_group> run_groups;
        run_groups.reserve(ngroups);
        std::vector<worker> run_workers;
        run_workers.reserve(ngroups);

        unsigned root_total_shares = 0;
        for (unsigned i = 0; i < ngroups; i++) {
            unsigned idx = indices[i];
            auto sg = l.groups[idx];
            auto shares = shares_dist(random_engine);
            sg.set_shares(shares * 100);
            run_groups.push_back(sg);
            run_shares.push_back(shares);
            run_workers.push_back(worker {
                .task_time = task_times[task_time_dist(random_engine)],
                .concurrency = concurrency_dist(random_engine),
                .in_thread = in_thread_dist(random_engine),
            });

            if (idx < 3) {
                root_total_shares += shares;
            } else if (idx < 6) {
                if (sg1_shares == 0) {
                    auto ssg = l.sgroups[0];
                    auto shares = shares_dist(random_engine);
                    ssg.set_shares(shares * 100);
                    sg1_shares = shares;
                    root_total_shares += shares;
                }
                sg1_total_shares += shares;
            } else {
                if (sg2_shares == 0) {
                    auto ssg = l.sgroups[1];
                    auto shares = shares_dist(random_engine);
                    ssg.set_shares(shares * 100);
                    sg2_shares = shares;
                    root_total_shares += shares;
                }
                sg2_total_shares += shares;
            }
        }

        fmt::print("Shares: {}\n", run_shares);
        for (unsigned i = 0; i < ngroups; i++) {
            fmt::print("  worker {}: task time {}, {} tasks in {}\n", i, run_workers[i].task_time, run_workers[i].concurrency,
                    run_workers[i].in_thread ? "threads" : "continuations");
        }
        if (sg1_shares != 0) {
            fmt::print("  supergroup 1 shares = {}\n", sg1_shares);
        }
        if (sg2_shares != 0) {
            fmt::print("  supergroup 2 shares = {}\n", sg2_shares);
        }

        std::vector<float> expectations;
        expectations.resize(ngroups);
        for (unsigned i = 0; i < ngroups; i++) {
            unsigned idx = indices[i];
            if (idx < 3) {
                expectations[i] = float(run_shares[i]) / root_total_shares;
            } else if (idx < 6) {
                float sg_expectation = float(sg1_shares) / root_total_shares;
                expectations[i] = float(run_shares[i]) / sg1_total_shares * sg_expectation;
            } else {
                float sg_expectation = float(sg2_shares) / root_total_shares;
                expectations[i] = float(run_shares[i]) / sg2_total_shares * sg_expectation;
            }
        }

        co_await run_busyloops(run_groups, run_workers, expectations);
    }
}

// Expected fraction of the CPU time for each group. A group whose worker goes idle is
// only active for a part of the time, independently of the others, so the result is the
// sum over all sets of simultaneously active groups of the probability of the set times
// the group's share in it.
static std::vector<float> expected_cpu_time(const std::vector<unsigned>& indices, const std::vector<unsigned>& shares,
        const std::array<unsigned, 2>& sg_shares, const std::vector<worker>& workers) {
    unsigned n = indices.size();
    auto sg_of = [&] (unsigned i) { return indices[i] < 3 ? -1 : indices[i] < 6 ? 0 : 1; };
    auto duty = [&] (unsigned i) { return float(workers[i].busy.count()) / (workers[i].busy + workers[i].idle).count(); };
    std::vector<float> ret(n, 0.0);
    for (unsigned active = 1; active < (1u << n); active++) {
        float probability = 1.0;
        unsigned root_total = 0;
        std::array<unsigned, 2> sg_total = { 0, 0 };
        for (unsigned i = 0; i < n; i++) {
            if (!(active & (1u << i))) {
                probability *= 1.0 - duty(i);
                continue;
            }
            probability *= duty(i);
            if (auto sg = sg_of(i); sg < 0) {
                root_total += shares[i];
            } else {
                if (sg_total[sg] == 0) {
                    root_total += sg_shares[sg];
                }
                sg_total[sg] += shares[i];
            }
        }
        for (unsigned i = 0; i < n; i++) {
            if (!(active & (1u << i))) {
                continue;
            }
            if (auto sg = sg_of(i); sg < 0) {
                ret[i] += probability * shares[i] / root_total;
            } else {
                ret[i] += probability * sg_shares[sg] / root_total * shares[i] / sg_total[sg];
            }
        }
    }
    return ret;
}

static future<> do_test_fairness_interactive(layout& l) {
    using namespace std::chrono_literals;
    struct scenario {
        std::vector<unsigned> indices; // 0-2 are root groups, 3-5 and 6-8 are in the two supergroups
        std::vector<unsigned> shares;
        std::array<unsigned, 2> sg_shares;
        std::vector<std::chrono::milliseconds> busy;
        std::vector<std::chrono::milliseconds> idle;
    };
    const std::vector<scenario> scenarios = {
        // an always-busy group and a half-busy one with twice the shares, both at the root
        { {0, 1},    {1, 2},    {1, 1}, {10ms, 10ms},       {0ms, 10ms} },
        // an always-busy group and two part-time ones (half and quarter busy), all at the root
        { {0, 1, 2}, {1, 2, 1}, {1, 1}, {10ms, 10ms, 7ms},  {0ms, 10ms, 21ms} },
        // an always-busy root group against a supergroup with a half-busy and an always-busy group in it
        { {0, 3, 4}, {1, 1, 2}, {2, 1}, {10ms, 10ms, 10ms}, {0ms, 10ms, 0ms} },
        // two half-busy groups in one supergroup against an always-busy group in the other
        { {3, 4, 6}, {1, 1, 1}, {1, 1}, {10ms, 14ms, 10ms}, {10ms, 14ms, 0ms} },
    };

    for (unsigned test = 0; test < scenarios.size(); test++) {
        auto& sc = scenarios[test];
        fmt::print("=== TEST-{} ===\n", test);
        std::vector<seastar::scheduling_group> groups;
        std::vector<worker> workers;
        for (unsigned i = 0; i < sc.indices.size(); i++) {
            auto sg = l.groups[sc.indices[i]];
            sg.set_shares(sc.shares[i] * 100);
            groups.push_back(sg);
            workers.push_back(worker {
                .task_time = std::chrono::microseconds(100),
                .concurrency = 1,
                .in_thread = false,
                .busy = sc.busy[i],
                .idle = sc.idle[i],
            });
            fmt::print("  group {}: shares {}, busy for {}, idle for {}\n", sc.indices[i], sc.shares[i], sc.busy[i], sc.idle[i]);
        }
        l.sgroups[0].set_shares(sc.sg_shares[0] * 100);
        l.sgroups[1].set_shares(sc.sg_shares[1] * 100);

        co_await run_busyloops(groups, workers, expected_cpu_time(sc.indices, sc.shares, sc.sg_shares, workers), 0.25);
    }
}
#else
static future<> do_test_fairness_interactive(layout& l) {
    fmt::print("Skipping CPU fairness test in debug mode\n");
    return make_ready_future<>();
}
static future<> do_test_fairness(layout& l) {
    fmt::print("Skipping CPU fairness test in debug mode\n");
    return make_ready_future<>();
}
#endif

SEASTAR_TEST_CASE(test_fairness) {
    auto l = co_await layout::create();
    co_await do_test_fairness(l);
    co_await l.destroy();
}

SEASTAR_TEST_CASE(test_fairness_interactive) {
    auto l = co_await layout::create();
    co_await do_test_fairness_interactive(l);
    co_await l.destroy();
}

SEASTAR_TEST_CASE(test_wakeups) {
    auto l = co_await layout::create();

    std::default_random_engine random_engine(testing::local_random_engine());
    std::uniform_int_distribution<unsigned> ng_dist(0, l.groups.size() - 1);
    std::uniform_int_distribution<unsigned> w_dist(2, 8);

    for (unsigned test = 0; test < 32; test++) {
        struct semaphore_and_number {
            semaphore sem;
            unsigned nr;
            semaphore_and_number(unsigned n) : sem(0), nr(n) {}
        };

        std::vector<semaphore_and_number> waiters;
        waiters.reserve(w_dist(random_engine));

        unsigned total_waiters = 0;
        semaphore ready(0);
        semaphore done(0);

        for (unsigned i = 0; i < waiters.capacity(); i++) {
            unsigned nw = w_dist(random_engine);
            fmt::print("Run with {} waiters\n", nw);
            total_waiters += nw;
            auto& ws = waiters.emplace_back(nw);

            for (unsigned w = 0; w < nw; w++) {
                auto g = ng_dist(random_engine);
                (void)with_scheduling_group(l.groups[g], [&s = ws.sem, &ready, &done, i, w, g] () mutable {
                    ready.signal();
                    return s.wait().then([&done, i, w, g] {
                        fmt::print("{}:{} wakeup in {}\n", i, w, g);
                        done.signal();
                    });
                });
            }
        }

        co_await ready.wait(total_waiters);

        for (unsigned i = 0; i < waiters.size(); i++) {
            auto g = ng_dist(random_engine);
            (void)with_scheduling_group(l.groups[g], [&s = waiters[i], &done] () mutable {
                s.sem.signal(s.nr);
                done.signal();
            });
        }

        co_await done.wait(total_waiters + waiters.size());
    }

    co_await l.destroy();
}
