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

#pragma once

// All macros of the Seastar testing headers, without their declarations.
//
// It is meant for translation units that get the declarations from a C++
// module rather than from the headers. Test case bodies typically use
// Boost.Test assertions (BOOST_REQUIRE etc.), so include
// <boost/test/unit_test.hpp> as well; this header does not include it.
//
// This header never defines main(), whether or not SEASTAR_TESTING_MAIN is
// defined; include <seastar/testing/main.hh> for that.

// IWYU pragma: begin_exports
#include <seastar/testing/seastar_test_macros.hh>
#include <seastar/testing/test_case_macros.hh>
#include <seastar/testing/thread_test_case_macros.hh>
#include <seastar/testing/test_fixture_macros.hh>
#include <seastar/testing/perf_tests_macros.hh>
// IWYU pragma: end_exports


