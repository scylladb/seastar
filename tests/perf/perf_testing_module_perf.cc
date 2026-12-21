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

// Exercises the seastar.perf_testing module the way a consumer that builds
// with modules uses it: only the macros are included, and everything else
// comes from the seastar and seastar.perf_testing modules. There is deliberately no `using namespace seastar;`,
// so that the macros are checked to qualify the names they use.

#include <seastar/testing/perf_tests_macros.hh>

import seastar;
import seastar.perf_testing;

namespace {

int hook_runs = 0;

void count_hook_runs(const sstring&, const sstring&) {
    ++hook_runs;
}

struct fixture {
    int value = 42;
};

}

PERF_PRE_RUN_HOOK(count_hook_runs);

PERF_TEST(perf_testing_module, sync) {
    perf_tests::do_not_optimize(hook_runs);
}

PERF_TEST(perf_testing_module, sync_n) {
    for (int i = 0; i < 10; ++i) {
        perf_tests::do_not_optimize(i);
    }
    return 10;
}

PERF_TEST(perf_testing_module, async) {
    return seastar::yield();
}

PERF_TEST_F(fixture, measured) {
    perf_tests::stop_measuring_time();
    perf_tests::do_not_optimize(value);
    perf_tests::start_measuring_time();
}

PERF_TEST_C(fixture, coroutine) {
    co_await seastar::yield();
    perf_tests::do_not_optimize(value);
}

PERF_TEST_CN(fixture, coroutine_n) {
    co_await seastar::yield();
    co_return 2;
}

PERF_TEST(perf_testing_module, linux_perf_event) {
    // The event may be unavailable (e.g. in a container), and then it reads
    // as zero; the point is that the class is usable from the module.
    auto event = linux_perf_event::always_zero();
    perf_tests::do_not_optimize(event.read());
}
