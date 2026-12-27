# Lessons from large Seastar code bases {#sol:lessons-from-large-code-bases}

## Exercise 1

```{.cpp source="examples/solutions/lessons-from-large-code-bases-ex1.cc"}
// Exercise 1 of "Lessons from large Seastar code bases": a retry with
// backoff that gives up at a deadline, rather than after a number of
// attempts.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <algorithm>
#include <chrono>
#include <print>
#include <random>
#include <stdexcept>

using namespace seastar;
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

// Calls f() until it succeeds. Between tries it waits, a delay that starts
// at `first` and doubles each time, up to `max`, and of which a random
// part. It gives up, rethrowing the last failure, when the next wait would
// end at or after `deadline`: sleeping only to fail would waste the time.
template <typename Func>
future<> retry_with_backoff(Func f, clock_type::time_point deadline,
                            std::chrono::milliseconds first,
                            std::chrono::milliseconds max, abort_source& as) {
    static thread_local std::default_random_engine random{std::random_device{}()};
    auto delay = first;
    for (;;) {
        std::exception_ptr failure;
        try {
            co_await f();
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        std::uniform_int_distribution<long> jitter(delay.count() / 2, delay.count());
        auto wait = std::chrono::milliseconds(jitter(random));
        if (clock_type::now() + wait >= deadline) {
            std::rethrow_exception(failure);
        }
        co_await sleep_abortable(wait, as);
        delay = std::min(delay * 2, max);
    }
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        abort_source as;
        int calls = 0;
        // Fails twice, then succeeds.
        co_await retry_with_backoff([&calls] () -> future<> {
            if (++calls < 3) {
                throw std::runtime_error("not yet");
            }
            co_return;
        }, clock_type::now() + 1s, 10ms, 100ms, as);
        std::println("succeeded at attempt {}", calls);

        // Always fails: gives up before the deadline, 200 ms away.
        calls = 0;
        auto start = clock_type::now();
        try {
            co_await retry_with_backoff([&calls] () -> future<> {
                calls++;
                throw std::runtime_error("never");
            }, start + 200ms, 10ms, 100ms, as);
        } catch (const std::runtime_error& e) {
            auto ms = std::chrono::duration<double, std::milli>(clock_type::now() - start).count();
            std::println("gave up after {} attempts, {:.0f} ms: {}", calls, ms, e.what());
        }
    });
}
```

It printed, in one run:

```
succeeded at attempt 3
gave up after 6 attempts, 166 ms: never
```

The number of attempts and the time vary from run to run, since the
waits are random, but the retry always gave up before the deadline, 200
milliseconds away: after the fifth or sixth failure, the next wait,
which by then is 40 to 100 milliseconds, would have ended after it.

What the deadline doesn't bound is the call itself: `f()` may take
longer than what is left of the deadline, and the retry only finds out
when it returns. To bound that too, give `f()` the deadline, for example
by waiting for it with `with_timeout()` ([chapter](#ch:time)), if it's
harmless to abandon, or better, by passing the deadline to the request
itself, so that the other server stops working on it too. This is what
Redpanda's `retry_chain_node` is for: the work done under a retry gets a
node whose deadline is no later than the retry's.

## Exercise 2

```{.cpp source="examples/solutions/lessons-from-large-code-bases-ex2.cc"}
// Exercise 2 of "Lessons from large Seastar code bases": a lock of every
// shard. Taken in parallel, two callers can deadlock; taken on shard 0
// first, they can't.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/sleep.hh>
#include <algorithm>
#include <chrono>
#include <print>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;

struct shard_lock {
    semaphore sem{1};
    future<> stop() { return make_ready_future<>(); }
};

// Takes this shard's lock, or gives up after half a second, so that a
// deadlock ends. To reproduce the deadlock every time, a caller can be
// made slow to take one shard's lock: its request is delayed by 20 ms, as
// a busy shard or a reordered message would delay it.
future<bool> take(shard_lock& l, shard_id late_shard) {
    if (this_shard_id() == late_shard) {
        co_await sleep(20ms);
    }
    try {
        co_await l.sem.wait(semaphore::clock::now() + 500ms, 1);
        co_return true;
    } catch (semaphore_timed_out&) {
        co_return false;
    }
}

// Releases the locks that `held` says this caller got.
future<> release(sharded<shard_lock>& locks, std::vector<bool> held) {
    co_await locks.invoke_on_all([held] (shard_lock& l) {
        if (held[this_shard_id()]) {
            l.sem.signal(1);
        }
    });
}

// Every shard's lock at the same time: which of them this caller got.
future<std::vector<bool>> lock_all_in_parallel(sharded<shard_lock>& locks, shard_id late_shard) {
    return locks.map([late_shard] (shard_lock& l) {
        return take(l, late_shard);
    });
}

// Shard 0's lock first, then the others: a caller that has shard 0's has
// no competitor for the rest.
future<std::vector<bool>> lock_all_shard_0_first(sharded<shard_lock>& locks, shard_id late_shard) {
    bool first = co_await locks.invoke_on(0, [late_shard] (shard_lock& l) {
        return take(l, late_shard);
    });
    if (!first) {
        co_return std::vector<bool>(this_smp_shard_count(), false);
    }
    co_return co_await locks.map([late_shard] (shard_lock& l) {
        return this_shard_id() == 0 ? make_ready_future<bool>(true) : take(l, late_shard);
    });
}

// Locks every shard, holds the locks briefly, and says how many it got.
template <typename LockAll>
future<long> lock_hold_release(sharded<shard_lock>& locks, LockAll lock_all, shard_id late_shard) {
    auto held = co_await lock_all(locks, late_shard);
    co_await sleep(10ms);
    co_await release(locks, held);
    co_return std::ranges::count(held, true);
}

// Two concurrent callers: a is late to take shard 1's lock, and b shard 0's.
template <typename LockAll>
future<> race(sharded<shard_lock>& locks, LockAll lock_all, const char* name) {
    auto a = lock_hold_release(locks, lock_all, 1);
    auto b = lock_hold_release(locks, lock_all, 0);
    long got_a = co_await std::move(a);
    long got_b = co_await std::move(b);
    auto n = this_smp_shard_count();
    std::println("{}: a got {} of {} locks, b got {} of {}{}", name, got_a, n, got_b, n,
                 got_a < long(n) && got_b < long(n) ? ": a deadlock" : "");
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        sharded<shard_lock> locks;
        co_await locks.start();
        co_await race(locks, lock_all_in_parallel, "in parallel");
        co_await race(locks, lock_all_shard_0_first, "shard 0 first");
        co_await locks.stop();
    });
}
```

It printed, with 2 shards and with 4:

```
in parallel: a got 1 of 2 locks, b got 1 of 2: a deadlock
shard 0 first: a got 2 of 2 locks, b got 2 of 2
in parallel: a got 3 of 4 locks, b got 1 of 4: a deadlock
shard 0 first: a got 4 of 4 locks, b got 4 of 4
```

In parallel, `a` took shard 0's lock immediately, and `b` shard 1's, since
each was delayed only on the other shard; 20 milliseconds later, each
waited for the lock that the other held, until the waits timed out.
(With 4 shards, `a` also got shards 2 and 3, since its messages to them
were sent before `b`'s.) With shard 0 first, `b`, delayed there, found `a`
holding shard 0's lock, and waited for it, without holding anything; `a`
then got shard 1's lock, 20 milliseconds late but uncontested, held all
of them for 10 milliseconds, and released them, and then `b` got them
all.

`take()` is a coroutine with parameters, not a lambda with captures,
since the lambda given to `map()` is a temporary that is destroyed as
soon as it returns the future, and a coroutine lambda's captures may be
destroyed with it, while the coroutine still runs ([chapter](#ch:object-lifetime)).
