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
 * Copyright (C) 2014 Cloudius Systems, Ltd.
 */

#include <seastar/core/smp.hh>
#include <seastar/testing/test_case.hh>

using namespace seastar;

SEASTAR_TEST_CASE(test_smp_call) {
    return smp::submit_to(1, [] {
        return make_ready_future<int>(3);
    }).then([] (int ret) {
        BOOST_REQUIRE_EQUAL(ret, 3);
    });
}

struct nasty_exception {};

SEASTAR_TEST_CASE(test_smp_exception) {
    return smp::submit_to(1, [] {
        return make_exception_future<int>(nasty_exception());
    }).then_wrapped([] (future<int> result) {
        BOOST_REQUIRE_THROW(result.get(), nasty_exception);
    });
}
