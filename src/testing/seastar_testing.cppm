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

// The seastar.testing module: the declarations of the Seastar unit testing
// library (libseastar_testing), for consumers that build with C++20 modules.
//
// Modules do not export macros. A test translation unit therefore also
// includes the macros itself, along with Boost.Test, whose assertion macros
// (BOOST_REQUIRE etc.) the test bodies use:
//
//   #include <boost/test/unit_test.hpp>
//   #include <seastar/testing/macros.hh>
//   #include <seastar/testing/main.hh> // in one translation unit
//   import seastar;
//   import seastar.testing;
//
// The test imports seastar as well, since the macros expand to
// seastar::future, seastar::async and seastar::defer. This module doesn't
// import seastar itself (it gets the declarations it needs from the
// headers in its global module fragment): then its BMI doesn't depend on a
// particular BMI of seastar, so a consumer can pair it with whichever BMI of
// seastar it uses. A translation unit that sees two different BMIs of one
// module is ill-formed, and crashes Clang. CMake, for one, builds a separate
// BMI of seastar for each target that imports it.
//
// Like the seastar module, this one places the headers in the global module
// fragment and exports their public names with using-declarations.

module;

#include <boost/test/unit_test.hpp>

#include <seastar/testing/entry_point.hh>
#include <seastar/testing/on_internal_error.hh>
#include <seastar/testing/random.hh>
#include <seastar/testing/seastar_test.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/test_fixture.hh>
#include <seastar/testing/thread_test_case.hh>

export module seastar.testing;

export namespace seastar::testing {

using seastar::testing::async_class_based_fixture;
using seastar::testing::async_fixture;
using seastar::testing::async_func_fixture;
using seastar::testing::async_function_based_fixture;
using seastar::testing::entry_point;
using seastar::testing::fixture_function;
using seastar::testing::local_random_engine;
using seastar::testing::scoped_no_abort_on_internal_error;
using seastar::testing::seastar_test;

}

export namespace seastar::testing::exception_predicate {

using seastar::testing::exception_predicate::message_contains;
using seastar::testing::exception_predicate::message_equals;

}

// Not for direct use: SEASTAR_FIXTURE_TEST_CASE and
// SEASTAR_FIXTURE_THREAD_TEST_CASE expand to these, in the test's
// translation unit.
export namespace seastar::testing::detail {

using seastar::testing::detail::conditional_invoke_setup;
using seastar::testing::detail::conditional_invoke_teardown;
using seastar::testing::detail::do_fixture_test;
using seastar::testing::detail::warn_teardown_exception;

}
