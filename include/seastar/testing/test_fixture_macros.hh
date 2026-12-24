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

// Macros of <seastar/testing/test_fixture.hh>.

#include <seastar/testing/test_case_macros.hh>

// macro for using a base-class type fixture with async setup/teardown
// this just piggy-backs on normal seastar test case.
#define SEASTAR_FIXTURE_TEST_CASE(name, F, ...)                     \
    struct name ## _fxt : public F {                                \
        seastar::future<> run_test_case() const;                    \
    };                                                              \
    SEASTAR_TEST_CASE(name, ##__VA_ARGS__) {                        \
        namespace td =  seastar::testing::detail;                   \
        using type = name ## _fxt;                                  \
        auto t = std::make_unique<type>();                          \
        return td::do_fixture_test(                                 \
                std::mem_fn(&type::run_test_case), *t, #F           \
            ).finally([t = std::move(t)] {});                       \
    }                                                               \
    seastar::future<> name ## _fxt::run_test_case() const

#define SEASTAR_FIXTURE_THREAD_TEST_CASE(name, F, ...)              \
    struct name ## _fxt : public F {                                \
        void run_test_case() const;                                 \
    };                                                              \
    SEASTAR_TEST_CASE(name, ##__VA_ARGS__) {                        \
        return seastar::async([] {                                  \
            namespace td =  seastar::testing::detail;               \
            using type = name ## _fxt;                              \
            type t;                                                 \
            td::conditional_invoke_setup(t).get();                  \
            auto def = seastar::defer([&t]() noexcept {             \
                try {                                               \
                    td::conditional_invoke_teardown(t).get();       \
                } catch (...) {                                     \
                    td::warn_teardown_exception(#name               \
                        , std::current_exception()                  \
                    );                                              \
                }                                                   \
            });                                                     \
            t.run_test_case();                                      \
        });                                                         \
    }                                                               \
    void name ## _fxt::run_test_case() const
