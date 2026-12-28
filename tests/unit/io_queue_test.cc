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
 * Copyright (C) 2021 ScyllaDB
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <ratio>
#include <sstream>
#include <seastar/core/app-template.hh>
#include <seastar/core/thread.hh>
#include <seastar/core/sleep.hh>
#include <seastar/testing/random.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/testing/test_runner.hh>
#include <seastar/core/reactor.hh>
#include <seastar/core/when_all.hh>
#include <seastar/core/file.hh>
#include <seastar/core/io_queue.hh>
#include <seastar/core/io_intent.hh>
#include <seastar/core/disk_params.hh>
#include <seastar/core/internal/io_request.hh>
#include <seastar/core/internal/io_sink.hh>
#include <seastar/core/loop.hh>
#include <seastar/util/assert.hh>
#include <seastar/util/internal/iovec_utils.hh>
#include <seastar/util/defer.hh>
#include <seastar/util/later.hh>
#include <seastar/util/integrated-length.hh>

using namespace seastar;

struct fake_file {
    std::unordered_map<uint64_t, int> data;

    static internal::io_request make_write_req(size_t idx, int* buf) {
        return internal::io_request::make_write(0, idx, buf, 1, false);
    }

    static internal::io_request make_writev_req(size_t idx, int* buf, size_t nr, size_t buf_len, std::vector<::iovec>& vecs) {
        vecs.reserve(nr);
        for (unsigned i = 0; i < nr; i++) {
            vecs.push_back({ &buf[i], buf_len });
        }
        return internal::io_request::make_writev(0, idx, vecs, false);
    }

    void execute_write_req(const internal::io_request& rq, io_completion* desc) {
        const auto& op = rq.as<internal::io_request::operation::write>();
        data[op.pos] = *(reinterpret_cast<int*>(op.addr));
        desc->complete_with(op.size);
    }

    void execute_writev_req(const internal::io_request& rq, io_completion* desc) {
        size_t len = 0;
        const auto& op = rq.as<internal::io_request::operation::writev>();
        for (unsigned i = 0; i < op.iov_len; i++) {
            data[op.pos + i] = *(reinterpret_cast<int*>(op.iovec[i].iov_base));
            len += op.iovec[i].iov_len;
        }
        desc->complete_with(len);
    }
};

struct io_queue_for_tests {
    io_group_ptr group;
    internal::io_sink sink;
    io_queue queue;
    timer<> kicker;

    io_queue_for_tests(const io_queue::config& cfg = io_queue::config{0})
        : io_queue_for_tests(std::make_shared<io_group>(cfg, 1))
    { }

    // Another queue on an existing group, the way another shard has it
    explicit io_queue_for_tests(io_group_ptr g)
        : group(std::move(g))
        , sink()
        , queue(group, sink)
        , kicker([this] { kick(); })
    {
        kicker.arm_periodic(std::chrono::microseconds(500));
    }

    void kick() {
        for (auto&& fg : group->_fgs) {
            fg.replenish_capacity(std::chrono::steady_clock::now());
        }
    }

    future<size_t> queue_request(scheduling_group sg, internal::io_direction_and_length dnl, internal::io_request req, io_intent* intent, iovec_keeper iovs) noexcept {
        return queue.queue_request(sg, dnl, std::move(req), intent, std::move(iovs));
    }

    size_t max_request_length(int dnl_idx) const noexcept {
        return group->max_request_length(dnl_idx);
    }

    constexpr size_t request_length_limit() const noexcept {
        return io_group::request_length_limit;
    }

    void find_or_create_class(scheduling_group sg) {
        queue.find_or_create_class(sg);
    }

    bool is_class_registered(scheduling_group sg) const noexcept {
        auto id = internal::scheduling_group_index(sg);
        return queue._priority_classes.size() > id && (queue._priority_classes[id] != nullptr);
    }
};

scheduling_group get_default_pc() {
    return current_scheduling_group();
}

SEASTAR_THREAD_TEST_CASE(test_basic_flow) {
    io_queue_for_tests tio;
    fake_file file;

    auto val = std::make_unique<int>(42);
    auto f = tio.queue_request(get_default_pc(), internal::io_direction_and_length(internal::io_direction_and_length::write_idx, 0), file.make_write_req(0, val.get()), nullptr, {})
    .then([&file] (size_t len) {
        BOOST_REQUIRE(file.data[0] == 42);
    });

    seastar::sleep(std::chrono::milliseconds(500)).get();
    tio.queue.poll_io_queue();
    tio.sink.drain([&file] (const internal::io_request& rq, io_completion* desc) -> bool {
        file.execute_write_req(rq, desc);
        return true;
    });

    f.get();
}

enum class part_flaw { none, partial, error };

static void do_test_large_request_flow(part_flaw flaw) {
    io_queue_for_tests tio;
    fake_file file;
    int values[3] = { 13, 42, 73 };

    auto limits = tio.queue.get_request_limits();

    std::vector<::iovec> vecs;
    auto f = tio.queue_request(get_default_pc(), internal::io_direction_and_length(internal::io_direction_and_length::write_idx, limits.max_write * 3),
                    file.make_writev_req(0, values, 3, limits.max_write, vecs), nullptr, std::move(vecs))
    .then([&file, &values, &limits, flaw] (size_t len) {
        size_t expected = limits.max_write;

        BOOST_REQUIRE_EQUAL(file.data[0 * limits.max_write], values[0]);

        if (flaw == part_flaw::none) {
            BOOST_REQUIRE_EQUAL(file.data[1 * limits.max_write], values[1]);
            BOOST_REQUIRE_EQUAL(file.data[2 * limits.max_write], values[2]);
            expected += 2 * limits.max_write;
        }

        if (flaw == part_flaw::partial) {
            BOOST_REQUIRE_EQUAL(file.data[1 * limits.max_write], values[1]);
            expected += limits.max_write / 2;
        }

        BOOST_REQUIRE_EQUAL(len, expected);
    });

    int req_idx = 0;
    while (req_idx < 3) {
        seastar::sleep(std::chrono::milliseconds(500)).get();
        tio.queue.poll_io_queue();
        tio.sink.drain([&file, &req_idx, flaw] (const internal::io_request& rq, io_completion* desc) -> bool {
            if (req_idx == 1) {
                if (flaw == part_flaw::partial) {
                    const auto& op = rq.as<internal::io_request::operation::writev>();
                    op.iovec[0].iov_len /= 2;
                }
                if (flaw == part_flaw::error) {
                    desc->complete_with(-EIO);
                    req_idx++;
                    return true;
                }
            }
            file.execute_writev_req(rq, desc);
            req_idx++;
            return true;
        });
    }

    f.get();
}

SEASTAR_THREAD_TEST_CASE(test_large_request_flow) {
    do_test_large_request_flow(part_flaw::none);
}

SEASTAR_THREAD_TEST_CASE(test_large_request_flow_partial) {
    do_test_large_request_flow(part_flaw::partial);
}

SEASTAR_THREAD_TEST_CASE(test_large_request_flow_error) {
    do_test_large_request_flow(part_flaw::error);
}

SEASTAR_THREAD_TEST_CASE(test_intent_safe_ref) {
    auto get_cancelled = [] (internal::intent_reference& iref) -> bool {
        try {
            iref.retrieve();
            return false;
        } catch(seastar::cancelled_error& err) {
            return true;
        }
    };

    io_intent intent, intent_x;

    internal::intent_reference ref_orig(&intent);
    BOOST_REQUIRE(ref_orig.retrieve() == &intent);

    // Test move armed
    internal::intent_reference ref_armed(std::move(ref_orig));
    BOOST_REQUIRE(ref_orig.retrieve() == nullptr);
    BOOST_REQUIRE(ref_armed.retrieve() == &intent);

    internal::intent_reference ref_armed_2(&intent_x);
    ref_armed_2 = std::move(ref_armed);
    BOOST_REQUIRE(ref_armed.retrieve() == nullptr);
    BOOST_REQUIRE(ref_armed_2.retrieve() == &intent);

    intent.cancel();
    BOOST_REQUIRE(get_cancelled(ref_armed_2));

    // Test move cancelled
    internal::intent_reference ref_cancelled(std::move(ref_armed_2));
    BOOST_REQUIRE(ref_armed_2.retrieve() == nullptr);
    BOOST_REQUIRE(get_cancelled(ref_cancelled));

    internal::intent_reference ref_cancelled_2(&intent_x);
    ref_cancelled_2 = std::move(ref_cancelled);
    BOOST_REQUIRE(ref_cancelled.retrieve() == nullptr);
    BOOST_REQUIRE(get_cancelled(ref_cancelled_2));

    // Test move empty
    internal::intent_reference ref_empty(std::move(ref_orig));
    BOOST_REQUIRE(ref_empty.retrieve() == nullptr);

    internal::intent_reference ref_empty_2(&intent_x);
    ref_empty_2 = std::move(ref_empty);
    BOOST_REQUIRE(ref_empty_2.retrieve() == nullptr);
}

static constexpr int nr_requests = 24;

SEASTAR_THREAD_TEST_CASE(test_io_cancellation) {
    fake_file file;

    auto sg0 = create_scheduling_group("a", 100).get();
    auto sg1 = create_scheduling_group("b", 100).get();
    auto stop = defer([&] () noexcept {
        destroy_scheduling_group(sg0).get();
        destroy_scheduling_group(sg1).get();
    });

    io_queue_for_tests tio;

    size_t idx = 0;
    int val = 100;

    io_intent live, dead;

    std::vector<future<>> finished;
    std::vector<future<>> cancelled;

    auto queue_legacy_request = [&] (io_queue_for_tests& q, scheduling_group sg) {
        auto buf = std::make_unique<int>(val);
        auto f = q.queue_request(sg, internal::io_direction_and_length(internal::io_direction_and_length::write_idx, 0), file.make_write_req(idx, buf.get()), nullptr, {})
            .then([&file, idx, val, buf = std::move(buf)] (size_t len) {
                BOOST_REQUIRE(file.data[idx] == val);
                return make_ready_future<>();
            });
        finished.push_back(std::move(f));
        idx++;
        val++;
    };

    auto queue_live_request = [&] (io_queue_for_tests& q, scheduling_group sg) {
        auto buf = std::make_unique<int>(val);
        auto f = q.queue_request(sg, internal::io_direction_and_length(internal::io_direction_and_length::write_idx, 0), file.make_write_req(idx, buf.get()), &live, {})
            .then([&file, idx, val, buf = std::move(buf)] (size_t len) {
                BOOST_REQUIRE(file.data[idx] == val);
                return make_ready_future<>();
            });
        finished.push_back(std::move(f));
        idx++;
        val++;
    };

    auto queue_dead_request = [&] (io_queue_for_tests& q, scheduling_group sg) {
        auto buf = std::make_unique<int>(val);
        auto f = q.queue_request(sg, internal::io_direction_and_length(internal::io_direction_and_length::write_idx, 0), file.make_write_req(idx, buf.get()), &dead, {})
            .then_wrapped([buf = std::move(buf)] (auto&& f) {
                try {
                    f.get();
                    BOOST_REQUIRE(false);
                } catch(...) {}
                return make_ready_future<>();
            })
            .then([&file, idx] () {
                BOOST_REQUIRE(file.data[idx] == 0);
            });
        cancelled.push_back(std::move(f));
        idx++;
        val++;
    };

    auto seed = std::random_device{}();
    std::default_random_engine reng(seed);
    std::uniform_int_distribution<> dice(0, 5);

    for (int i = 0; i < nr_requests; i++) {
        int pc = dice(reng) % 2;
        if (dice(reng) < 3) {
            fmt::print("queue live req to pc {}\n", pc);
            queue_live_request(tio, pc == 0 ? sg0 : sg1);
        } else if (dice(reng) < 5) {
            fmt::print("queue dead req to pc {}\n", pc);
            queue_dead_request(tio, pc == 0 ? sg0 : sg1);
        } else {
            fmt::print("queue legacy req to pc {}\n", pc);
            queue_legacy_request(tio, pc == 0 ? sg0 : sg1);
        }
    }

    dead.cancel();

    // cancelled requests must resolve right at once

    when_all_succeed(cancelled.begin(), cancelled.end()).get();

    seastar::sleep(std::chrono::milliseconds(500)).get();
    tio.queue.poll_io_queue();
    tio.sink.drain([&file] (const internal::io_request& rq, io_completion* desc) -> bool {
        file.execute_write_req(rq, desc);
        return true;
    });

    when_all_succeed(finished.begin(), finished.end()).get();
}

SEASTAR_TEST_CASE(test_request_buffer_split) {
    auto ensure = [] (const std::vector<internal::io_request::part>& parts, const internal::io_request& req, int idx, uint64_t pos, size_t size, uintptr_t mem) {
        BOOST_REQUIRE(parts[idx].req.opcode() == req.opcode());
        const auto& op = req.as<internal::io_request::operation::read>();
        const auto& sub_op = parts[idx].req.as<internal::io_request::operation::read>();
        BOOST_REQUIRE_EQUAL(sub_op.fd, op.fd);
        BOOST_REQUIRE_EQUAL(sub_op.pos, pos);
        BOOST_REQUIRE_EQUAL(sub_op.size, size);
        BOOST_REQUIRE_EQUAL(sub_op.addr, reinterpret_cast<void*>(mem));
        BOOST_REQUIRE_EQUAL(sub_op.nowait_works, op.nowait_works);
        BOOST_REQUIRE_EQUAL(parts[idx].iovecs.size(), 0);
        BOOST_REQUIRE_EQUAL(parts[idx].size, sub_op.size);
    };

    // No split
    {
        internal::io_request req = internal::io_request::make_read(5, 13, reinterpret_cast<void*>(0x420), 17, true);
        auto parts = req.split(21);
        BOOST_REQUIRE_EQUAL(parts.size(), 1);
        ensure(parts, req, 0, 13, 17, 0x420);
    }

    // Without tail
    {
        internal::io_request req = internal::io_request::make_read(7, 24, reinterpret_cast<void*>(0x4321), 24, true);
        auto parts = req.split(12);
        BOOST_REQUIRE_EQUAL(parts.size(), 2);
        ensure(parts, req, 0, 24,      12, 0x4321);
        ensure(parts, req, 1, 24 + 12, 12, 0x4321 + 12);
    }

    // With tail
    {
        internal::io_request req = internal::io_request::make_read(9, 42, reinterpret_cast<void*>(0x1234), 33, true);
        auto parts = req.split(13);
        BOOST_REQUIRE_EQUAL(parts.size(), 3);
        ensure(parts, req, 0, 42,      13, 0x1234);
        ensure(parts, req, 1, 42 + 13, 13, 0x1234 + 13);
        ensure(parts, req, 2, 42 + 26,  7, 0x1234 + 26);
    }

    return make_ready_future<>();
}

static void show_request(const internal::io_request& req, void* buf_off, std::string pfx = "") {
    if (!seastar_logger.is_enabled(log_level::trace)) {
        return;
    }

    const auto& op = req.as<internal::io_request::operation::readv>();
    seastar_logger.trace("{}{} iovecs on req:", pfx, op.iov_len);
    for (unsigned i = 0; i < op.iov_len; i++) {
        seastar_logger.trace("{}  base={} len={}", pfx, reinterpret_cast<uintptr_t>(op.iovec[i].iov_base) - reinterpret_cast<uintptr_t>(buf_off), op.iovec[i].iov_len);
    }
}

static void show_request_parts(const std::vector<internal::io_request::part>& parts, void* buf_off) {
    if (!seastar_logger.is_enabled(log_level::trace)) {
        return;
    }

    seastar_logger.trace("{} parts", parts.size());
    for (const auto& p : parts) {
        seastar_logger.trace("  size={} iovecs={}", p.size, p.iovecs.size());
        seastar_logger.trace("  {} iovecs on part:", p.iovecs.size());
        for (const auto& iov : p.iovecs) {
            seastar_logger.trace("    base={} len={}", reinterpret_cast<uintptr_t>(iov.iov_base) - reinterpret_cast<uintptr_t>(buf_off), iov.iov_len);
        }
        show_request(p.req, buf_off, "  ");
    }
}

SEASTAR_TEST_CASE(test_request_iovec_split) {
    char large_buffer[1025];

    auto clear_buffer = [&large_buffer] {
        memset(large_buffer, 0, sizeof(large_buffer));
    };

    auto bump_buffer = [] (const std::vector<::iovec>& vecs) {
        for (auto&& v : vecs) {
            for (unsigned i = 0; i < v.iov_len; i++) {
                (reinterpret_cast<char*>(v.iov_base))[i]++;
            }
        }
    };

    auto check_buffer = [&large_buffer] (size_t len, char value) {
        SEASTAR_ASSERT(len < sizeof(large_buffer));
        bool fill_match = true;
        bool train_match = true;
        for (unsigned i = 0; i < sizeof(large_buffer); i++) {
            if (i < len) {
                if (large_buffer[i] != value) {
                    fill_match = false;
                }
            } else {
                if (large_buffer[i] != '\0') {
                    train_match = false;
                }
            }
        }
        BOOST_REQUIRE_EQUAL(fill_match, true);
        BOOST_REQUIRE_EQUAL(train_match, true);
    };

    auto ensure = [] (const std::vector<internal::io_request::part>& parts, const internal::io_request& req, int idx, uint64_t pos) {
        BOOST_REQUIRE(parts[idx].req.opcode() == req.opcode());
        const auto& op = req.as<internal::io_request::operation::writev>();
        const auto& sub_op = parts[idx].req.as<internal::io_request::operation::writev>();
        BOOST_REQUIRE_EQUAL(sub_op.fd, op.fd);
        BOOST_REQUIRE_EQUAL(sub_op.pos, pos);
        BOOST_REQUIRE_EQUAL(sub_op.iov_len, parts[idx].iovecs.size());
        BOOST_REQUIRE_EQUAL(sub_op.nowait_works, op.nowait_works);
        BOOST_REQUIRE_EQUAL(parts[idx].size, internal::iovec_len(parts[idx].iovecs));

        for (unsigned iov = 0; iov < parts[idx].iovecs.size(); iov++) {
            BOOST_REQUIRE_EQUAL(sub_op.iovec[iov].iov_base, parts[idx].iovecs[iov].iov_base);
            BOOST_REQUIRE_EQUAL(sub_op.iovec[iov].iov_len, parts[idx].iovecs[iov].iov_len);
        }
    };

    std::default_random_engine& reng = testing::local_random_engine;
    auto dice = std::uniform_int_distribution<uint16_t>(1, 31);
    auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    uint64_t iter = 0;
    unsigned no_splits = 0;
    unsigned no_tails = 0;

    do {
        seastar_logger.debug("===== iter {} =====", iter++);
        std::vector<::iovec> vecs;
        unsigned nr_vecs = dice(reng) % 13 + 1;
        seastar_logger.debug("Generate {} iovecs", nr_vecs);
        size_t total = 0;
        for (unsigned i = 0; i < nr_vecs; i++) {
            ::iovec iov;
            iov.iov_base = reinterpret_cast<void*>(large_buffer + total);
            iov.iov_len = dice(reng);
            SEASTAR_ASSERT(iov.iov_len != 0);
            total += iov.iov_len;
            vecs.push_back(std::move(iov));
        }

        SEASTAR_ASSERT(total > 0);
        clear_buffer();
        bump_buffer(vecs);
        check_buffer(total, 1);

        size_t file_off = dice(reng);
        internal::io_request req = internal::io_request::make_readv(5, file_off, vecs, true);

        show_request(req, large_buffer);

        size_t max_len = dice(reng) * 3;
        unsigned nr_parts = (total + max_len - 1) / max_len;
        seastar_logger.debug("Split {} into {}-bytes ({} parts)", total, max_len, nr_parts);
        auto parts = req.split(max_len);
        show_request_parts(parts, large_buffer);
        BOOST_REQUIRE_EQUAL(parts.size(), nr_parts);

        size_t parts_total = 0;
        for (unsigned p = 0; p < nr_parts; p++) {
            ensure(parts, req, p, file_off + parts_total);
            if (p < nr_parts - 1) {
                BOOST_REQUIRE_EQUAL(parts[p].size, max_len);
            }
            parts_total += parts[p].size;
            bump_buffer(parts[p].iovecs);
        }
        BOOST_REQUIRE_EQUAL(parts_total, total);
        check_buffer(total, 2);

        if (parts.size() == 1) {
            no_splits++;
        }
        if (parts.back().size == max_len) {
            no_tails++;
        }
    } while (std::chrono::steady_clock::now() < stop || iter < 32 || no_splits < 16 || no_tails < 16);

    seastar_logger.info("{} iters ({} no-splits, {} no-tails)", iter, no_splits, no_tails);

    return make_ready_future<>();
}

SEASTAR_THREAD_TEST_CASE(test_tb_params) {
    internal::disk_config_params disk_config(1);
    internal::disk_params d;
    size_t iops_req_size = 512;
    size_t bw_req_size = 128 << 10; // 128k

    // Test multipl datapoints starting at 1GB/s for read/write bandwidth
    // and 15k req/s for read/write IOPS
    for (uint64_t i = 1; i < 65; ++i) {
        d.read_bytes_rate = i << 30;  // iGB/s
        d.write_bytes_rate = i << 30;
        d.read_req_rate = i * 15000;
        d.write_req_rate = i * 15000;

        auto io_config = disk_config.generate_config(d, 0, 1);
        io_config.mountpoint = std::to_string(i);

        io_queue_for_tests tio(io_config);

        auto cost_read_512 = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::read_idx, iops_req_size));
        auto cost_write_512 = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::write_idx, iops_req_size));

        auto cost_read_128k = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::read_idx, bw_req_size));
        auto cost_write_128k = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::write_idx, bw_req_size));
        seastar_logger.info("{} read req/s, {} write req/s, {} read bytes/s, {} write bytes/s",
                            d.read_req_rate, d.write_req_rate, d.read_bytes_rate, d.write_bytes_rate);

        seastar_logger.info("Read 512 cost: {}, Write 512 cost: {}", cost_read_512, cost_write_512);
        seastar_logger.info("Read 128k cost: {}, Write 128k cost: {}", cost_read_128k, cost_write_128k);

        const auto& fg = internal::get_throttler(tio.queue, internal::io_direction_and_length::write_idx);
        const auto& tb = fg.token_bucket();
        double rate = tb.rate();

        auto fg_rate = std::chrono::duration<double, io_throttler::rate_resolution>(std::chrono::seconds(1)).count();
        double iops_read = rate / cost_read_512 * fg_rate;
        double iops_write = rate / cost_write_512 * fg_rate;
        double bandwidth_read = rate / (cost_read_128k - cost_read_512) * (bw_req_size - iops_req_size) * fg_rate;
        double bandwidth_write = rate / (cost_write_128k - cost_write_512) * (bw_req_size - iops_req_size) * fg_rate;
        seastar_logger.info("IOPS read: {}, IOPS write: {}, Bandwidth read: {}, Bandwidth write: {}",
                            iops_read, iops_write, bandwidth_read, bandwidth_write);

        auto within_margin = [&] (double computed, double configured) {
            float error_margin = 0.05f; // 5% error margin
            return std::abs(computed - configured) / configured < error_margin;
        };
        BOOST_CHECK(within_margin(iops_read, d.read_req_rate));
        BOOST_CHECK(within_margin(iops_write, d.write_req_rate));
        BOOST_CHECK(within_margin(bandwidth_read, d.read_bytes_rate));
        BOOST_CHECK(within_margin(bandwidth_write, d.write_bytes_rate));

        // Verify the no-deadlock invariant: the max_request_length chosen
        // by the io_group must be small enough that its capacity cost never
        // exceeds the burst limit.  If violated, a split piece could never
        // accumulate enough tokens and would stall indefinitely.
        auto max_len = tio.max_request_length(internal::io_direction_and_length::write_idx);
        auto cap_max_len = tio.queue.request_capacity(
            internal::io_direction_and_length(internal::io_direction_and_length::write_idx, max_len));
        BOOST_REQUIRE_LE(cap_max_len, fg.maximum_capacity());
    }
}

// Returns what disk_config_params::parse_config() logs, given the
// --io-properties option, or without it.
static std::string parse_config_log(std::optional<std::string> io_properties) {
    app_template::seastar_options opts;
    if (io_properties) {
        opts.smp_opts.io_properties.set_value(*io_properties);
    }
    std::ostringstream log;
    auto saved_level = seastar_logger.level();
    seastar_logger.set_level(log_level::info);
    logger::set_ostream(log);
    auto restore_log = defer([saved_level] () noexcept {
        logger::set_ostream(std::cerr);
        seastar_logger.set_level(saved_level);
    });
    internal::disk_config_params(2).parse_config(opts.smp_opts, opts.reactor_opts);
    return log.str();
}

SEASTAR_THREAD_TEST_CASE(test_no_io_properties_message) {
    // Check that a program without I/O properties logs that it has none.
    BOOST_CHECK_NE(parse_config_log(std::nullopt).find("No I/O properties"), std::string::npos);
    // Check that a program whose I/O properties list a disk doesn't log it,
    // although it also has a queue for the disks that they don't list.
    auto io_properties = "disks:\n"
            "  - mountpoint: /\n"
            "    read_iops: 100000\n"
            "    read_bandwidth: 1G\n"
            "    write_iops: 100000\n"
            "    write_bandwidth: 1G\n";
    BOOST_CHECK_EQUAL(parse_config_log(io_properties).find("No I/O properties"), std::string::npos);
}

SEASTAR_THREAD_TEST_CASE(test_unconfigured_io_queue) {
    io_queue_for_tests tio;

    BOOST_CHECK_EQUAL(tio.max_request_length(internal::io_direction_and_length::read_idx), tio.request_length_limit());
    BOOST_CHECK_EQUAL(tio.max_request_length(internal::io_direction_and_length::write_idx), tio.request_length_limit());

    for (uint64_t reqsize = 512; reqsize < 128 << 10; reqsize <<= 1) {
        auto cost_read = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::read_idx, reqsize));
        auto cost_write = tio.queue.request_capacity(internal::io_direction_and_length(internal::io_direction_and_length::write_idx, reqsize));

        BOOST_CHECK_EQUAL(cost_read, 0);
        BOOST_CHECK_EQUAL(cost_write, 0);
    }
}

SEASTAR_THREAD_TEST_CASE(test_destroy_priority_class_with_requests) {
    io_queue_for_tests tio;

    auto sg = create_scheduling_group("a", 100).get();

    auto fx = tio.queue_request(sg,
        internal::io_direction_and_length(internal::io_direction_and_length::read_idx, 0),
        internal::io_request::make_write(0, 0, nullptr, 1, false),
        nullptr, {});

    // Push this request through to make io-queue instantiate the priority class
    tio.queue.poll_io_queue();
    tio.sink.drain([] (const internal::io_request& rq, io_completion* desc) -> bool {
        desc->complete_with(1);
        return true;
    });
    BOOST_REQUIRE_EQUAL(fx.get(), 1);

    BOOST_REQUIRE(tio.is_class_registered(sg));
    tio.queue.destroy_priority_class(sg);
    destroy_scheduling_group(sg).get();
    BOOST_REQUIRE(!tio.is_class_registered(sg));
}

SEASTAR_THREAD_TEST_CASE(test_gauge_integrator_test) {
    util::integrated_length<unsigned short, std::chrono::steady_clock> gi;
    auto seed = std::random_device{}();
    std::default_random_engine reng(seed);
    std::uniform_int_distribution<> qlen(0, 250);
    std::uniform_int_distribution<> dur(100, 1000);
    auto now = std::chrono::steady_clock::now();
    auto prev_value = gi.integral();

    auto accumulate = [&] (std::function<unsigned short()> v) {
        std::chrono::microseconds total_duration(0);
        for (int i = 0; i < 13425; i++) {
            auto d = std::chrono::microseconds(dur(reng));
            total_duration += d;
            now += d;
            gi = v();
            gi.checkpoint(now);
        }
        return std::chrono::duration_cast<std::chrono::seconds>(total_duration);
    };

    // step one -- check static value
    for (int m = 0; m < 10; m++) {
        auto value = qlen(reng);
        auto seconds = accumulate([value] { return value; });
        auto iv = gi.integral();
        auto delta = iv - prev_value;
        prev_value = iv;
        fmt::print("value={:<6d} integral={:<10d} duration={:<4d} result={:<6d}\n",
            value, delta, seconds.count(), delta / seconds.count()
        );
        BOOST_REQUIRE_GE(delta / seconds.count(), (unsigned short)(value * 0.9));
        BOOST_REQUIRE_LE(delta / seconds.count(), (unsigned short)(value * 1.9));
    }

    // step two -- check disperse values
    for (int m = 0; m < 16; m++) {
        auto min_v = std::numeric_limits<unsigned short>::max();
        auto max_v = std::numeric_limits<unsigned short>::min();
        auto seconds = accumulate([&] {
                auto v = qlen(reng);
                min_v = std::min<unsigned short>(v, min_v);
                max_v = std::max<unsigned short>(v, max_v);
                return v;
        });
        auto iv = gi.integral();
        auto delta = iv - prev_value;
        prev_value = iv;
        fmt::print("value=[{:d},{:d}] integral={:<10d} duration={:<4d} result={:<6d}\n",
            min_v, max_v, delta, seconds.count(), delta / seconds.count()
        );
        BOOST_REQUIRE_GE(delta / seconds.count(), min_v);
        BOOST_REQUIRE_LE(delta / seconds.count(), max_v);
    }
    fmt::print("done\n");
}

// The token bucket batches replenishments in bandwidth_threshold_in_blocks
// (128 KiB) increments; the last batch in a measurement window may overshoot
// the configured bandwidth+burst limit by up to one threshold unit.
static constexpr size_t bw_slack = 128*1024;

struct bandwidth_measurement {
    size_t bytes = 0;
    std::chrono::steady_clock::time_point start;
    std::chrono::steady_clock::time_point end;

    size_t bandwidth() const {
        return bytes / std::chrono::duration<double>(end - start).count();
    }
};

// Bandwidth of both workloads over one window that spans both runs. Adding
// their separate bandwidths overstates it: the workload measured later has the
// other's share once the other stops, but each is divided by its own window.
static size_t combined_bandwidth(const bandwidth_measurement& a, const bandwidth_measurement& b) {
    return bandwidth_measurement{a.bytes + b.bytes, std::min(a.start, b.start), std::max(a.end, b.end)}.bandwidth();
}

// The measured bandwidth is a cumulative average since the start of the run, so
// the initial burst is folded into it: over a one second window the burst
// accounts for ~9% of the bytes seen, and it shrinks as 1/window from there. A
// caller that compares two of these against each other wants a window long
// enough that the burst no longer dominates the comparison; min_window puts a
// floor on the measured interval for those. The default of 5 seconds dilutes
// the burst enough for the plain "reaches the goal" checks.
static future<bandwidth_measurement> run_and_check_bandwidth(io_queue_for_tests& tio, scheduling_group sg, size_t bandwidth_goal, unsigned parallelizm = 1, std::chrono::seconds min_window = std::chrono::seconds(5), size_t req_size = 128*1024, int direction = internal::io_direction_and_length::read_idx) {
    fmt::print("Run {} workload\n", internal::scheduling_group_index(sg));
    bool keep_going = true;
    uint64_t nr_requests = 0;

    auto submitter = parallel_for_each(std::views::iota(0u, parallelizm), [&] (auto i) {
        return do_until([&keep_going] { return !keep_going; }, [&] {
            return tio.queue_request(sg,
                internal::io_direction_and_length(direction, req_size),
                internal::io_request::make_write(0, 0, nullptr, req_size, false),
                nullptr, {}).then([&nr_requests] (auto size) {
                    nr_requests++;
                    return make_ready_future<>();
                });
        });
    });


    auto start = std::chrono::steady_clock::now();
    auto stop = start + std::chrono::seconds(60);
    bandwidth_measurement result;

    while (true) {
        co_await seastar::sleep(std::chrono::seconds(1));
        auto now = std::chrono::steady_clock::now();
        result = {nr_requests * req_size, start, now};
        auto real_bandwidth = result.bandwidth();
        fmt::print("Measured for {} {} MB/s, goal {} MB/s\n", internal::scheduling_group_index(sg), real_bandwidth >> 20, bandwidth_goal >> 20);
        if ((real_bandwidth >= bandwidth_goal && now >= start + min_window) || now >= stop) {
            break;
        }
    }

    keep_going = false;
    co_await std::move(submitter);
    co_return result;
}

struct background_drain {
    std::vector<io_queue_for_tests*> tios;
    bool keep_going;
    std::chrono::microseconds poll_interval;
    future<> done;

    future<> start_draining() {
        return async([this] {
            while (keep_going) {
                for (auto* tio : tios) {
                    tio->queue.poll_io_queue();
                    tio->sink.drain([] (const internal::io_request& rq, io_completion* desc) -> bool {
                        const auto& op = rq.as<internal::io_request::operation::write>();
                        desc->complete_with(op.size);
                        return true;
                    });
                }
                if (poll_interval.count() > 0) {
                    seastar::sleep(poll_interval).get();
                } else {
                    maybe_yield().get();
                }
            }
        });
    }

    background_drain(std::vector<io_queue_for_tests*> t, std::chrono::microseconds interval = {})
        : tios(std::move(t))
        , keep_going(true)
        , poll_interval(interval)
        , done(start_draining())
    { }

    background_drain(io_queue_for_tests& t, std::chrono::microseconds interval = {})
        : background_drain(std::vector<io_queue_for_tests*>{&t}, interval)
    { }

    future<> stop() {
        fmt::print("Stop drainer\n");
        keep_going = false;
        return std::move(done);
    }
};

SEASTAR_THREAD_TEST_CASE(test_class_bandwidth_throttler) {
    io_queue_for_tests tio;

    const size_t bandwidth = 100*1024*1024;

    auto sg = create_scheduling_group("a", 100).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg).get();
    });
    tio.queue.update_bandwidth_for_class(sg, bandwidth).get();

    background_drain drain(tio);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    auto bw = run_and_check_bandwidth(tio, sg, bandwidth * 0.9).get().bandwidth();
    BOOST_REQUIRE_LE(bw, bandwidth * 1.15);
}

SEASTAR_THREAD_TEST_CASE(test_class_group_bandwidth_throttler) {
    io_queue_for_tests tio;

    const size_t burst = 10*1024*1024;
    const size_t bandwidth = 100*1024*1024;
    auto ssg = create_scheduling_supergroup(100).get();
    auto sg = create_scheduling_group("a", "a", 100, ssg).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg).get();
        destroy_scheduling_supergroup(ssg).get();
    });
    tio.queue.update_bandwidth_for_class_group(ssg, bandwidth).get();

    background_drain drain(tio);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    auto bw = run_and_check_bandwidth(tio, sg, bandwidth * 0.9).get().bandwidth();
    BOOST_REQUIRE_LE(bw, bandwidth + burst + bw_slack);
}

SEASTAR_THREAD_TEST_CASE(test_2_class_group_bandwidth_throttler) {
    io_queue_for_tests tio;

    const size_t burst = 10*1024*1024;
    const size_t bandwidth = 70*1024*1024;
    const size_t group_bandwidth = 100*1024*1024;

    auto ssg = create_scheduling_supergroup(100).get();
    auto sg0 = create_scheduling_group("a", "a", 100, ssg).get();
    auto sg1 = create_scheduling_group("b", "b", 100, ssg).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg1).get();
        destroy_scheduling_group(sg0).get();
        destroy_scheduling_supergroup(ssg).get();
    });

    tio.queue.update_bandwidth_for_class(sg0, bandwidth).get();
    tio.queue.update_bandwidth_for_class(sg1, bandwidth).get();
    tio.queue.update_bandwidth_for_class_group(ssg, group_bandwidth).get();

    background_drain drain(tio);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Set goal to be 40% of the maximum, as both classes will hit
    // the group limit and won't reach their personal limits
    auto f0 = run_and_check_bandwidth(tio, sg0, bandwidth * 0.4);
    auto f1 = run_and_check_bandwidth(tio, sg1, bandwidth * 0.4);

    auto m0 = f0.get();
    auto m1 = f1.get();

    // None of the classes must exceed its personal bandwidth
    BOOST_REQUIRE_LE(m0.bandwidth(), bandwidth + burst + bw_slack);
    BOOST_REQUIRE_LE(m1.bandwidth(), bandwidth + burst + bw_slack);
    // Both classes must not exceed the group bandwidth
    BOOST_REQUIRE_LE(combined_bandwidth(m0, m1), group_bandwidth + burst + bw_slack);
}

SEASTAR_THREAD_TEST_CASE(test_2_class_group_bandwidth_throttler_1_unlimited) {
    io_queue_for_tests tio;

    const size_t burst = 10*1024*1024;
    const size_t bandwidth = 40*1024*1024;
    const size_t group_bandwidth = 100*1024*1024;

    auto ssg = create_scheduling_supergroup(100).get();
    auto sg0 = create_scheduling_group("a", "a", 100, ssg).get();
    auto sg1 = create_scheduling_group("b", "b", 100, ssg).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg1).get();
        destroy_scheduling_group(sg0).get();
        destroy_scheduling_supergroup(ssg).get();
    });

    tio.queue.update_bandwidth_for_class(sg0, bandwidth).get();
    tio.queue.update_bandwidth_for_class_group(ssg, group_bandwidth).get();

    background_drain drain(tio);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Set goal to be 40% of the maximum, as both classes will hit
    // the group limit and won't reach their personal limits
    auto f0 = run_and_check_bandwidth(tio, sg0, bandwidth * 0.4);
    auto f1 = run_and_check_bandwidth(tio, sg1, group_bandwidth * 0.4);

    auto m0 = f0.get();
    auto m1 = f1.get();

    // Limited class must not exceed its personal bandwidth
    BOOST_REQUIRE_LE(m0.bandwidth(), bandwidth + burst + bw_slack);
    // Both classes must not exceed the group bandwidth
    BOOST_REQUIRE_LE(combined_bandwidth(m0, m1), group_bandwidth + burst + bw_slack);
}

SEASTAR_THREAD_TEST_CASE(test_2_class_group_bandwidth_throttler_1_idle) {
    io_queue_for_tests tio;

    const size_t burst = 10*1024*1024;
    const size_t group_bandwidth = 100*1024*1024;
    const size_t req_size = 128*1024;
    const unsigned parallelism = 16;

    // The idle class is created first so that it dispatches before the
    // saturating one within a poll
    auto ssg = create_scheduling_supergroup(100).get();
    auto sg_idle = create_scheduling_group("i", "i", 100, ssg).get();
    auto sg_sat = create_scheduling_group("s", "s", 100, ssg).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg_sat).get();
        destroy_scheduling_group(sg_idle).get();
        destroy_scheduling_supergroup(ssg).get();
    });

    tio.queue.update_bandwidth_for_class_group(ssg, group_bandwidth).get();

    background_drain drain(tio);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // sg_sat saturates the group alone, so the group is throttled on its
    // dispatch and plugged back by the throttler timer, over and over.
    // Once, sg_idle drops a burst of requests that are dispatched in the
    // same pass as sg_sat's ones (siblings keep dispatching within the
    // pass after one of them throttles the group). sg_sat must still be
    // held to the group bandwidth after that, with sg_idle gone idle.
    // Measure for 5 seconds to dilute the 10MB burst
    auto f = run_and_check_bandwidth(tio, sg_sat, group_bandwidth * 0.9, parallelism, std::chrono::seconds(5));
    seastar::sleep(std::chrono::seconds(1)).get();
    parallel_for_each(std::views::iota(0u, parallelism), [&] (auto i) {
        return tio.queue_request(sg_idle,
            internal::io_direction_and_length(internal::io_direction_and_length::read_idx, req_size),
            internal::io_request::make_write(0, 0, nullptr, req_size, false),
            nullptr, {}).discard_result();
    }).get();
    auto m = f.get();

    BOOST_REQUIRE_LE(m.bandwidth(), group_bandwidth + burst + bw_slack);
}

static void do_test_2_class_group_fair_shares(std::chrono::microseconds poll_interval) {
    const size_t burst = 10*1024*1024;
    const size_t bandwidth = 100*1024*1024;

    io_queue::config cfg{0};
    cfg.blocks_count_rate = io_queue::read_request_base_count * ((bandwidth * 10) >> io_queue::block_size_shift);
    io_queue_for_tests tio(cfg);

    auto ssg = create_scheduling_supergroup(200).get();
    auto sg0 = create_scheduling_group("a", "a", 400, ssg).get();
    auto sg1 = create_scheduling_group("b", "b", 100, ssg).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg1).get();
        destroy_scheduling_group(sg0).get();
        destroy_scheduling_supergroup(ssg).get();
    });

    tio.queue.update_bandwidth_for_class_group(ssg, bandwidth).get();

    background_drain drain(tio, poll_interval);
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Unlike the tests above, this one compares the two bandwidths against each
    // other, within 1.25%. A one second window cannot support that: the burst is
    // then ~9% of what is measured, so a couple of requests' worth of variation
    // in how it lands between the two classes moves the ratio further than the
    // check allows. Four seconds dilutes the burst term, and the quantisation of
    // the measurement itself, by 4x.
    //
    // A single poll can hand out up to 1 MB of tokens, i.e. 8 requests. Keep
    // several times that in flight, so that a class doesn't run out of requests
    // before it runs out of tokens when the polls are late.
    const unsigned parallelism = 32;
    auto f0 = run_and_check_bandwidth(tio, sg0, bandwidth * 0.8 * 0.95, parallelism, std::chrono::seconds(4));
    auto f1 = run_and_check_bandwidth(tio, sg1, bandwidth * 0.2 * 0.95, parallelism, std::chrono::seconds(4));
    auto m0 = f0.get();
    auto m1 = f1.get();
    auto bw0 = m0.bandwidth();
    auto bw1 = m1.bandwidth();

    // Check that shares are roughly respected
    BOOST_REQUIRE_LE(float(bw0) / float(bw1), 4.05);
    BOOST_REQUIRE_GE(float(bw0) / float(bw1), 3.95);
    BOOST_REQUIRE_LE(combined_bandwidth(m0, m1), bandwidth + burst + bw_slack);
}

SEASTAR_THREAD_TEST_CASE(test_2_class_group_bandwidth_throttler_fair_shares) {
    do_test_2_class_group_fair_shares({});
}

// Same, but on a reactor that polls rarely. Over such an interval the disk
// generates several times more tokens than the queue can hold, and the classes
// must not take the excess into account when they work out their demand.
SEASTAR_THREAD_TEST_CASE(test_2_class_group_bandwidth_throttler_fair_shares_late_polls) {
    do_test_2_class_group_fair_shares(std::chrono::milliseconds(5));
}

// Verify the end-to-end disk-level rate limiting: generate_config() correctly
// translates disk_params into token costs, and the io_queue dispatch actually
// honours those limits at runtime.
SEASTAR_THREAD_TEST_CASE(test_disk_level_rate_limiting) {
    internal::disk_config_params disk_config(1);

    // Part 1: bandwidth-only limit.  With only read_bytes_rate configured the
    // throughput should be capped at that value regardless of the (unconfigured)
    // IOPS dimension.  Use a small request size (4 KiB) that is guaranteed to
    // stay below max_request_length so that no splitting occurs.
    {
        const size_t bw_limit = 50 << 20;  // 50 MB/s
        constexpr size_t req_size = 4096;
        internal::disk_params d;
        d.read_bytes_rate = bw_limit;
        d.write_bytes_rate = bw_limit;

        auto io_config = disk_config.generate_config(d, 0, 1);
        io_config.mountpoint = "bw-test";
        io_queue_for_tests tio(io_config);
        background_drain drain(tio);

        auto bw = run_and_check_bandwidth(tio, get_default_pc(), bw_limit * 0.9, 4, std::chrono::seconds(5), req_size).get().bandwidth();
        BOOST_REQUIRE_LE(bw, bw_limit + bw_slack);

        drain.stop().get();
    }

    // Part 2: IOPS-only limit.  Small (512 B) requests are IOPS-dominated,
    // so with only read_req_rate configured the request rate should be capped.
    // run_and_check_bandwidth measures bytes/s; dividing by req_size gives IOPS.
    {
        const size_t iops_limit = 5000;
        constexpr size_t req_size = 512;
        internal::disk_params d;
        d.read_req_rate = iops_limit;
        d.write_req_rate = iops_limit;

        auto io_config = disk_config.generate_config(d, 0, 1);
        io_config.mountpoint = "iops-test";
        io_queue_for_tests tio(io_config);
        background_drain drain(tio);

        auto iops_as_bw = run_and_check_bandwidth(tio, get_default_pc(), iops_limit * req_size * 0.9, 8, std::chrono::seconds(5), req_size).get().bandwidth();
        BOOST_REQUIRE_LE(iops_as_bw / req_size, iops_limit * 1.1);

        drain.stop().get();
    }
}

// Verify that a high-share but low-activity class does not waste tokens.
// Class A has 10x the shares of class B but always has just 1 request
// queued (parallelism=1).  A stays active in the dispatch tree, receiving
// 91% of tokens per tick, but only consuming one request's worth.  The
// excess accumulates in A's pouch until it hits burst_limit, after which
// subsequent refills silently overflow — starving B.
//
// In a work-conserving scheduler, B should get close to the full disk
// throughput since A barely uses any.  Without the fix, B is limited to
// its proportional share (~9%).
// A class with few shares on one shard must be able to take what a class
// with many shares on another shard doesn't use
SEASTAR_THREAD_TEST_CASE(test_low_share_class_takes_what_other_shard_leaves) {
    internal::disk_config_params disk_config(1);

    const size_t bw_limit = 50 << 20;  // 50 MB/s
    constexpr size_t req_size = 4096;
    // The high-share class issues one request every 2ms: 2 MB/s
    const auto hi_period = std::chrono::milliseconds(2);
    const size_t hi_bandwidth = req_size * 500;

    internal::disk_params d;
    d.read_bytes_rate = bw_limit;
    d.write_bytes_rate = bw_limit;

    // One io_group, the rate is per group, not per queue
    auto io_config = disk_config.generate_config(d, 0, 1);
    io_config.mountpoint = "cross-shard-demand-test";
    // Both queues would register the same metrics, being on one shard
    io_config.with_metrics = false;
    io_queue_for_tests shard0(io_config);
    io_queue_for_tests shard1(shard0.group);

    auto sg_hi = create_scheduling_group("hi", 2000).get();
    auto sg_lo = create_scheduling_group("lo", 100).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg_lo).get();
        destroy_scheduling_group(sg_hi).get();
    });

    background_drain drain({&shard0, &shard1}, std::chrono::microseconds(500));
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Shard 0: high shares, little to do
    bool hi_keep_going = true;
    auto hi_submitter = do_until([&hi_keep_going] { return !hi_keep_going; }, [&] {
        return shard0.queue_request(sg_hi,
            internal::io_direction_and_length(internal::io_direction_and_length::read_idx, req_size),
            internal::io_request::make_write(0, 0, nullptr, req_size, false),
            nullptr, {}).then([&] (auto) {
                return seastar::sleep(hi_period);
            });
    });

    // Shard 1: low shares, as much as it can get. Split by shares alone
    // it gets 100/2100 of the disk whenever the high-share class is
    // active, which is often enough to leave it with ~37 MB/s; it must
    // get what the high-share class leaves instead. A request completes
    // at the next poll at best, and a poll dispatches at most the 64 KB
    // of tokens the class can hold, so keep 16 in flight: with fewer the
    // poll rate caps the bandwidth.
    auto bw_lo = run_and_check_bandwidth(shard1, sg_lo, (bw_limit - hi_bandwidth) * 0.9, 16, std::chrono::seconds(5), req_size).get().bandwidth();

    hi_keep_going = false;
    hi_submitter.get();

    fmt::print("lo: {} MB/s, disk: {} MB/s, hi takes {} KB/s\n", bw_lo >> 20, bw_limit >> 20, hi_bandwidth >> 10);
    BOOST_REQUIRE_GE(bw_lo, (bw_limit - hi_bandwidth) * 0.9);
}

// A class that only reads must not hold back writers on other shards with
// its shares. On its own shard it wouldn't anyway: the tokens it doesn't
// use for writes fill its pouch and overflow to its siblings.
SEASTAR_THREAD_TEST_CASE(test_read_only_class_does_not_reserve_writes) {
    internal::disk_config_params disk_config(1);

    const size_t bw_limit = 50 << 20;  // 50 MB/s each way
    constexpr size_t req_size = 4096;

    internal::disk_params d;
    d.read_bytes_rate = bw_limit;
    d.write_bytes_rate = bw_limit;

    auto io_config = disk_config.generate_config(d, 0, 1);
    io_config.mountpoint = "duplex-demand-test";
    io_config.duplex = true;
    io_config.with_metrics = false;
    io_queue_for_tests shard0(io_config);
    io_queue_for_tests shard1(shard0.group);

    auto sg_rd = create_scheduling_group("rd", 1000).get();
    auto sg_wr = create_scheduling_group("wr", 100).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg_wr).get();
        destroy_scheduling_group(sg_rd).get();
    });

    background_drain drain({&shard0, &shard1}, std::chrono::microseconds(500));
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Shard 0: the reader saturates the reads stream for as long as the
    // writer is measured. A poll serves ~7 of its requests, so with 16 in
    // flight it never runs dry and stays active throughout, keeping its
    // shares in the bucket; with fewer it would drop out on some polls
    // and hand the writer those polls' writes for free.
    bool rd_keep_going = true;
    uint64_t rd_nr_requests = 0;
    auto rd_submitter = parallel_for_each(std::views::iota(0u, 16u), [&] (auto) {
        return do_until([&rd_keep_going] { return !rd_keep_going; }, [&] {
            return shard0.queue_request(sg_rd,
                internal::io_direction_and_length(internal::io_direction_and_length::read_idx, req_size),
                internal::io_request::make_write(0, 0, nullptr, req_size, false),
                nullptr, {}).then([&rd_nr_requests] (auto) {
                    rd_nr_requests++;
                    return make_ready_future<>();
                });
        });
    });

    // Shard 1: the writer saturates the writes stream. Counted by shares
    // the reader's shard would take 1000/1100 of the writes stream too,
    // leaving the writer with 4.5 MB/s; it asks for nothing there, so the
    // writer gets it all.
    auto start = std::chrono::steady_clock::now();
    auto bw_wr = run_and_check_bandwidth(shard1, sg_wr, bw_limit * 0.9, 16, std::chrono::seconds(5), req_size, internal::io_direction_and_length::write_idx).get().bandwidth();
    auto bw_rd = bandwidth_measurement{rd_nr_requests * req_size, start, std::chrono::steady_clock::now()}.bandwidth();

    rd_keep_going = false;
    rd_submitter.get();

    fmt::print("rd: {} MB/s, wr: {} MB/s, disk: {} MB/s each way\n", bw_rd >> 20, bw_wr >> 20, bw_limit >> 20);
    BOOST_REQUIRE_GE(bw_rd, bw_limit * 0.9);
    BOOST_REQUIRE_GE(bw_wr, bw_limit * 0.9);
}

// A group with many shares and little to do must leave the disk to a
// class with few shares on another shard, the same way a class does
SEASTAR_THREAD_TEST_CASE(test_low_share_class_takes_what_quiet_group_leaves) {
    internal::disk_config_params disk_config(1);

    const size_t bw_limit = 50 << 20;  // 50 MB/s
    constexpr size_t req_size = 4096;
    const auto hi_period = std::chrono::milliseconds(2);
    const size_t hi_bandwidth = req_size * 500;  // 2 MB/s

    internal::disk_params d;
    d.read_bytes_rate = bw_limit;
    d.write_bytes_rate = bw_limit;

    auto io_config = disk_config.generate_config(d, 0, 1);
    io_config.mountpoint = "group-demand-test";
    io_config.with_metrics = false;
    io_queue_for_tests shard0(io_config);
    io_queue_for_tests shard1(shard0.group);

    auto ssg = create_scheduling_supergroup(2000).get();
    auto sg_hi = create_scheduling_group("hi", "hi", 100, ssg).get();
    auto sg_lo = create_scheduling_group("lo", 100).get();
    auto destroy_groups = defer([&] () noexcept {
        destroy_scheduling_group(sg_lo).get();
        destroy_scheduling_group(sg_hi).get();
        destroy_scheduling_supergroup(ssg).get();
    });

    background_drain drain({&shard0, &shard1}, std::chrono::microseconds(500));
    auto stop = defer([&] () noexcept {
        drain.stop().get();
    });

    // Shard 0: the group's only class issues a request every 2ms
    bool hi_keep_going = true;
    auto hi_submitter = do_until([&hi_keep_going] { return !hi_keep_going; }, [&] {
        return shard0.queue_request(sg_hi,
            internal::io_direction_and_length(internal::io_direction_and_length::read_idx, req_size),
            internal::io_request::make_write(0, 0, nullptr, req_size, false),
            nullptr, {}).then([&] (auto) {
                return seastar::sleep(hi_period);
            });
    });

    // Shard 1: low shares, as much as it can get. 16 in flight for the
    // same reason as in the cross-shard test above
    auto bw_lo = run_and_check_bandwidth(shard1, sg_lo, (bw_limit - hi_bandwidth) * 0.9, 16, std::chrono::seconds(5), req_size).get().bandwidth();

    hi_keep_going = false;
    hi_submitter.get();

    fmt::print("lo: {} MB/s, disk: {} MB/s, group takes {} KB/s\n", bw_lo >> 20, bw_limit >> 20, hi_bandwidth >> 10);
    BOOST_REQUIRE_GE(bw_lo, (bw_limit - hi_bandwidth) * 0.9);
}

SEASTAR_THREAD_TEST_CASE(test_idle_class_does_not_waste_tokens) {
    internal::disk_config_params disk_config(1);

    const size_t bw_limit = 50 << 20;  // 50 MB/s
    constexpr size_t req_size = 4096;
    constexpr unsigned parallelism_a = 2;

    internal::disk_params d;
    d.read_bytes_rate = bw_limit;
    d.write_bytes_rate = bw_limit;

    auto io_config = disk_config.generate_config(d, 0, 1);
    io_config.mountpoint = "work-conserve-test";
    io_queue_for_tests tio(io_config);

    auto sg_a = create_scheduling_group("a", 1000).get();
    auto sg_b = create_scheduling_group("b", 100).get();

    // Poll at a realistic interval so that tokens accumulate between polls.
    // A tight-loop drain (as on idle CPU) replenishes per-nanosecond, which
    // prevents the pouch from filling.  A 500µs interval mimics a loaded
    // reactor and lets the overflow redistribution path trigger.
    background_drain drain(tio, std::chrono::microseconds(500));

    // A: high-shares, low activity — parallelism=2 keeps at most 2 requests
    // queued.  Each poll, A dispatches 2 requests but receives far more
    // tokens than that from its 91% proportional share.  The excess
    // overflows and must be redistributed to B.
    bool a_keep_going = true;
    uint64_t a_nr_requests = 0;
    auto a_submitter = parallel_for_each(std::views::iota(0u, parallelism_a), [&] (auto) {
        return do_until([&a_keep_going] { return !a_keep_going; }, [&] {
            return tio.queue_request(sg_a,
                internal::io_direction_and_length(internal::io_direction_and_length::read_idx, req_size),
                internal::io_request::make_write(0, 0, nullptr, req_size, false),
                nullptr, {}).then([&a_nr_requests] (auto) {
                    a_nr_requests++;
                    return make_ready_future<>();
                });
        });
    });

    // B: saturated — 8 parallel submitters keeping the queue full.
    auto f_b = run_and_check_bandwidth(tio, sg_b, bw_limit / 2, 8, std::chrono::seconds(5), req_size);

    auto bw_b = f_b.get().bandwidth();

    a_keep_going = false;
    a_submitter.get();
    drain.stop().get();

    fmt::print("A: {} requests, B: {} MB/s, disk: {} MB/s\n",
               a_nr_requests, bw_b >> 20, bw_limit >> 20);

    // B should get at least 50% of the disk bandwidth.  Without the fix,
    // A's overflowing tokens are lost and B is starved to ~4 MB/s.
    BOOST_REQUIRE_GE(bw_b, bw_limit / 2);

    destroy_scheduling_group(sg_b).get();
    destroy_scheduling_group(sg_a).get();
}

SEASTAR_THREAD_TEST_CASE(test_get_all_io_queues) {
    auto queues = engine().get_all_io_queues();
    // The test environment should have at least one io_queue configured
    BOOST_CHECK(!queues.empty());
    // Verify no duplicates (io_queues can be shared between devices)
    std::sort(queues.begin(), queues.end());
    auto it = std::unique(queues.begin(), queues.end());
    BOOST_CHECK(it == queues.end());
    // The default io_queue (device 0) should be in the returned set
    auto& default_queue = engine().get_io_queue(0);
    BOOST_CHECK(std::find(queues.begin(), queues.end(), &default_queue) != queues.end());
    // Every queue reachable via try_get_io_queue for known devices
    // should appear in the result. Stat the current directory to
    // discover its device and verify the queue for that device is present.
    auto sd = file_stat(".").get();
    if (auto* q = engine().try_get_io_queue(sd.device_id)) {
        BOOST_CHECK(std::find(queues.begin(), queues.end(), q) != queues.end());
    }
}
