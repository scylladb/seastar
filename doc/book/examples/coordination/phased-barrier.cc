// A phased barrier waits for the operations that began before a point in
// time, while new operations go on: a gate per phase.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>
#include <string>
#include <utility>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;

// snippet: barrier
// Tracks operations, and waits for those that began before a point in
// time: start() begins an operation, which lasts as long as the holder
// that it returns, and advance_and_await() begins a new phase, and waits
// for the operations of the earlier ones, but not for those that begin
// after it.
class phased_barrier {
    lw_shared_ptr<gate> _gate = make_lw_shared<gate>();
public:
    gate::holder start() {
        return _gate->hold();
    }

    future<> advance_and_await() {
        auto earlier = std::exchange(_gate, make_lw_shared<gate>());
        co_await earlier->close();
    }
};
// end snippet: barrier

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        phased_barrier barrier;
        std::vector<std::string> log;
        auto operation = [&] (std::string name, std::chrono::milliseconds duration) -> future<> {
            auto holder = barrier.start();
            co_await sleep(duration);
            log.push_back(name);
        };
        auto a = operation("a ended", 20ms);
        co_await sleep(1ms);
        auto waited = barrier.advance_and_await().then([&log] {
            log.push_back("barrier passed");
        });
        // b begins after the barrier, and takes longer than a: the barrier
        // doesn't wait for it.
        auto b = operation("b ended", 40ms);
        co_await std::move(a);
        co_await std::move(waited);
        co_await std::move(b);
        std::println("{}", log);
    });
}
