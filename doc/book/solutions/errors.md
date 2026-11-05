# Errors {#sol:errors}

## Exercise 1

Here is `kinds.cc` with `broken()` replaced by its body, inline:

```{.cpp source="examples/solutions/errors-ex1.cc"}
// Chapter 11, exercise 1: kinds.cc, with broken() replaced by its body,
// inline.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/sleep.hh>
#include <seastar/coroutine/as_future.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <string_view>

using namespace seastar;
using namespace std::chrono_literals;

// Tells what kind of failure an exception is, by its base class.
std::string_view kind(std::exception_ptr e) {
    try {
        std::rethrow_exception(e);
    } catch (timed_out_error&) {
        return "a timeout";
    } catch (abort_requested_exception&) {
        return "an abort";
    } catch (...) {
        return "something else";
    }
}

// Waits for f, and if it failed, says what kind of failure it was.
future<> report(std::string_view what, future<> f) {
    auto result = co_await coroutine::as_future(std::move(f));
    if (result.failed()) {
        auto e = result.get_exception();
        fmt::print("{}: {}: {}\n", what, kind(e), formattable(e));
    }
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        // snippet: main
        semaphore sem(0);
        co_await report("semaphore wait",
                        get_units(sem, 1, 1ms).discard_result());
        condition_variable cv;
        co_await report("condition wait", cv.wait(1ms));
        abort_source as;
        as.request_abort();
        co_await report("sleep", sleep_abortable(1s, as));
        co_await report("semaphore wait",
                        get_units(sem, 1, as).discard_result());
        gate g;
        co_await g.close();
        co_await report("gate", futurize_invoke([&g] {
            return with_gate(g, [] {});
        }));
        co_await report("promise", promise<>().get_future());
        // end snippet: main
        // snippet: nested
        auto inner = std::make_exception_ptr(
            std::runtime_error("disk error"));
        auto outer = std::make_exception_ptr(
            std::runtime_error("network error"));
        fmt::print("{}\n", formattable(
            std::make_exception_ptr(nested_exception(inner, outer))));
        // end snippet: nested
    });
}
```

It printed its first five lines, the ones before the promise, and then
hung, doing nothing. `kill -INT`, the signal that Ctrl-C sends, didn't
stop it, nor did `kill`; only `kill -KILL` did.

`broken()` worked because its promise was a local variable, destroyed
when `broken()` returned, before anyone waited for the future: a promise
destroyed without a value breaks its future, which then fails with
`broken_promise`. Inline, `promise<>()` is a temporary, and a temporary
is destroyed at the end of the *full expression* that created it, which
here is the whole statement `co_await report("promise",
promise<>().get_future());`, including the `co_await`. So the promise
lives until `report()` is done, `report()` waits for the promise's
future, and nothing will ever fulfill the promise, or destroy it. The
coroutine waits forever, and the program with it.

Ctrl-C doesn't help, for the reason that [chapter](#ch:clean-shutdown)
explains: `app_template` installs handlers for `SIGINT` and `SIGTERM`,
which start an orderly shutdown, and the shutdown first waits for the
function given to `run()` to finish, which it never does. A program
whose main function can hang must handle the signals itself, and make
whatever it waits for stop.

## Exercise 2

`overload.cc`, with clients that wait up to 10 milliseconds, and ten
times as many of them:

```{.cpp source="examples/solutions/errors-ex2.cc"}
// Chapter 11, exercise 2: overload.cc, with clients that wait up to 10
// milliseconds instead of 1, and ten times as many of them.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/sleep.hh>
#include <seastar/coroutine/as_future.hh>
#include <chrono>
#include <cstdint>
#include <print>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;

struct counts {
    uint64_t served = 0;
    uint64_t timed_out = 0;
    bool done = false;
};

// The work of serving a request: 10 microseconds of CPU.
void serve() {
    auto end = std::chrono::steady_clock::now() + 10us;
    while (std::chrono::steady_clock::now() < end) {
    }
}

future<> client_with_exceptions(semaphore& admission, counts& c) {
    while (!c.done) {
        try {
            auto units = co_await get_units(admission, 1, 10ms);
            serve();
            c.served++;
        } catch (semaphore_timed_out&) {
            c.timed_out++;
        }
    }
}

future<> client_without_exceptions(semaphore& admission, counts& c) {
    while (!c.done) {
        auto f = co_await coroutine::as_future(
            get_units(admission, 1, 10ms));
        if (f.failed()) {
            f.ignore_ready_future();
            c.timed_out++;
            continue;
        }
        auto units = f.get();
        serve();
        c.served++;
    }
}

template <typename Client>
future<> run(const char* name, int clients, Client client) {
    semaphore admission(1);
    counts c;
    std::vector<future<>> running;
    for (int i = 0; i < clients; i++) {
        running.push_back(client(admission, c));
    }
    co_await sleep(2s);
    c.done = true;
    for (auto& f : running) {
        co_await std::move(f);
    }
    std::println("{:5} clients, {:18}: {:7} served/s, {:8} timed out/s",
        clients, name, c.served / 2, c.timed_out / 2);
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        for (int clients : {500, 1000, 2000, 5000, 10000, 20000}) {
            co_await run("with exceptions", clients,
                         client_with_exceptions);
            co_await run("without exceptions", clients,
                         client_without_exceptions);
        }
    });
}
```

The prediction: the limit is the rate of timeouts. Requests are served
one at a time, each in 10 microseconds, so with *n* clients waiting, a
client waits about *n* × 10 microseconds for its turn. With a timeout
of 1 millisecond, the waits start timing out at about 100 clients; with
10 milliseconds, at about 1,000. Beyond that, a client that times out
retries immediately, so the clients time out about *n* divided by the
timeout times a second: ten times the timeout, and ten times the
clients, give the same rate of timeouts. So the results should be the
chapter's, at ten times as many clients.

They are. The best of three runs, pinned to one core, next to the
chapter's table for a timeout of 1 millisecond:

| Clients (10 ms) | Served a second, with / without exceptions | Clients (1 ms) | Served a second, with / without exceptions |
|---|---|---|---|
| 500 | 98,800 / 98,800 | 50 | 98,400 / 98,300 |
| 1,000 | 89,900 / 90,700 | 100 | 89,500 / 90,200 |
| 2,000 | 80,200 / 88,200 | 200 | 81,200 / 87,900 |
| 10,000 | 886 / 70,900 | 1,000 | 1,380 / 71,600 |
| 20,000 | 449 / 53,000 | 2,000 | 464 / 55,500 |

(and 5,000 clients, between the chapter's 500 and 1,000, served 39,500
a second with exceptions, and 81,800 without.) With
exceptions, the timeouts again leveled off at about 600,000 a second,
which is all the shard can throw and catch.

A longer timeout moves the collapse further out, to ten times as many
clients, but doesn't prevent it: it changes how many clients it takes to
time out at a given rate, not what a timeout costs, or how many requests
the server can serve. And it has a price of its own: each client that
can't be served waits ten times as long before it learns so. The real
cures are the chapter's: make failures cheap, without exceptions, and
don't let clients retry immediately, without limit.

## Exercise 3

`kind()`, with `std::exception_ptr_cast`:

```{.cpp source="examples/solutions/errors-ex3.cc"}
// Chapter 11, exercise 3: kinds.cc, with kind() written with C++26's
// std::exception_ptr_cast, which doesn't rethrow. With an older standard
// library, it uses the chapter's kind(), which rethrows.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/sleep.hh>
#include <seastar/coroutine/as_future.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <string_view>

using namespace seastar;
using namespace std::chrono_literals;

// Tells what kind of failure an exception is, by its base class.
#if __cpp_lib_exception_ptr_cast
std::string_view kind(std::exception_ptr e) {
    if (std::exception_ptr_cast<timed_out_error>(e)) {
        return "a timeout";
    }
    if (std::exception_ptr_cast<abort_requested_exception>(e)) {
        return "an abort";
    }
    return "something else";
}
#else
std::string_view kind(std::exception_ptr e) {
    try {
        std::rethrow_exception(e);
    } catch (timed_out_error&) {
        return "a timeout";
    } catch (abort_requested_exception&) {
        return "an abort";
    } catch (...) {
        return "something else";
    }
}
#endif

// Waits for f, and if it failed, says what kind of failure it was.
future<> report(std::string_view what, future<> f) {
    auto result = co_await coroutine::as_future(std::move(f));
    if (result.failed()) {
        auto e = result.get_exception();
        fmt::print("{}: {}: {}\n", what, kind(e), formattable(e));
    }
}

// Returns the future of a promise that it destroys, unkept.
future<> broken() {
    promise<> p;
    return p.get_future();
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        // snippet: main
        semaphore sem(0);
        co_await report("semaphore wait",
                        get_units(sem, 1, 1ms).discard_result());
        condition_variable cv;
        co_await report("condition wait", cv.wait(1ms));
        abort_source as;
        as.request_abort();
        co_await report("sleep", sleep_abortable(1s, as));
        co_await report("semaphore wait",
                        get_units(sem, 1, as).discard_result());
        gate g;
        co_await g.close();
        co_await report("gate", futurize_invoke([&g] {
            return with_gate(g, [] {});
        }));
        co_await report("promise", broken());
        // end snippet: main
        // snippet: nested
        auto inner = std::make_exception_ptr(
            std::runtime_error("disk error"));
        auto outer = std::make_exception_ptr(
            std::runtime_error("network error"));
        fmt::print("{}\n", formattable(
            std::make_exception_ptr(nested_exception(inner, outer))));
        // end snippet: nested
    });
}
```

Built with GCC 16 and `-std=c++26`, which has `std::exception_ptr_cast`
(`__cpp_lib_exception_ptr_cast` is 202506), it printed exactly the
lines that the chapter's `kinds.cc` does, with `semaphore wait: a
timeout: seastar::semaphore_timed_out (Semaphore timedout)` first. So
yes: `std::exception_ptr_cast<timed_out_error>()` returns a pointer for a
`semaphore_timed_out`, because, like a `catch` clause, it matches an
exception of the given class or of any class derived from it. It differs
from the `catch` version only in how: it looks at the exception where it
is, without throwing it again, and so without the cost of a throw. The
`#else` branch keeps the program working with an older standard library,
with the chapter's version, which prints the same.

## Exercise 4

`internal.cc`, with `set_abort_on_internal_error(true)` before the
withdrawal:

```{.cpp source="examples/solutions/errors-ex4.cc"}
// Chapter 11, exercise 4: internal.cc, which asks on_internal_error() to
// abort the program, instead of throwing.
#include <seastar/core/app-template.hh>
#include <seastar/core/on_internal_error.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <cstdint>
#include <exception>
#include <print>

using namespace seastar;

static logger applog("app");

// Takes n from the balance. Every caller checks first that the balance is
// large enough, so a negative balance here is a bug.
void withdraw(int64_t& balance, int64_t n) {
    balance -= n;
    if (balance < 0) {
        on_internal_error(applog, fmt::format(
            "negative balance {} after withdrawing {}", balance, n));
    }
}

// Like assert(), but checked in every build mode, and reported as an
// internal error: logged with a backtrace, failing only the operation that
// found the bug.
#define CHECK(x)                                                      \
    do {                                                              \
        if (!(x)) [[unlikely]] {                                      \
            on_internal_error(applog, "check failed: " #x);           \
        }                                                             \
    } while (0)

void deposit(int64_t& balance, int64_t n) {
    CHECK(n > 0);
    balance += n;
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] {
        // snippet: main
        int64_t balance = 100;
        set_abort_on_internal_error(true);
        try {
            withdraw(balance, 150);    // a caller that forgot to check
        } catch (std::runtime_error&) {
            std::println("the withdrawal failed, and the program goes on");
        }
        // end snippet: main
        try {
            deposit(balance, -5);
        } catch (std::runtime_error&) {
            std::println("the deposit failed");
        }
        return make_ready_future<>();
    });
}
```

It logged the internal error, as before:

```
ERROR ... [shard 0:main] app - negative balance -50 after withdrawing 150, at: 0x585de8 ...
Aborting on shard 0, in scheduling group main. Backtrace: ...
```

and then aborted, with exit status 134, which is 128 plus `SIGABRT`'s
number, 6. It didn't print `the withdrawal failed, and the program goes
on`, nor anything about the deposit: `on_internal_error()` didn't
throw, it ended the program.

Aborting is what you want where finding the bug matters more than
staying up: in tests, and in debug builds, where an abort stops the
program at the bug, with a core dump of everything as it was, and a
test that passes despite an internal error is a test that lies.
ScyllaDB's test runner, for example, starts its servers with internal
errors set to abort. It's what
you don't want in production, which is why throwing is the default: an
internal error found in one request should fail that request, and be
logged, while the server goes on serving everyone else. In between, a
production deployment might abort on purpose for a while, to collect a
core dump of a bug that can't be reproduced otherwise.

## Exercise 5

`internal.cc`, printing the exception's `what()`:

```{.cpp source="examples/solutions/errors-ex5.cc"}
// Chapter 11, exercise 5: internal.cc, printing the exception's what(),
// which ends with a backtrace.
#include <seastar/core/app-template.hh>
#include <seastar/core/on_internal_error.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <cstdint>
#include <exception>
#include <print>

using namespace seastar;

static logger applog("app");

// Takes n from the balance. Every caller checks first that the balance is
// large enough, so a negative balance here is a bug.
void withdraw(int64_t& balance, int64_t n) {
    balance -= n;
    if (balance < 0) {
        on_internal_error(applog, fmt::format(
            "negative balance {} after withdrawing {}", balance, n));
    }
}

// Like assert(), but checked in every build mode, and reported as an
// internal error: logged with a backtrace, failing only the operation that
// found the bug.
#define CHECK(x)                                                      \
    do {                                                              \
        if (!(x)) [[unlikely]] {                                      \
            on_internal_error(applog, "check failed: " #x);           \
        }                                                             \
    } while (0)

void deposit(int64_t& balance, int64_t n) {
    CHECK(n > 0);
    balance += n;
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] {
        // snippet: main
        int64_t balance = 100;
        try {
            withdraw(balance, 150);    // a caller that forgot to check
        } catch (std::runtime_error& e) {
            std::println("the withdrawal failed: {}", e.what());
        }
        // end snippet: main
        try {
            deposit(balance, -5);
        } catch (std::runtime_error&) {
            std::println("the deposit failed");
        }
        return make_ready_future<>();
    });
}
```

It printed

```
the withdrawal failed: negative balance -50 after withdrawing 150 Backtrace: 0x585f68 0x586826 ...
```

The message that `on_internal_error()` throws ends with the backtrace
of where it was called. Built with `-g`, and its addresses given to
`seastar-addr2line -e errors-ex5`, the backtrace decodes to Seastar's
own functions that make the exception, and then:

```
seastar::on_internal_error(seastar::logger&, std::basic_string_view<char, std::char_traits<char>>) at src/core/on_internal_error.cc:59
withdraw(long&, long) at examples/solutions/errors-ex5.cc:20
 (inlined by) operator() at examples/solutions/errors-ex5.cc:46
...
```

It points to `withdraw()`, at line 20, the call of
`on_internal_error()`, and inlined into it, to line 46 of `main()`'s
lambda, the call `withdraw(balance, 150)`, the caller that forgot to
check. That's the point of putting the backtrace in the exception: a
`catch` far from the bug, which only logs `what()`, still tells where
the bug was found, and how the program got there. The backtrace is
taken when the exception is made, so it shows the stack of the code that
detected the problem, not of the code that caught it.
