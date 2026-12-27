# Object lifetime in asynchronous code {#sol:object-lifetime}

## Exercise 1

Here is `sharing.cc` without the line `auto self = shared_from_this();`:

```{.cpp source="examples/solutions/object-lifetime-ex1.cc"}
// Chapter 8, exercise 1: sharing.cc without the line that takes a pointer
// from shared_from_this(), so keepalive() doesn't keep its session alive.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/sstring.hh>
#include <seastar/core/weak_ptr.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

class session : public enable_lw_shared_from_this<session>,
                public weakly_referencable<session> {
    sstring _name;
    bool _closed = false;
public:
    explicit session(sstring name) : _name(std::move(name)) {}
    ~session() { std::println("{}: destroyed", _name); }
    void close() { _closed = true; }

    // Runs in the background, until the session is closed.
    future<> keepalive() {
        while (!_closed) {
            std::println("{}: still here", _name);
            co_await sleep(10ms);
        }
        std::println("{}: keepalive done", _name);
    }
};

future<> use_session() {
    auto s = make_lw_shared<session>("s1");
    weak_ptr<session> watch = s->weak_from_this();
    (void)s->keepalive();               // runs in the background
    co_await sleep(25ms);
    s->close();
    s = nullptr;                        // the owner lets go
    std::println("owner let go; the session {}",
                 watch ? "still exists" : "is gone");
    co_await sleep(20ms);
    std::println("later, the session {}",
                 watch ? "still exists" : "is gone");
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] {
        return use_session();
    });
}
```

Built normally, it printed:

```
s1: still here
s1: still here
s1: still here
s1: destroyed
owner let go; the session is gone
s1: keepalive done
later, the session is gone
```

and exited with status 0. The session is now destroyed as soon as the
owner sets its pointer to `nullptr`, since that was the only pointer to
it: `s1: destroyed` comes first, and the weak pointer is already null when
`use_session()` tests it. `keepalive()` is still asleep then, and its
frame holds only `this`, a plain pointer to the destroyed session. When
it wakes up, five milliseconds later, it reads `_closed`, and then
`_name`, from freed memory, and prints `s1: keepalive done`, a line about
a session that no longer exists. That it printed the right name, and
found `_closed` true, is luck: nothing had reused the memory yet.

Built against a `debug`-mode Seastar, the program stopped at that
moment, with exit status 1:

```
==175792==ERROR: AddressSanitizer: heap-use-after-free on address ...
    #0 ... in keepalive .../object-lifetime-ex1.cc:26
...
freed by thread T0 here:
    ...
    #6 ... in use_session .../object-lifetime-ex1.cc:40
...
previously allocated by thread T0 here:
    ...
    #3 ... in use_session .../object-lifetime-ex1.cc:35
```

Line 26 is `while (!_closed) {`, the first use of the session after
`keepalive()` woke up; the session was freed by line 40, `s = nullptr;`,
and allocated by line 35, `make_lw_shared<session>("s1")`. So
AddressSanitizer names the three places that tell the whole story: who
used the object, who destroyed it, and who made it. (The line numbers
appear only when the program is compiled with `-g`, so that the report
can name the lines; without it, the report names only the functions.)

## Exercise 2

A lambda coroutine with `[&app]`, which reads an option after sleeping:

```{.cpp source="examples/solutions/object-lifetime-ex2.cc"}
// Chapter 8, exercise 2: a lambda coroutine given to app_template::run(),
// which captures app by reference, and uses it after its first co_await.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [&app] () -> future<> {
        co_await sleep(10ms);
        auto smp = app.configuration()["smp"].as<unsigned>();
        std::println("smp count: {}", smp);
    });
}
```

Built normally, it crashed, with a segmentation fault in Boost's
`program_options` library, and exit status 139. Built against a
`debug`-mode Seastar, it stopped with a "heap-use-after-free", at line
16, which reads `app.configuration()`, in memory freed by
`app_template::run()`'s code.

`app` itself is fine: it's a local variable of `main()`, and lives until
the program ends. What was freed is the lambda object, which holds the
capture, and a reference capture is stored in the lambda object, as a
pointer to `app`. As the chapter's table showed, `app_template::run()`
frees the function it was given as soon as the coroutine first
suspends, at the `co_await sleep(10ms)`. After that, the coroutine reads
the pointer to `app` from the freed lambda object, and in a `release`
build, whatever was written there since was used as `app`'s address, so
`configuration()` ran on garbage. A reference capture is safe only if
both the object it refers to *and the lambda that holds it* outlive the
coroutine; capturing by reference avoids copying the object, but not the
Fiasco.

With `this auto`, the one change:

```{.cpp source="examples/solutions/object-lifetime-ex2-fixed.cc"}
// Chapter 8, exercise 2: a lambda coroutine given to app_template::run(),
// with "this auto", which moves the lambda into the coroutine's frame.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        co_await sleep(10ms);
        auto smp = app.configuration()["smp"].as<unsigned>();
        std::println("smp count: {}", smp);
    });
}
```

the program printed `smp count: 1` in both builds, and AddressSanitizer
was silent. The lambda object, with its pointer to `app`, is now moved
into the coroutine's frame when it's called, and lives as long as the
coroutine.

## Exercise 3

Here is `ptr-cost.cc`, with `use()` an ordinary function:

```{.cpp source="examples/solutions/object-lifetime-ex3.cc"}
// Chapter 8, exercise 3: ptr-cost.cc, with use() an ordinary function,
// which the compiler can inline, and see that it does nothing with its
// pointer. Run with --variant raw, lw, seastar, std or std-shared.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/smp.hh>
#include <seastar/coroutine/maybe_yield.hh>
#include <chrono>
#include <cstdint>
#include <memory>
#include <print>
#include <string>

using namespace seastar;
namespace bpo = boost::program_options;

// Takes a pointer by value, and does nothing with it.
template <typename Ptr>
void use(Ptr p) {
}

template <typename Ptr>
future<> pass_many(Ptr a, uint64_t calls) {
    for (uint64_t i = 0; i < calls; i++) {
        use(a);
        if (i % 1000 == 0) {
            co_await coroutine::maybe_yield();
        }
    }
}

// The object whose pointer every shard passes, in the std-shared variant.
std::shared_ptr<int> shared_a;

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("variant", bpo::value<std::string>()->default_value("lw"),
         "raw, lw, seastar, std or std-shared")
        ("calls", bpo::value<uint64_t>()->default_value(100'000'000),
         "calls on each shard");
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        auto variant = app.configuration()["variant"].as<std::string>();
        auto calls = app.configuration()["calls"].as<uint64_t>();
        shared_a = std::make_shared<int>(1);
        auto start = std::chrono::steady_clock::now();
        co_await smp::invoke_on_all([&] () -> future<> {
            if (variant == "raw") {
                int x = 1;
                co_await pass_many(&x, calls);
            } else if (variant == "lw") {
                co_await pass_many(make_lw_shared<int>(1), calls);
            } else if (variant == "seastar") {
                co_await pass_many(seastar::make_shared<int>(1), calls);
            } else if (variant == "std") {
                co_await pass_many(std::make_shared<int>(1), calls);
            } else if (variant == "std-shared") {
                co_await pass_many(shared_a, calls);
            } else {
                throw std::invalid_argument("unknown --variant");
            }
        });
        std::chrono::duration<double> secs =
            std::chrono::steady_clock::now() - start;
        std::println("{} shards, {}: {:.2f} ns per call",
                     this_smp_shard_count(), variant,
                     secs.count() * 1e9 / calls);
        shared_a.reset();
    });
}
```

The best of five runs, on one shard, on CPU 0, against the chapter's
table, which `ptr-cost.cc` measured with GCC:

| Pointer | With `noinline` and `asm` (GCC) | Without (GCC) | Without (Clang) |
|---|---|---|---|
| `int*` | 0.66 ns | 0.36 ns | 0.64 ns |
| `seastar::lw_shared_ptr<int>` | 1.18 ns | 0.44 ns | 0.47 ns |
| `seastar::shared_ptr<int>` | 1.17 ns | 0.49 ns | 0.45 ns |
| `std::shared_ptr<int>` | 13.57 ns | 13.64 ns | 14.76 ns |

Without them, Seastar's pointers cost as little as the plain pointer:
the differences among the first three rows, with each compiler, are in
the code of the loop, not in the pointers, and are a few tenths of a
nanosecond either way. `std::shared_ptr` costs what it did.

The compiler inlined `use()`, and then saw what a call does with an
`lw_shared_ptr`: increment the count, then decrement it, with nothing in
between that reads it. Those are ordinary instructions on ordinary
memory, so the compiler may combine them, and the two cancel out; the
disassembly of GCC's loop for both Seastar pointers has no instruction
that touches the count at all. `std::shared_ptr`'s loop still has its
atomic instruction, `lock xadd`, and its call to the function that
releases a reference. The rules of C++ would allow a compiler to merge
some atomic operations too, but GCC and Clang don't: an atomic operation
exists to be seen by other threads, and the compilers treat it as
something to do, not as arithmetic to simplify.

So the measurement without `noinline` and `asm` measures nothing but
the loop, for Seastar's pointers: a benchmark of something this small
has to stop the compiler from seeing that the work is useless, or it
measures the compiler's optimizer instead. But the result is also a
real advantage of Seastar's pointers, in real code: wherever the
compiler can see a copy and its destruction together, in an inlined
function that takes a pointer by value, for example, the count isn't
touched at all. With `std::shared_ptr`, the atomic operations stay,
whatever the compiler can see.

## Exercise 4

`make_lambda()` returns a lambda coroutine that captures a string of
100 characters, which is too long to be kept inside the `std::string`
object itself, so that it's in memory of its own, on the heap:

```{.cpp source="examples/solutions/object-lifetime-ex4.cc"}
// Chapter 8, exercise 4: does futurize_invoke() keep a lambda coroutine's
// captures alive? --variant statement awaits its future in the same
// statement; --variant later keeps the future, and awaits it later.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>
#include <string>

using namespace seastar;
using namespace std::chrono_literals;
namespace bpo = boost::program_options;

// Returns a lambda coroutine that captures a string, longer than fits in
// the string object itself, and uses it after waiting.
auto make_lambda() {
    return [s = std::string(100, 'x')] () -> future<size_t> {
        co_await sleep(10ms);
        co_return s.size();
    };
}

future<size_t> in_one_statement() {
    co_return co_await futurize_invoke(make_lambda());
}

future<size_t> awaited_later() {
    auto f = futurize_invoke(make_lambda());
    co_return co_await std::move(f);
}

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("variant", bpo::value<std::string>()->default_value("statement"),
         "statement or later");
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        auto variant = app.configuration()["variant"].as<std::string>();
        size_t size = co_await (variant == "later" ? awaited_later()
                                                   : in_one_statement());
        std::println("{}: the string has {} characters", variant, size);
    });
}
```

With `--variant statement`, it printed `statement: the string has 100
characters`, in both builds, and AddressSanitizer was silent. With
`--variant later`, a `release` build printed `later: the string has
140570033721368 characters`, and a `debug` build stopped:

```
==175856==ERROR: AddressSanitizer: stack-use-after-return on address ...
    #1 ... in operator() .../object-lifetime-ex4.cc:21
...
Address ... is located in stack of thread T0 at offset 136 in frame
    #0 ... in awaited_later .../object-lifetime-ex4.cc:29
```

Line 21 is `co_return s.size();`, after the lambda's coroutine woke up,
and the memory it read was in `awaited_later()`'s stack frame.

`futurize_invoke()` takes the function by reference, calls it, and
turns what it returns into a future, which here is a future already; it
doesn't keep the function. So the lambda object is the temporary that
`make_lambda()` returned, in the statement that calls
`futurize_invoke()`, and a temporary lives until the end of that
statement. In `in_one_statement()`, the statement ends only after the
`co_await` has waited for the lambda's coroutine, so the temporary
outlives it. In `awaited_later()`, the statement `auto f =
futurize_invoke(make_lambda());` ends immediately, and the temporary, with
`s`, is destroyed while the coroutine sleeps. (The compiler kept the
temporary on the stack, rather than in `awaited_later()`'s frame, since
it doesn't live across a `co_await`, which is why AddressSanitizer
reports a stack-use-after-return, not a heap-use-after-free.)

So the result depends on how `futurize_invoke()` is called, not on the
function: it behaves exactly like calling the lambda directly, the
table's two rows "a call awaited immediately" and "a call stored and awaited
later". That's the general rule for any function that calls its
argument without keeping it: it's as safe as the statement around it.
And `this auto` makes both variants safe, since the lambda is then moved
into the frame before the statement ends.
