// A small utility that large Seastar programs write for themselves: a retry
// with exponential backoff.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <algorithm>
#include <chrono>
#include <print>
#include <random>
#include <stdexcept>
#include <utility>

using namespace seastar;
using namespace std::chrono_literals;

// snippet: retry
// Calls f() until it succeeds, at most `attempts` times. Between tries it
// waits, a delay that starts at `first` and doubles each time, up to
// `max`, and of which a random part, so that clients that failed together
// don't retry together. An abort of `as` ends the wait immediately, with
// sleep_aborted; the last failure is rethrown.
template <typename Func>
future<> retry_with_backoff(Func f, int attempts, std::chrono::milliseconds first,
                            std::chrono::milliseconds max, abort_source& as) {
    static thread_local std::default_random_engine random{std::random_device{}()};
    auto delay = first;
    for (int attempt = 1; ; attempt++) {
        std::exception_ptr failure;
        try {
            co_await f();
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        if (attempt == attempts) {
            std::rethrow_exception(failure);
        }
        // Somewhere between half the delay and all of it.
        std::uniform_int_distribution<long> jitter(delay.count() / 2, delay.count());
        co_await sleep_abortable(std::chrono::milliseconds(jitter(random)), as);
        delay = std::min(delay * 2, max);
    }
}
// end snippet: retry

future<> demo_retry() {
    abort_source as;
    int calls = 0;
    co_await retry_with_backoff([&calls] () -> future<> {
        calls++;
        if (calls < 4) {
            std::println("retry: attempt {} failed", calls);
            throw std::runtime_error("not yet");
        }
        std::println("retry: attempt {} succeeded", calls);
        co_return;
    }, 10, 10ms, 100ms, as);
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        co_await demo_retry();
    });
}
