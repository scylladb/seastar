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
 * Copyright (C) 2016 ScyllaDB.
 */
#include <map>
#include <ranges>
#include <vector>

#include <seastar/core/do_with.hh>
#include <seastar/core/memory.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/core/sstring.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/json/formatter.hh>
#include <seastar/json/json_elements.hh>
#include <seastar/util/alloc_failure_injector.hh>
#include <seastar/testing/thread_test_case.hh>
#include "memory-data-sink.hh"

using namespace seastar;
using namespace json;

static_assert(internal::is_string_like<std::string_view>);
static_assert(internal::is_string_like<std::string>);
static_assert(internal::is_string_like<sstring>);

SEASTAR_TEST_CASE(test_simple_values) {
    BOOST_CHECK_EQUAL("3", formatter::to_json(3));
    BOOST_CHECK_EQUAL("3", formatter::to_json(3.0));
    BOOST_CHECK_EQUAL("3.5", formatter::to_json(3.5));
    BOOST_CHECK_EQUAL("true", formatter::to_json(true));
    BOOST_CHECK_EQUAL("false", formatter::to_json(false));

    BOOST_CHECK_EQUAL("\"apa\"", formatter::to_json("apa")); // to_json(const char*)
    BOOST_CHECK_EQUAL("\"apa\"", formatter::to_json(sstring("apa"))); // to_json(const sstring&)
    BOOST_CHECK_EQUAL("\"apa\"", formatter::to_json("apa", 3)); // to_json(const char*, size_t)

    using namespace std::string_literals;
    sstring str = "\0 COWA\bU\nGA [{\r}]\x1a"s,
            expected = "\"\\u0000 COWA\\bU\\nGA [{\\r}]\\u001A\""s;
    BOOST_CHECK_EQUAL(expected, formatter::to_json(str)); // to_json(const sstring&)
    BOOST_CHECK_EQUAL(expected, formatter::to_json(str.c_str(), str.size())); // to_json(const char*, size_t)

    return make_ready_future();
}

SEASTAR_TEST_CASE(test_collections) {
    BOOST_CHECK_EQUAL("{1:2,3:4}", formatter::to_json(std::map<int,int>({{1,2},{3,4}})));
    BOOST_CHECK_EQUAL("[1,2,3,4]", formatter::to_json(std::vector<int>({1,2,3,4})));
    BOOST_CHECK_EQUAL("[{1:2},{3:4}]", formatter::to_json(std::vector<std::pair<int,int>>({{1,2},{3,4}})));
    BOOST_CHECK_EQUAL("[{1:2},{3:4}]", formatter::to_json(std::vector<std::map<int,int>>({{{1,2}},{{3,4}}})));
    BOOST_CHECK_EQUAL("[[1,2],[3,4]]", formatter::to_json(std::vector<std::vector<int>>({{1,2},{3,4}})));

    return make_ready_future();
}

SEASTAR_TEST_CASE(test_ranges) {
    BOOST_CHECK_EQUAL("[1,2,3,4]", formatter::to_json(std::views::iota(1, 5)));
#ifdef __cpp_lib_ranges_enumerate
    BOOST_CHECK_EQUAL("[{0:5},{1:6},{2:7},{3:8}]", formatter::to_json(std::views::iota(5, 9) | std::views::enumerate));
#endif
    return make_ready_future();
}

SEASTAR_TEST_CASE(test_strings) {
    sstring s = "hello, world";
    const char* expected = "\"hello, world\"";
    BOOST_CHECK_EQUAL(expected, formatter::to_json(s));
    BOOST_CHECK_EQUAL(expected, formatter::to_json(std::string(s)));
    BOOST_CHECK_EQUAL(expected, formatter::to_json(std::string_view(s)));
    BOOST_CHECK_EQUAL(expected, formatter::to_json(s.c_str()));

    // Test that a type with a user-defined conversion to sstring
    // (but not to std::string_view) works with to_json via a single
    // implicit conversion. See scylladb/seastar#3184.
    struct sstring_convertible {
        sstring value;
        operator sstring() const { return value; }
    };
    sstring_convertible sc{s};
    BOOST_CHECK_EQUAL(expected, formatter::to_json(sc));

    return make_ready_future();
}

struct object_json : public json_base {
    json_element<sstring> subject;
    json_list<long> values;

    void register_params() {
      add(&subject, "subject");
      add(&values, "values");
    }

    object_json() { register_params(); }

    object_json(const object_json &e) {
      register_params();
      subject = e.subject;
      values = e.values;
    }
};

SEASTAR_TEST_CASE(test_jsonable) {
    object_json obj;
    obj.subject = "foo";
    obj.values.push(1);
    obj.values.push(2);
    obj.values.push(3);

    BOOST_CHECK_EQUAL("{\"subject\": \"foo\", \"values\": [1,2,3]}", formatter::to_json(obj));
    return make_ready_future();
}

template<typename F>
void formatter_check_expected(sstring expected, F f, bool close = true) {
    std::stringstream ss;
    auto out = output_stream<char>(testing::memory_data_sink(ss), 8);

    f(out);
    if (close) {
        out.close().get();
    }

    BOOST_CHECK_EQUAL(expected, ss.str());
}

SEASTAR_THREAD_TEST_CASE(test_stream_range_as_array_simple) {
    sstring expected = R"(["1", "2", "3"])";
    formatter_check_expected(expected, [] (auto& out) {
        auto mapper = stream_range_as_array(std::vector<int>{1,2,3}, [] (auto i) {
            return std::to_string(i);
        });

        mapper(std::move(out)).get();
    }, false);
}

SEASTAR_THREAD_TEST_CASE(test_stream_empty_object) {
    object_json obj;
    BOOST_CHECK_EQUAL("{}", formatter::to_json(obj));
    formatter_check_expected("{}", [] (auto& out) {
        auto writer = stream_object(object_json{});
        writer(std::move(out)).get();
    }, false);
}

SEASTAR_THREAD_TEST_CASE(test_stream_range_as_array) {
    sstring expected = R"([{"subject":"1","values":[1]}, {"subject":"2","values":[2]}, {"subject":"3","values":[3]}])";
    formatter_check_expected(expected, [] (auto& out) {
        auto mapper = stream_range_as_array(std::vector<int>{1,2,3}, [] (auto i) {
            object_json obj;
            obj.subject = std::to_string(i);
            obj.values.push(i);
            return obj;
        });

        mapper(std::move(out)).get();
    }, false);
}

SEASTAR_THREAD_TEST_CASE(formatter_write) {

    formatter_check_expected("3", [] (auto &out) {
        json::formatter::write(out, 3).get();
    });
    formatter_check_expected("false", [] (auto &out) {
        json::formatter::write(out, false).get();
    });
    formatter_check_expected("\"foo\"", [] (auto &out) {
        json::formatter::write(out, "foo").get();
    });

    formatter_check_expected("{1:2,3:4}", [] (auto& out) {
        json::formatter::write(out, std::map<int, int>({{1, 2}, {3, 4}})).get();
    });
    formatter_check_expected("{3:4,1:2}", [] (auto& out) {
        json::formatter::write(out, std::unordered_map<int, int>({{1, 2}, {3, 4}})).get();
    });
    formatter_check_expected("[1,2,3,4]", [] (auto &out) {
        json::formatter::write(out, std::vector<int>({1, 2, 3, 4})).get();
    });

    formatter_check_expected("[{1:2},{3:4}]", [] (auto &out) {
        json::formatter::write(out, std::vector<std::pair<int, int>>({{1, 2}, {3, 4}})).get();
    });
    formatter_check_expected("[{1:2},{3:4}]", [] (auto &out) {
        json::formatter::write(out, std::vector<std::map<int, int>>({{{1, 2}}, {{3, 4}}})).get();
    });
    formatter_check_expected("[[1,2],[3,4]]", [] (auto &out) {
        json::formatter::write(out, std::vector<std::vector<int>>({{1, 2}, {3, 4}})).get();
    });
    formatter_check_expected("[1,2,3,4]", [] (auto& out) {
        json::formatter::write(out, std::views::iota(1, 5)).get();
    });
#ifdef __cpp_lib_ranges_enumerate
    formatter_check_expected("[{0:5},{1:6},{2:7},{3:8}]", [] (auto& out) {
        json::formatter::write(out, std::views::iota(5, 9) | std::views::enumerate).get();
    });
#endif
}

SEASTAR_THREAD_TEST_CASE(formatter_write_strings) {
    sstring s = "hello, world";
    const char* expected = "\"hello, world\"";
    formatter_check_expected(expected, [&s] (auto& out) {
        json::formatter::write(out, s).get();
    });
    formatter_check_expected(expected, [&s] (auto& out) {
        json::formatter::write(out, std::string(s)).get();
    });
    formatter_check_expected(expected, [&s] (auto& out) {
        json::formatter::write(out, std::string_view(s)).get();
    });
    formatter_check_expected(expected, [&s] (auto& out) {
        json::formatter::write(out, s.c_str()).get();
    });

    // Test that formatter::write works with a type that has a user-defined
    // conversion to sstring but not to std::string_view.
    // See scylladb/seastar#3184.
    struct sstring_convertible {
        sstring value;
        operator sstring() const { return value; }
    };
    sstring_convertible sc{s};
    formatter_check_expected(expected, [&sc] (auto& out) {
        json::formatter::write(out, sc).get();
    });
}

#ifdef SEASTAR_ENABLE_ALLOC_FAILURE_INJECTION
// A string that needs escaping is either formatted in full or the
// allocation failure is reported, it is never cut short.
SEASTAR_THREAD_TEST_CASE(test_escape_allocation_failure) {
    const std::string str(10000, '"');
    const sstring expected = formatter::to_json(std::string_view(str));
    bool truncated = false;
    memory::with_allocation_failures([&] {
        truncated |= formatter::to_json(std::string_view(str)) != expected;
    });
    BOOST_CHECK(!truncated);
}
#endif

// A string larger than 128 KB that needs all kinds of escapes. The pattern
// has 9 bytes and the chunk size below is not a multiple of 3, so the
// chunks end at every offset of the pattern.
static std::string make_large_string() {
    using namespace std::string_literals;
    const auto pattern = "a\"b\\c\x01" "d\ne"s;
    std::string ret;
    while (ret.size() <= 2 * 128 * 1024) {
        ret += pattern;
    }
    return ret;
}

static constexpr size_t test_chunk_size = 25000;

static std::vector<temporary_buffer<char>> split_to_chunks(std::string_view str) {
    std::vector<temporary_buffer<char>> chunks;
    for (; !str.empty(); str.remove_prefix(std::min(str.size(), test_chunk_size))) {
        chunks.push_back(temporary_buffer<char>::copy_of(str.substr(0, test_chunk_size)));
    }
    return chunks;
}

template <typename Value>
struct value_json : public json_base {
    json_element<Value> value;

    value_json() {
        add(&value, "value");
    }

    value_json(const value_json& e) : value_json() {
        value = e.value;
    }
};

SEASTAR_THREAD_TEST_CASE(test_chunked_string) {
    const auto whole = make_large_string();
    const sstring expected = formatter::to_json(std::string_view(whole));

    // All the chunks at once
    const chunked_string str(split_to_chunks(whole));
    BOOST_CHECK_EQUAL(expected, formatter::to_json(str));
    formatter_check_expected(expected, [&str] (auto& out) {
        formatter::write(out, str).get();
    });

    // One chunk at a time, with empty chunks
    chunked_string appended;
    appended.append(temporary_buffer<char>());
    for (auto& chunk : split_to_chunks(whole)) {
        appended.append(std::move(chunk));
        appended.append(temporary_buffer<char>());
    }
    BOOST_CHECK_EQUAL(expected, formatter::to_json(appended));
    formatter_check_expected(expected, [&appended] (auto& out) {
        formatter::write(out, std::move(appended)).get();
    });

    // A single chunk that is larger than what is escaped at once
    chunked_string single;
    single.append(temporary_buffer<char>::copy_of(whole));
    formatter_check_expected(expected, [&single] (auto& out) {
        formatter::write(out, single).get();
    });

    BOOST_CHECK_EQUAL("\"\"", formatter::to_json(chunked_string()));
    formatter_check_expected("\"\"", [] (auto& out) {
        formatter::write(out, chunked_string()).get();
    });

    // As an element of a list and of an object
    std::vector<chunked_string> list;
    list.emplace_back(split_to_chunks("a\"b"));
    list.emplace_back(split_to_chunks("c"));
    BOOST_CHECK_EQUAL(R"(["a\"b","c"])", formatter::to_json(list));
    formatter_check_expected(R"(["a\"b","c"])", [&list] (auto& out) {
        formatter::write(out, std::move(list)).get();
    });

    // As an element of a range of temporaries and as a map value
    formatter_check_expected(R"(["a\"b","c"])", [] (auto& out) {
        formatter::write(out, std::views::iota(0, 2) | std::views::transform([] (int i) {
            return chunked_string(split_to_chunks(i == 0 ? "a\"b" : "c"));
        })).get();
    });
    formatter_check_expected(R"({"k":"a\"b"})", [] (auto& out) {
        std::map<sstring, chunked_string> map;
        map.emplace("k", chunked_string(split_to_chunks("a\"b")));
        formatter::write(out, std::move(map)).get();
    });

    value_json<chunked_string> obj;
    obj.value = str;
    formatter_check_expected(seastar::format("{{\"value\":{}}}", expected), [&obj] (auto& out) {
        stream_object(obj)(std::move(out)).get();
    }, false);
}

SEASTAR_THREAD_TEST_CASE(test_chunked_string_copy) {
    chunked_string copy;
    chunked_string assigned;
    assigned.append(temporary_buffer<char>::copy_of("replaced"));
    {
        chunked_string orig(split_to_chunks("abc"));
        copy = chunked_string(orig);
        assigned = orig;
        orig.append(temporary_buffer<char>::copy_of("def"));
        BOOST_CHECK_EQUAL("\"abcdef\"", formatter::to_json(orig));
    }
    // The copies own their chunks, they do not refer to the original
    BOOST_CHECK_EQUAL("\"abc\"", formatter::to_json(copy));
    BOOST_CHECK_EQUAL("\"abc\"", formatter::to_json(assigned));
}

// Streams an object with one large string value and returns the number
// of large allocations it took. The value is assigned to the object,
// and the object is copied, as an http handler would do.
template <typename Value>
static uint64_t count_large_allocations_in_stream(const Value& value, const sstring& expected) {
    static constexpr size_t large_allocation_threshold = 128 * 1024;
    std::vector<temporary_buffer<char>> bufs;
    const auto before = memory::stats().large_allocations();
    {
        const memory::scoped_large_allocation_warning_threshold threshold(large_allocation_threshold);
        value_json<Value> obj;
        obj.value = value;
        // The stream buffer is small, so that it is not a large allocation by itself
        auto out = output_stream<char>(data_sink(std::make_unique<util::memory_data_sink>(bufs)), 4096);
        stream_object(obj)(std::move(out)).get();
    }
    const auto after = memory::stats().large_allocations();

    sstring response;
    for (const auto& buf : bufs) {
        response.append(buf.get(), buf.size());
    }
    BOOST_CHECK_EQUAL(response, seastar::format("{{\"value\":{}}}", expected));
    return after - before;
}

SEASTAR_THREAD_TEST_CASE(test_chunked_string_no_large_allocation) {
    const auto whole = make_large_string();
    const sstring expected = formatter::to_json(std::string_view(whole));
    const chunked_string str(split_to_chunks(whole));

    [[maybe_unused]] const auto with_chunked_string = count_large_allocations_in_stream(str, expected);
    [[maybe_unused]] const auto with_string = count_large_allocations_in_stream(sstring(whole), expected);

#ifndef SEASTAR_DEFAULT_ALLOCATOR // large allocations are counted only by the seastar allocator
    BOOST_CHECK_EQUAL(with_chunked_string, 0u);
    // A plain string of the same size does need large allocations,
    // so the check above can detect them.
    BOOST_CHECK_GT(with_string, 0u);
#endif
}
