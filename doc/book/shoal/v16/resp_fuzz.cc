// A fuzz test of Shoal's parser of requests (version 16). libFuzzer gives
// the program its main(), and calls LLVMFuzzerTestOneInput() with each
// input it makes up. The parser needs a reactor, which runs in a thread
// of its own.
#include "resp.hh"
#include <seastar/core/coroutine.hh>
#include <seastar/testing/test_runner.hh>
#include <seastar/util/memory-data-source.hh>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

logger shoal_log("shoal");

// What the parser found in an input: its requests, and the error that
// ended it, if one did.
struct parsed {
    std::vector<request> requests;
    std::string error;
    bool operator==(const parsed&) const = default;
};

// Parses the input, as it comes in these pieces.
future<parsed> parse(std::vector<std::string_view> pieces) {
    std::vector<temporary_buffer<char>> buffers;
    for (auto piece : pieces) {
        // An empty buffer would be the end of the stream.
        if (!piece.empty()) {
            buffers.emplace_back(piece.data(), piece.size());
        }
    }
    auto in = util::as_input_stream(std::move(buffers));
    // A megabyte for large arguments, so that larger ones are refused
    // rather than allocated.
    semaphore memory(1024 * 1024);
    request_reader reader(in, memory, memory.available_units());
    parsed result;
    try {
        while (auto req = co_await reader.read()) {
            result.requests.push_back(std::move(*req));
        }
    } catch (protocol_error& e) {
        result.error = e.what();
    }
    co_return result;
}

// snippet: fuzz-check
// The parser must find the same requests, and the same error, wherever
// the stream's buffers cut the input: in one buffer, and in buffers of 1
// to 8 bytes.
future<> check(std::string_view input) {
    auto whole = co_await parse({input});
    for (size_t size = 1; size <= 8; size++) {
        std::vector<std::string_view> pieces;
        for (size_t i = 0; i < input.size(); i += size) {
            pieces.push_back(input.substr(i, size));
        }
        if (co_await parse(pieces) != whole) {
            fmt::print(stderr, "different in buffers of {} bytes\n", size);
            std::abort();
        }
    }
}
// end snippet: fuzz-check

// snippet: fuzz-main
// libFuzzer looks for leaks while the reactor runs, and would report the
// queue through which other threads send work to the reactor: the queue
// keeps a tag in its pointers' high bits, so LeakSanitizer doesn't see them.
extern "C" const char* __lsan_default_suppressions() {
    return "leak:seastar::alien::message_queue\n";
}

// The signals of a crash, which libFuzzer handles: it saves the input
// that crashed the program.
constexpr int crash_signals[] = {SIGSEGV, SIGABRT, SIGILL, SIGFPE};

// Unblocks the crash signals in the calling thread.
void unblock_crash_signals() {
    sigset_t set;
    sigemptyset(&set);
    for (int sig : crash_signals) {
        sigaddset(&set, sig);
    }
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
}

// libFuzzer calls this once, before the first input. It starts the
// reactor, on one shard, in a thread of its own. The test runner blocks
// most signals, so that only the reactor handles them, and the reactor
// installs its own handlers of the crash signals, which print a
// backtrace. libFuzzer installs its handlers after this, but only where
// no other handler is installed: put back the handlers that were there
// before, and unblock the signals, in both threads.
extern "C" int LLVMFuzzerInitialize(int* argc, char*** argv) {
    struct sigaction saved[std::size(crash_signals)];
    for (size_t i = 0; i < std::size(crash_signals); i++) {
        sigaction(crash_signals[i], nullptr, &saved[i]);
    }
    static char* reactor_argv[] = {const_cast<char*>("resp_fuzz"),
                                   const_cast<char*>("-c1"), nullptr};
    testing::global_test_runner().start(2, reactor_argv);
    // The reactor starts with the first task given to it.
    testing::global_test_runner().run_sync([] {
        unblock_crash_signals();
        return make_ready_future();
    });
    unblock_crash_signals();
    for (size_t i = 0; i < std::size(crash_signals); i++) {
        sigaction(crash_signals[i], &saved[i], nullptr);
    }
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string_view input(reinterpret_cast<const char*>(data), size);
    // Run check() in the reactor, and wait for it.
    testing::global_test_runner().run_sync([input] {
        return check(input);
    });
    return 0;
}
// end snippet: fuzz-main
