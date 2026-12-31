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
 * Copyright (C) 2026 ScyllaDB
 */

// Tests the private socket that reactor threads use to talk to the system
// logger.  Each test stands up a system logger of its own: an AF_UNIX
// datagram socket that logger::do_log() is pointed at with
// internal::set_syslog_socket_path(), and which the test reads from when it
// chooses to.

#include <seastar/testing/test_case.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <seastar/util/defer.hh>
#include <seastar/util/log.hh>

#include <sys/socket.h>
#include <sys/syslog.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;

static logger test_log("syslog_test");

namespace {

// An AF_UNIX datagram socket standing in for /dev/log: it queues whatever the
// logger sends, and hands it to the test on demand.
class fake_system_logger {
    std::string _path;
    int _fd = -1;
public:
    fake_system_logger() {
        static unsigned seq = 0;
        // sockaddr_un::sun_path is short, so keep the name short too.
        _path = (std::filesystem::temp_directory_path()
                / fmt::format("sea-syslog-{}-{}", ::getpid(), seq++)).native();
        _fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        BOOST_REQUIRE_GE(_fd, 0);
        sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        BOOST_REQUIRE_LT(_path.size(), sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, _path.c_str(), _path.size() + 1);
        std::filesystem::remove(_path);
        BOOST_REQUIRE_EQUAL(::bind(_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
    }
    fake_system_logger(const fake_system_logger&) = delete;
    ~fake_system_logger() {
        stop();
    }
    // Goes away, as a system logger being restarted would.
    void stop() noexcept {
        if (_fd >= 0) {
            ::close(_fd);
            _fd = -1;
            std::filesystem::remove(_path);
        }
    }
    const std::string& path() const noexcept {
        return _path;
    }
    // The send buffer size of a socket that wasn't configured otherwise, such
    // as the logger's. No datagram can be larger.
    size_t default_sndbuf() const {
        int buf = 0;
        socklen_t buf_len = sizeof(buf);
        BOOST_REQUIRE_EQUAL(::getsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &buf, &buf_len), 0);
        return buf;
    }
    // Waits for messages and returns them, up to and including the first one
    // that ends with \p last. Gives up if no message arrives for a long while.
    // Doesn't use Boost.Test, so it can be called from any thread.
    std::vector<std::string> receive_until(std::string_view last) {
        std::vector<std::string> msgs;
        std::vector<char> buf(1u << 20);
        timeval timeout = { .tv_sec = 30, .tv_usec = 0 };
        ::setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        while (msgs.empty() || !msgs.back().ends_with(last)) {
            auto n = ::recv(_fd, buf.data(), buf.size(), 0);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            msgs.emplace_back(buf.data(), n);
        }
        return msgs;
    }
    // Returns every message queued so far. sendmsg() queues the message before
    // it returns, so everything logged before this call is already here.
    std::vector<std::string> drain() {
        std::vector<std::string> msgs;
        // Big enough for the largest datagram the send buffer can hold.
        std::vector<char> buf(1u << 20);
        while (true) {
            auto n = ::recv(_fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n < 0) {
                BOOST_REQUIRE_EQUAL(errno, EAGAIN);
                return msgs;
            }
            msgs.emplace_back(buf.data(), n);
        }
    }
};

// Sends log messages to \p logger, and nowhere else, for as long as it lives.
class syslog_only {
public:
    explicit syslog_only(const fake_system_logger& logger) {
        internal::set_syslog_socket_path(logger.path());
        seastar::logger::set_ostream_enabled(false);
        seastar::logger::set_syslog_enabled(true);
    }
    syslog_only(const syslog_only&) = delete;
    ~syslog_only() {
        seastar::logger::set_syslog_enabled(false);
        seastar::logger::set_ostream_enabled(true);
    }
};

// Matches an RFC 3164 record carrying \p body, as the system logger would see
// it: "<PRI>MMM dd hh:mm:ss tag[pid]: body".
void require_syslog_record(const std::string& msg, int priority, const std::string& body) {
    auto pattern = fmt::format("^<{}>[A-Z][a-z][a-z] [ 0-9][0-9] [0-9]{{2}}:[0-9]{{2}}:[0-9]{{2}} {}\\[{}\\]:{}$",
            priority, program_invocation_short_name, ::getpid(), body);
    BOOST_REQUIRE_MESSAGE(std::regex_match(msg, std::regex(pattern)),
            fmt::format("{} does not match {}", msg, pattern));
}

constexpr int info_priority = LOG_USER | LOG_INFO;
constexpr int warning_priority = LOG_USER | LOG_WARNING;

} // anonymous namespace

// A logged message reaches the system logger as a well-formed RFC 3164 record.
SEASTAR_TEST_CASE(test_syslog_message_format) {
    fake_system_logger syslog;
    auto only_syslog = syslog_only(syslog);

    test_log.info("hello");
    test_log.error("goodbye");

    auto msgs = syslog.drain();
    BOOST_REQUIRE_EQUAL(msgs.size(), 2u);
    require_syslog_record(msgs[0], info_priority, " \\[shard 0:[a-z]+\\] syslog_test - hello");
    require_syslog_record(msgs[1], LOG_USER | LOG_ERR, " \\[shard 0:[a-z]+\\] syslog_test - goodbye");
    return make_ready_future<>();
}

// A system logger that goes away and comes back gets a working connection
// again, without any help from the application, and learns how many messages
// it missed.
SEASTAR_TEST_CASE(test_syslog_reconnect) {
    auto syslog = std::make_unique<fake_system_logger>();
    auto only_syslog = syslog_only(*syslog);
    auto path = syslog->path();

    test_log.info("before");
    BOOST_REQUIRE_EQUAL(syslog->drain().size(), 1u);

    // The system logger restarts, losing whatever was logged while it was down.
    syslog->stop();
    test_log.info("during");
    test_log.info("still down");
    syslog = std::make_unique<fake_system_logger>();
    // Point the logger at the new socket. A real system logger would come back
    // at the same path; a test can't, because it doesn't own /dev/log.
    internal::set_syslog_socket_path(syslog->path());
    // Connecting is retried at a bounded rate, so give the socket time to come
    // back before expecting it to work.
    co_await sleep(1200ms);

    test_log.info("after");
    auto msgs = syslog->drain();
    BOOST_REQUIRE_EQUAL(msgs.size(), 2u);
    // The notice comes first, so that it precedes the messages that survived
    // the gap it describes.
    require_syslog_record(msgs[0], warning_priority,
            " \\[shard 0\\] syslog - 2 messages lost, could not deliver them to the system logger");
    require_syslog_record(msgs[1], info_priority, " \\[shard 0:[a-z]+\\] syslog_test - after");

    // Having reported the gap, we're back to reporting nothing.
    test_log.info("still here");
    msgs = syslog->drain();
    BOOST_REQUIRE_EQUAL(msgs.size(), 1u);
    require_syslog_record(msgs[0], info_priority, " \\[shard 0:[a-z]+\\] syslog_test - still here");
}

// A message too large for a single datagram is truncated rather than lost, and
// doesn't leave the socket unusable.
SEASTAR_TEST_CASE(test_syslog_oversized_message) {
    fake_system_logger syslog;
    auto only_syslog = syslog_only(syslog);

    test_log.info("{}", std::string(2 * syslog.default_sndbuf(), 'x'));
    auto msgs = syslog.drain();
    BOOST_REQUIRE_EQUAL(msgs.size(), 1u);
    BOOST_REQUIRE(msgs[0].ends_with("xxx..."));

    test_log.info("intact");
    msgs = syslog.drain();
    BOOST_REQUIRE_EQUAL(msgs.size(), 1u);
    require_syslog_record(msgs[0], info_priority, " \\[shard 0:[a-z]+\\] syslog_test - intact");
    return make_ready_future<>();
}

// A system logger that cannot keep up doesn't cause messages to be lost: the
// logger waits for it, and warns about having done so.
//
// Must be last: stalls that weren't reported yet, due to rate limiting, would
// show up as unexpected messages in the tests that follow.
SEASTAR_TEST_CASE(test_syslog_overload) {
    fake_system_logger syslog;
    auto only_syslog = syslog_only(syslog);

    std::vector<std::string> msgs;
    // The reactor thread will be blocked, so receive from another thread, and
    // start late so that the queue fills up.
    auto receiver = std::thread([&] {
        std::this_thread::sleep_for(200ms);
        msgs = syslog.receive_until("the end");
    });
    // Far more messages than fit in the send buffer, which limits how much a
    // single socket can queue even if net.unix.max_dgram_qlen is large.
    const unsigned count = syslog.default_sndbuf() / 100;
    for (unsigned i = 0; i < count; ++i) {
        test_log.info("message {}", i);
    }
    test_log.info("the end");
    receiver.join();

    unsigned next = 0;
    unsigned warnings = 0;
    for (auto& msg : msgs) {
        if (msg.find("system logger queue full") != std::string::npos) {
            ++warnings;
            require_syslog_record(msg, warning_priority,
                    " \\[shard 0\\] syslog - system logger queue full, reactor stalled [0-9]+ times for a total of [0-9]+ us; "
                    "consider increasing net\\.unix\\.max_dgram_qlen");
        } else if (next < count) {
            BOOST_REQUIRE_MESSAGE(msg.ends_with(fmt::format(" message {}", next)),
                    fmt::format("expected message {}, got {}", next, msg));
            ++next;
        }
    }
    BOOST_REQUIRE_EQUAL(next, count);
    BOOST_REQUIRE(!msgs.empty() && msgs.back().ends_with("the end"));
    BOOST_REQUIRE_GE(warnings, 1u);
    return make_ready_future<>();
}
