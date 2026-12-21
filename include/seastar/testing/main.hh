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

// Defines a main() that runs the test cases of a Boost.Test test program
// (SEASTAR_TEST_CASE and the like) in a Seastar reactor.
//
// Include this header in one translation unit of a test program. A program
// that has its own main() doesn't include it.
//
// For compatibility, <seastar/testing/seastar_test.hh> (and the headers
// that include it) include this header when SEASTAR_TESTING_MAIN is
// defined. The macros headers never do, so whether a test that uses them
// gets this main() doesn't depend on the order of its includes.

#include <seastar/testing/entry_point.hh>

int main(int argc, char** argv) {
    return seastar::testing::entry_point(argc, argv);
}
