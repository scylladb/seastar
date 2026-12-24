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

// Tests the seastar.testing module the way a consumer that builds with
// modules uses it: Boost.Test and the testing macros are included, and
// everything else comes from the seastar and seastar.testing modules.
// There is deliberately no `using namespace seastar;`, so that the macros
// are checked to qualify the names they use.

#include <boost/test/unit_test.hpp>
#include <seastar/testing/macros.hh>
#include <seastar/testing/main.hh>

import seastar;
import seastar.testing;

SEASTAR_TEST_CASE(test_module_test_case) {
    BOOST_REQUIRE(true);
    return seastar::make_ready_future<>();
}

SEASTAR_TEST_CASE(test_module_test_case_with_decorator,
                  *boost::unit_test::description("decorated")) {
    BOOST_REQUIRE_EQUAL(boost::unit_test::framework::current_test_case().p_description.get(), "decorated");
    return seastar::make_ready_future<>();
}

SEASTAR_THREAD_TEST_CASE(test_module_thread_test_case) {
    seastar::yield().get();
    BOOST_REQUIRE(seastar::thread::running_in_thread());
}

SEASTAR_TEST_CASE(test_module_exception_predicate) {
    namespace ep = seastar::testing::exception_predicate;
    BOOST_REQUIRE_EXCEPTION(throw std::runtime_error("boom"), std::runtime_error, ep::message_equals("boom"));
    BOOST_REQUIRE_EXCEPTION(throw std::runtime_error("kaboom"), std::runtime_error, ep::message_contains("boom"));
    return seastar::make_ready_future<>();
}

SEASTAR_THREAD_TEST_CASE(test_module_random) {
    auto& engine = seastar::testing::local_random_engine;
    BOOST_REQUIRE_NE(engine.min(), engine.max());
    engine();
}

SEASTAR_THREAD_TEST_CASE(test_module_no_abort_on_internal_error) {
    seastar::testing::scoped_no_abort_on_internal_error no_abort;
    static seastar::logger log("testing_module_test");
    BOOST_REQUIRE_THROW(seastar::on_internal_error(log, "expected"), std::runtime_error);
}

struct async_fixture {
    bool inited = false;
    bool destroyed = false;

    ~async_fixture() {
        BOOST_REQUIRE(destroyed);
    }
    seastar::future<> setup() {
        inited = true;
        return seastar::make_ready_future<>();
    }
    seastar::future<> teardown() {
        destroyed = true;
        return seastar::make_ready_future<>();
    }
};

SEASTAR_FIXTURE_TEST_CASE(test_module_fixture_test_case, async_fixture) {
    BOOST_REQUIRE(inited);
    return seastar::make_ready_future<>();
}

SEASTAR_FIXTURE_THREAD_TEST_CASE(test_module_fixture_thread_test_case, async_fixture) {
    BOOST_REQUIRE(inited);
    seastar::yield().get();
}

static bool decorator_fixture_set_up = false;

SEASTAR_TEST_CASE(test_module_async_func_fixture,
                  *seastar::testing::async_func_fixture(
                      [] { decorator_fixture_set_up = true; return seastar::make_ready_future<>(); },
                      [] { return seastar::make_ready_future<>(); })) {
    BOOST_REQUIRE(decorator_fixture_set_up);
    return seastar::make_ready_future<>();
}
