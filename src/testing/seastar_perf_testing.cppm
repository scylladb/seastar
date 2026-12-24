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

// The seastar.perf_testing module: the declarations of the Seastar
// performance testing library (libseastar_perf_testing), for consumers that
// build with C++20 modules.
//
// Modules do not export macros, so a perf test translation unit also
// includes the macros (PERF_TEST and friends) itself:
//
//   #include <seastar/testing/perf_tests_macros.hh>
//   import seastar;
//   import seastar.perf_testing;
//
// The test imports seastar as well, since the macros expand to
// seastar::future. This module doesn't import seastar itself, for the
// reason given in seastar_testing.cppm.
//
// Unlike unit tests, perf tests don't use Boost.Test, so nothing else
// needs to be included.
//
// Like the seastar module, this one places the headers in the global module
// fragment and exports their public names with using-declarations.

module;

#include <seastar/testing/linux_perf_event.hh>
#include <seastar/testing/perf_tests.hh>

export module seastar.perf_testing;

// perf_tests.hh brings these into the global namespace, and perf tests
// rely on it; do the same for perf tests that import the module.
export using ::sstring;
export using ::future;
export using ::noncopyable_function;
export using ::is_future;

export using ::linux_perf_event;

export namespace perf_tests {

using perf_tests::do_not_optimize;
using perf_tests::get_parameter;
using perf_tests::pre_run_hook;
using perf_tests::start_measuring_time;
using perf_tests::stop_measuring_time;

}

// Not for direct use: the PERF_TEST macros and PERF_PRE_RUN_HOOK expand to
// these, in the test's translation unit.
export namespace perf_tests::internal {

using perf_tests::internal::register_pre_run_hook;
using perf_tests::internal::test_registrar;

}
