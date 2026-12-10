// A function with two callers, one of which forgot a check. The function
// finds the problem after a co_await, when the stack no longer shows which
// caller it was, but the tasks waiting for it do.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/on_internal_error.hh>
#include <seastar/core/sleep.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <chrono>
#include <cstdint>
#include <exception>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

static logger applog("app");

// snippet: callers
// Takes n from the balance. Every caller checks first that the balance is
// large enough, so a negative balance here is a bug.
future<> withdraw(int64_t& balance, int64_t n) {
    co_await sleep(1ms);    // say, writing the withdrawal to disk
    balance -= n;
    if (balance < 0) {
        on_internal_error(applog,
                          fmt::format("negative balance {}", balance));
    }
}

future<> pay_rent(int64_t& balance) {
    if (balance >= 50) {
        co_await withdraw(balance, 50);
    }
}

future<> buy_coffee(int64_t& balance) {
    co_await withdraw(balance, 5);    // forgot to check the balance
}

future<> month(int64_t& balance) {
    co_await pay_rent(balance);
    co_await buy_coffee(balance);
}
// end snippet: callers

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] -> future<> {
        int64_t balance = 52;
        try {
            co_await month(balance);
        } catch (std::runtime_error&) {
            std::println("the month failed");
        }
    });
}
