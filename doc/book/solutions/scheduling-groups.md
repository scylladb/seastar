# Scheduling groups {#sol:scheduling-groups}

## Exercise 1

`"high"` and the supergroup have 1,000 shares each, so when all three
groups are busy, they divide the shard in half: 50% for `"high"`, and 50%
for the supergroup, which its groups divide by their shares, 500 to
250, so 33% for `"medium"` and 17% for `"low"`. When `"high"` is idle, the
supergroup has the shard to itself, and its groups divide all of it the
same way: 67% and 33%, as without the supergroup. The program:

```{.cpp source="examples/solutions/scheduling-groups-ex1.cc"}
// Exercise 1 of "Scheduling groups": cpu-shares.cc, with medium and low
// in a supergroup of 1,000 shares, and high alone. The supergroup competes
// with high for the shard, and its groups divide the supergroup's part.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/scheduling.hh>
#include <seastar/core/with_scheduling_group.hh>
#include <seastar/coroutine/maybe_yield.hh>
#include <seastar/coroutine/parallel_for_each.hh>
#include <fmt/format.h>
#include <chrono>
#include <cstdint>
#include <print>
#include <ranges>
#include <string_view>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;
using clk = std::chrono::steady_clock;

// A small piece of work: a few microseconds of computation.
uint64_t work(uint64_t x) {
    for (int i = 0; i < 5000; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
    }
    return x;
}

// Where the work's result goes. Nothing reads it, but the compiler
// can't know that, since another file could, so it must do the work.
uint64_t work_result;

// Does pieces of work until the time is up, and returns how many it did.
// maybe_yield() lets the reactor run other tasks, and other groups,
// whenever this one has run for a task quota.
future<uint64_t> spin(clk::time_point until) {
    uint64_t pieces = 0;
    uint64_t x = 1;
    while (clk::now() < until) {
        x = work(x);
        pieces++;
        co_await coroutine::maybe_yield();
    }
    work_result = x;       // so the compiler can't drop the work
    co_return pieces;
}

// Runs spin() in each of the groups, for the same second, and prints each
// group's part of all the pieces done.
future<> compete(std::string_view title,
                 std::vector<scheduling_group> groups) {
    auto until = clk::now() + 1s;
    std::vector<uint64_t> done(groups.size());
    co_await coroutine::parallel_for_each(
            std::views::iota(size_t(0), groups.size()),
            [&] (size_t i) -> future<> {
        done[i] = co_await with_scheduling_group(groups[i], spin, until);
    });
    uint64_t total = 0;
    for (auto n : done) {
        total += n;
    }
    std::string line;
    for (size_t i = 0; i < groups.size(); i++) {
        line += fmt::format("  {} {:.0f}%", groups[i].name(),
                            100.0 * done[i] / total);
    }
    std::println("{}:{}", title, line);
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        auto high = co_await create_scheduling_group("high", 1000);
        auto super = co_await create_scheduling_supergroup(1000);
        auto medium = co_await create_scheduling_group("medium", "med",
                                                       500, super);
        auto low = co_await create_scheduling_group("low", "low", 250,
                                                    super);
        co_await compete("all three busy", {high, medium, low});
        co_await compete("high idle", {medium, low});
        for (auto sg : {high, medium, low}) {
            co_await destroy_scheduling_group(sg);
        }
        co_await destroy_scheduling_supergroup(super);
    });
}
```

prints exactly that:

```
all three busy:  high 50%  medium 33%  low 17%
high idle:  medium 67%  low 33%
```

Without the supergroup, `"high"` got 57%: its 1,000 shares were weighed
against the 750 of the other two together. In the supergroup, `"medium"`
and `"low"` count as one, with the supergroup's 1,000 shares, however many
groups it has, and whatever their shares. That's what makes supergroups
useful: adding a group to one changes only how that supergroup's part is
divided, and not the others' parts.

## Exercise 2

```{.cpp source="examples/solutions/scheduling-groups-ex2.cc"}
// Exercise 2 of "Scheduling groups": a fiber in the background group waits
// on a shared_future, which a timer made in the default group sets. Which
// group runs the timer's function, and which resumes the waiter?
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/scheduling.hh>
#include <seastar/core/shared_future.hh>
#include <seastar/core/timer.hh>
#include <seastar/core/with_scheduling_group.hh>
#include <chrono>
#include <print>
#include <string_view>

using namespace seastar;
using namespace std::chrono_literals;

void show(std::string_view where) {
    std::println("{:<36} {}", where, current_scheduling_group().name());
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        auto bg = co_await create_scheduling_group("background", 200);
        shared_promise<> ready;
        // Made here, in the default group.
        timer<> t([&ready] {
            show("the timer's function:");
            ready.set_value();
        });
        co_await with_scheduling_group(bg, [&] (this auto) -> future<> {
            show("the waiter, before it waits:");
            t.arm(1ms);
            co_await ready.get_shared_future();
            show("the waiter, after it resumed:");
        });
        co_await destroy_scheduling_group(bg);
    });
}
```

prints:

```
the waiter, before it waits:         background
the timer's function:                main
the waiter, after it resumed:        background
```

The timer was made in the default group, so its function runs there,
although the waiter, in `"background"`, armed it. The function's
`set_value()` makes the waiter's future ready, which schedules the
waiter's coroutine to resume: its own task, created when the coroutine
started, in `"background"`. So the waiter resumes in its own group, as
the waiter of the chapter's semaphore did, the other way around. Waking
a fiber never moves it to the waker's group; it's the code that runs on
behalf of others, here the timer's function, whose group is decided by
where it was made.

## Exercise 3

The solution is a patch to Shoal version 11,
`examples/solutions/shoal-rewrite-shares.patch`, which adds the command.
`set_shares()` changes a group's shares only on the shard that calls it,
so the command calls it on every shard:

```{.cpp include="examples/solutions/shoal-rewrite-shares.patch" file="commands.cc" snippet="rewriteshares"}
```

We measured it as the chapter did: about 3 million keys, one shard, a
new rewrite as soon as the last one ended, and 32 clients sending `GET`s
(the best of three runs):

| Rewrite group's shares | `GET`s a second | Slowest 1% | Rewrites, each |
|---|--:|--:|--:|
| 10 | 121,344 | 1.02 ms | 2.3 s |
| 100 | 121,146 | 1.02 ms | 2.3 s |
| 1,000 | 120,722 | 1.02 ms | 2.3 s |

The shares made no difference, to the clients or to the rewrite. As the
chapter explains, these clients, each waiting for its reply before it
sends the next request, leave the default group idle for moments, and
the rewrite runs then, whatever its shares, for a whole task quota. With
clients that send 16 requests at a time, the shares mattered a little:
10 shares gave 1,265,022 `GET`s a second, and 1.02 milliseconds at the
slowest 1%, and 1,000 shares 1,219,141 and 1.20 milliseconds.

So with this load, 100 is as good as any. Shares matter when both groups
have work at the same time, all the time, and that is what Shoal could
measure to choose by itself: Seastar's metric `scheduler_starvetime_ms`,
for each group, is the time it had work but waited for other groups. A
default group that starves, while the rewrite runs, says that the
rewrite's shares take time from clients; one that doesn't says that the
rewrite runs only when they're idle, and its shares could be higher,
for a shorter rewrite, at no cost to them. That's a backlog controller of
a different kind, driven by the clients' wait rather than by the work
that piles up.

## Exercise 4

The solution is a patch to Shoal version 11,
`examples/solutions/shoal-rewrite-cap.patch`. A cap is set for the
group, on all the shards together, so `main()` sets it once, after
creating the group:

```{.cpp include="examples/solutions/shoal-rewrite-cap.patch" file="main.cc" snippet="cap"}
```

With `--appendfsync always`, 32 clients and a new rewrite as soon as the
last one ended (the best of three runs):

| Rewrite | `SET`s a second | Slowest 5% | Slowest 1% |
|---|--:|--:|--:|
| None | 5,303 | 6.08 ms | 6.98 ms |
| In the rewrite group | 5,022 | 7.92 ms | 8.59 ms |
| In the rewrite group, capped at 100 MB/s | 5,025 | 7.83 ms | 8.05 ms |

The cap helped the slowest `SET`s a little more than the group alone:
with fewer of the rewrite's bytes in flight at any moment, the clients'
flushes, which wait for the disk, waited less. The rewrite took about as
long: it writes about 430 MB, which under this load took about 6.5
seconds, 66 MB a second on average, below the cap. On an idle server,
where the rewrite took 1.9 seconds, about 230 MB a second, the cap would
make it last at least 4.3.

Shares divide the disk when it's busy, and give the rewrite all of it
when it isn't, which makes the rewrite as short as it can be; a cap
limits the rewrite even on an idle disk, and makes it longer than it
needs to be. A cap is the better choice when what suffers from the
rewrite's bandwidth isn't in its scheduler: the kernel's flushes, as
here, another program on the same disk, or a disk whose properties
weren't measured, and on which shares do nothing.

## Exercise 5

The solution is a patch to Shoal version 11,
`examples/solutions/shoal-auto-rewrite.patch`, which adds the options
`--auto-aof-rewrite-percentage` and `--auto-aof-rewrite-min-size`, as
Redis's. Each shard remembers its log's size after its last rewrite, or
when it opened the log, its base size, and every change it records
checks whether the log has grown by the percentage:

```{.cpp include="examples/solutions/shoal-auto-rewrite.patch" file="commands.cc" snippet="maybe-rewrite"}
```

The check claims the rewrite as `BGREWRITEAOF` does, but for its own
shard alone: it changes the count of shards rewriting from 0 to 1. So a
shard rewrites by itself only while no other shard rewrites, and a
`BGREWRITEAOF` that comes meanwhile is refused, as in Redis, which has
one log, and one rewrite at a time. The check reads the count before
trying to change it, so that a shard whose log has grown enough doesn't
make the count's cache line move between cores with every change while
another shard rewrites. Then both start the rewrite in the same way, on
one shard, in the rewrite group:

```{.cpp include="examples/solutions/shoal-auto-rewrite.patch" file="commands.cc" snippet="start-rewrite"}
```

The patch also gives `INFO` Redis's fields `aof_current_size` and
`aof_base_size`, which let the test see the logs' sizes through the
protocol, the same way against Valkey and Shoal:

```{.python include="examples/solutions/shoal-auto-rewrite.patch" file="test_solutions.py"}
```

Unlike Redis, which rewrites at 100% by default, this Shoal doesn't
rewrite by itself unless asked to. With 100% by default, Shoal's own
tests failed: a test that writes ten values of 60 MB at the same time started a
rewrite in the middle, and during a rewrite every change waits in memory
twice, once for each log, which was more than Shoal's 512 MB a shard
could hold. Redis's default suits a server with memory to spare; it's a
decision for whoever runs it, not one to make for them.

Writing the test showed a difference between Valkey and this Shoal.
Both rewrote as soon as the log reached the minimum size, and both
count in the base size the changes made during the rewrite, which go to
the new log too. But Valkey's rewrite, in a child process that it forks,
took long enough for 1.5 MB of the 3 MB that the test wrote to arrive
during it, so its base size was 1.5 MB, and the rest of the test didn't
double it: Valkey rewrote once. Shoal's rewrites were short, its base
size stayed small (196 KB at the end), and it rewrote at least four
times. The test checks only what both promise: a rewrite happened, the
log ended smaller than what was written to it, and no rewrite is due.
