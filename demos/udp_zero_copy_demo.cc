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

#include <seastar/core/seastar.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/thread.hh>
#include <seastar/core/units.hh>
#include <seastar/core/timer.hh>
#include <seastar/net/api.hh>
#include <seastar/util/assert.hh>
#include <seastar/util/log.hh>
#include <algorithm>
#include <random>
#include <iomanip>
#include <iostream>
#include "../apps/lib/stop_signal.hh"

using namespace seastar;
using namespace net;
using namespace std::chrono_literals;
namespace bpo = boost::program_options;

template <typename Duration>
typename Duration::rep to_seconds(Duration d) {
    return std::chrono::duration_cast<std::chrono::seconds>(d).count();
}

class server {
private:
    udp_channel _chan;
    timer<> _stats_timer;
    uint64_t _n_sent {};
    size_t _chunk_size;
    bool _copy;
    steady_clock_type::time_point _last;
    sstring _key;
    size_t _packet_size = 8*KB;
    char* _mem;
    size_t _mem_size;
    std::mt19937 _rnd;
    std::random_device _randem_dev;
    std::uniform_int_distribution<size_t> _chunk_distribution;
    future<> _task = make_ready_future<>();
    bool _stopping = false;
private:
    char* next_chunk() {
        return _mem + _chunk_distribution(_rnd);
    }
public:
    server()
        : _rnd(std::random_device()()) {
    }
    future<> send(ipv4_addr dst, std::vector<temporary_buffer<char>> bufs) {
        return _chan.send(dst, bufs).then([this] {
            _n_sent++;
        });
    }
    void start(int chunk_size, bool copy, size_t mem_size) {
        ipv4_addr listen_addr{10000};
        _chan = make_bound_datagram_channel(listen_addr);

        std::cout << "Listening on " << listen_addr << std::endl;

        _last = steady_clock_type::now();
        _stats_timer.set_callback([this] {
            auto now = steady_clock_type::now();
            std::cout << "Out: "
                << std::setprecision(2) << std::fixed
                << (double)_n_sent / to_seconds(now - _last)
                << " pps" << std::endl;
            _last = now;
            _n_sent = 0;
        });
        _stats_timer.arm_periodic(1s);

        _chunk_size = chunk_size;
        _copy = copy;
        _key = sstring(new char[64], 64);

        _mem = new char[mem_size];
        _mem_size = mem_size;

        // Fill the pool with random bytes. It can be large, so yield every
        // now and then not to stall the reactor.
        static constexpr size_t fill_step = 128 * KB;
        for (size_t off = 0; off < mem_size; off += fill_step) {
            std::generate_n(_mem + off, std::min(fill_step, mem_size - off), [this] { return _rnd(); });
            thread::maybe_yield();
        }

        _chunk_distribution = std::uniform_int_distribution<size_t>(0, _mem_size - _chunk_size * 3);

        SEASTAR_ASSERT(3 * _chunk_size <= _packet_size);

        // Run sender in background.
        _task = keep_doing([this] {
            return _chan.receive().then([this] (datagram dgram) {
                auto chunk = next_chunk();
                std::vector<temporary_buffer<char>> bufs;
                bufs.reserve(3);
                for (unsigned int i = 0; i < 3; i++) {
                    if (_copy) {
                        bufs.emplace_back(temporary_buffer<char>(chunk, _chunk_size));
                    } else {
                        bufs.emplace_back(temporary_buffer<char>(chunk, _chunk_size, deleter()));
                    }
                    chunk += _chunk_size;
                }
                return send(dgram.get_src(), std::move(bufs));
            });
        }).handle_exception([this] (std::exception_ptr ep) {
            // receive() and send() fail when the channel is shut down, that's how the loop stops
            if (!_stopping) {
                std::cerr << fmt::format("Server loop failed: {}\n", seastar::formattable(ep));
            }
        });
    }

    future<> stop() {
        _stopping = true;
        _stats_timer.cancel();
        _chan.shutdown_input();
        _chan.shutdown_output();
        return std::move(_task);
    }
};

int main(int ac, char ** av) {
    app_template app;
    app.add_options()
        ("chunk-size", bpo::value<int>()->default_value(1024),
             "Chunk size")
        ("mem-size", bpo::value<int>()->default_value(512),
             "Memory pool size in MiB")
        ("copy", "Copy data rather than send via zero-copy")
        ;
    return app.run(ac, av, [&app] {
        return seastar::async([&app] {
            seastar_apps_lib::stop_signal stop_signal;
            server s;
            auto&& config = app.configuration();
            auto chunk_size = config["chunk-size"].as<int>();
            auto mem_size_mb = config["mem-size"].as<int>();
            if (mem_size_mb <= 0) {
                std::cerr << "Error: --mem-size must be positive\n";
                return 1;
            }
            auto mem_size = (size_t)mem_size_mb * MB;
            auto copy = config.count("copy");
            s.start(chunk_size, copy, mem_size);
            stop_signal.wait().get();
            s.stop().get();
            return 0;
        });
    });
}
