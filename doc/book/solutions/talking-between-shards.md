# Talking between shards {#sol:talking-between-shards}

## Exercise 1

`hop.cc`, from shard 0 to shard 1 on two of the laptop's fast cores
(`--cpuset 0-1 --to 1`), the best of five runs, with the chapter's
numbers for 1 and 100:

| In flight | Time per request |
|---|---|
| 1 | 950 ns |
| 2 | 491 ns |
| 4 | 263 ns |
| 8 | 161 ns |
| 16 | 95 ns |
| 32 | 61 ns |
| 64 | 49 ns |
| 100 | 45 ns |

Up to four requests in flight, doubling them nearly halves the time per
request. A round trip takes about a microsecond, almost all of it
waiting, for the receiving shard to poll and for the reply to come back, and
requests in flight together wait together: two requests share a round
trip, and each costs half of it, four share it four ways.

Then the halving slows down, and the time approaches 45 nanoseconds,
which more requests no longer reduce. That's what a request costs in
work, not in waiting: shard 0 makes the request, with its function and
its promise, takes its semaphore unit and puts it in the queue; shard 1
takes it out, runs it as a task, and sends the reply; shard 0 makes its
future ready, and gives the unit back. With many requests in flight, the
shards never wait, and this work is all that's left. So keeping many
requests in flight hides the round trip's waiting, but not the work of
each request: to go below 45 nanoseconds per piece of work, put many
pieces in one request, as `wordcount.cc`'s batches do.

## Exercise 2

The solution makes counting a method of the service, which
every shard runs on its share of the words, and sends its batches to
their shards through `container()`:

```{.cpp source="examples/solutions/talking-between-shards-ex2.cc"}
// Chapter 14, exercise 2: wordcount.cc's batched counting, with every
// shard making its share of the words, the words whose numbers it gets
// when the numbers are dealt out round-robin, and sending its batches to
// their shards.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/smp.hh>
#include <seastar/core/sstring.hh>
#include <seastar/coroutine/exception.hh>
#include <seastar/coroutine/parallel_for_each.hh>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <print>
#include <unordered_map>
#include <vector>

using namespace seastar;
namespace bpo = boost::program_options;

// How many words a shard counted, and how many different ones.
struct counts {
    uint64_t words = 0;
    uint64_t distinct = 0;
    counts operator+(const counts& o) const {
        return {words + o.words, distinct + o.distinct};
    }
};

// The shard that a word belongs to.
shard_id owner(const sstring& word) {
    return std::hash<sstring>()(word) % this_smp_shard_count();
}

// One instance on every shard, which counts the words that belong to it.
class word_counter : public peering_sharded_service<word_counter> {
    std::unordered_map<sstring, uint64_t> _counts;
    uint64_t _words = 0;
public:
    void add(const sstring& word) {
        _counts[word]++;
        _words++;
    }
    counts get_counts() const {
        return {_words, _counts.size()};
    }
    // Makes this shard's share of the first n words, and sends them to
    // their shards, in batches.
    future<> count_my_share(uint64_t n);
};

// The i-th word of the made-up text: one of 100,000 different words.
sstring make_word(uint64_t i) {
    return "word" + to_sstring(i * 2654435761u % 100'000);
}

future<> word_counter::count_my_share(uint64_t n) {
    constexpr uint64_t batch_words = 10'000;
    unsigned shards = this_smp_shard_count();
    // This shard's words are this_shard_id(), and every shards-th after.
    for (uint64_t start = this_shard_id(); start < n;
         start += batch_words * shards) {
        std::vector<std::vector<sstring>> batches(shards);
        uint64_t end = std::min(n, start + batch_words * shards);
        for (uint64_t i = start; i < end; i += shards) {
            auto word = make_word(i);
            batches[owner(word)].push_back(std::move(word));
        }
        co_await coroutine::parallel_for_each(this_smp().all_shards(),
                [&] (shard_id shard) {
            return container().invoke_on(shard,
                    [&batch = batches[shard]] (word_counter& c) {
                for (auto& word : batch) {
                    c.add(word);
                }
            });
        });
    }
}

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("words", bpo::value<uint64_t>()->default_value(1'000'000),
         "how many words to count");
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        auto n = app.configuration()["words"].as<uint64_t>();
        sharded<word_counter> counters;
        co_await counters.start();
        std::exception_ptr failure;
        try {
            auto start = std::chrono::steady_clock::now();
            co_await counters.invoke_on_all([n] (word_counter& c) {
                return c.count_my_share(n);
            });
            std::chrono::duration<double> secs =
                std::chrono::steady_clock::now() - start;
            auto total = co_await counters.map_reduce0(
                [] (word_counter& c) { return c.get_counts(); },
                counts{}, std::plus<counts>());
            std::println("{} shards, every shard makes words: {} words, "
                         "{} different, in {:.0f} ns per word",
                         this_smp_shard_count(), total.words,
                         total.distinct, secs.count() * 1e9 / n);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await counters.stop();
        if (failure) {
            co_await coroutine::return_exception_ptr(std::move(failure));
        }
    });
}
```

The best of five runs, against the chapter's batched counting, in which
shard 0 makes every word:

| Shards | Shard 0 makes the words | Every shard makes its share |
|---|---|---|
| 1 | 68 ns per word | 73 ns per word |
| 2 | 79 ns per word | 41 ns per word |
| 4 | 75 ns per word | 25 ns per word |

Now more shards count faster: with four, almost three times as fast as
with one. Each shard makes a quarter of the words, hashes them, and
sends them in batches to their shards, while the others do the same, so
the work that held shard 0 back in the chapter is divided too. Not quite
four times as fast: the shards now also do things that one shard didn't
need, sending batches to every other shard, and reading words that
another shard wrote. With one shard, the new version is a little slower
than the old one, since it does the same work through a few more steps.

That's the lesson that [chapter](#ch:designing-a-sharded-application)
starts from: dividing the data among the shards isn't enough, the work
that produces it, in a server the connections that bring the requests,
must be divided too.

## Exercise 3

Without `counters.stop()`, the program stopped at the end, with exit
status 134:

```
.../seastar/core/sharded.hh:592: seastar::sharded<Service>::~sharded() [with Service = word_counter]: Assertion `_instances.empty()` failed.
Aborting on shard 0, in scheduling group main. Backtrace: ...
```

`counters` is a local variable of the main function, and its destructor
found the instances still there. A destructor can't wait, so it can't
stop them, and a `sharded` object destroyed with its instances would
leave every shard with an instance that nothing can reach or destroy,
whose work may still be running. So the destructor checks, in every
build, and stops the program at the mistake. (The line with the counts
didn't appear: it was still in the buffer of the standard output, which
an abort doesn't flush.)

With the call back, and a `stop()` that says which shard stops:

```{.cpp source="examples/solutions/talking-between-shards-ex3.cc"}
// Chapter 14, exercise 3: wordcount.cc, with a word_counter::stop() that
// says which shard's instance stops.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/smp.hh>
#include <seastar/core/sstring.hh>
#include <seastar/coroutine/exception.hh>
#include <seastar/coroutine/parallel_for_each.hh>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <print>
#include <string>
#include <unordered_map>
#include <vector>

using namespace seastar;
namespace bpo = boost::program_options;

// How many words a shard counted, and how many different ones.
struct counts {
    uint64_t words = 0;
    uint64_t distinct = 0;
    counts operator+(const counts& o) const {
        return {words + o.words, distinct + o.distinct};
    }
};

// The shard that a word belongs to.
shard_id owner(const sstring& word) {
    return std::hash<sstring>()(word) % this_smp_shard_count();
}

// One instance on every shard, which counts the words that belong to it.
class word_counter : public peering_sharded_service<word_counter> {
    std::unordered_map<sstring, uint64_t> _counts;
    uint64_t _words = 0;
public:
    // Counts a word that belongs to this shard.
    void add(const sstring& word) {
        _counts[word]++;
        _words++;
    }
    // Counts a word, on the shard that it belongs to.
    future<> count(sstring word) {
        return container().invoke_on(owner(word),
                [word] (word_counter& c) { c.add(word); });
    }
    counts get_counts() const {
        return {_words, _counts.size()};
    }
    // Called by sharded<word_counter>::stop(), on every shard.
    future<> stop() {
        std::println("shard {} stops", this_shard_id());
        return make_ready_future<>();
    }
};

// The i-th word of the made-up text: one of 100,000 different words.
sstring make_word(uint64_t i) {
    return "word" + to_sstring(i * 2654435761u % 100'000);
}

// Sends each word to its shard, and waits for the answer before sending
// the next one.
future<> count_one_at_a_time(sharded<word_counter>& counters, uint64_t n) {
    for (uint64_t i = 0; i < n; i++) {
        co_await counters.local().count(make_word(i));
    }
}

// Collects the words for each shard, and sends each shard its words in
// batches, all shards concurrently.
future<> count_batched(sharded<word_counter>& counters, uint64_t n) {
    constexpr uint64_t batch_words = 10'000;
    for (uint64_t start = 0; start < n; start += batch_words) {
        std::vector<std::vector<sstring>> batches(this_smp_shard_count());
        for (uint64_t i = start; i < std::min(n, start + batch_words); i++) {
            auto word = make_word(i);
            batches[owner(word)].push_back(std::move(word));
        }
        co_await coroutine::parallel_for_each(this_smp().all_shards(),
                [&] (shard_id shard) {
            return counters.invoke_on(shard,
                    [&batch = batches[shard]] (word_counter& c) {
                for (auto& word : batch) {
                    c.add(word);
                }
            });
        });
    }
}

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("variant", bpo::value<std::string>()->default_value("batched"),
         "one or batched")
        ("words", bpo::value<uint64_t>()->default_value(1'000'000),
         "how many words to count");
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        auto variant = app.configuration()["variant"].as<std::string>();
        auto n = app.configuration()["words"].as<uint64_t>();
        // snippet: lifecycle
        sharded<word_counter> counters;
        co_await counters.start();
        std::exception_ptr failure;
        try {
            auto start = std::chrono::steady_clock::now();
            if (variant == "one") {
                co_await count_one_at_a_time(counters, n);
            } else {
                co_await count_batched(counters, n);
            }
            std::chrono::duration<double> secs =
                std::chrono::steady_clock::now() - start;
            auto total = co_await counters.map_reduce0(
                [] (word_counter& c) { return c.get_counts(); },
                counts{}, std::plus<counts>());
            std::println("{} shards, {}: {} words, {} different, in "
                         "{:.0f} ns per word", this_smp_shard_count(),
                         variant, total.words, total.distinct,
                         secs.count() * 1e9 / n);
        } catch (...) {
            failure = std::current_exception();
        }
        // However the work ended, stop the service before it's destroyed.
        co_await counters.stop();
        if (failure) {
            co_await coroutine::return_exception_ptr(std::move(failure));
        }
        // end snippet: lifecycle
    });
}
```

five runs with four shards printed:

```
shard 0 stops, shard 1 stops, shard 2 stops, shard 3 stops
shard 0 stops, shard 3 stops, shard 1 stops, shard 2 stops
shard 0 stops, shard 1 stops, shard 3 stops, shard 2 stops
shard 0 stops, shard 3 stops, shard 2 stops, shard 1 stops
shard 0 stops, shard 2 stops, shard 1 stops, shard 3 stops
```

(each on a line of its own). The shards stop at the same time, not one
after the other: `sharded::stop()` sends every shard its call of
`stop()` concurrently, with `parallel_for_each()`, and destroys the instances
only after all of them have stopped. Shard 0, the calling shard, is
always first, because a call to the calling shard needs no message, and
runs immediately; the others' order depends on which shard gets to its
message first. So a service's `stop()` must not assume that another
shard's instance is still running, or already stopped: in the middle of
a stop, both are possible.

## Exercise 4

A program that takes the group's units and the number of calls each
shard starts concurrently as options:

```{.cpp source="examples/solutions/talking-between-shards-ex4.cc"}
// Chapter 14, exercise 4: nested.cc's calls in one smp_service_group,
// with --units units for calls between two shards, and --calls calls
// that each shard starts concurrently. Run with two shards.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/lowres_clock.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/smp.hh>
#include <seastar/coroutine/as_future.hh>
#include <seastar/util/log.hh>
#include <fmt/format.h>
#include <chrono>
#include <ranges>
#include <stdexcept>

using namespace seastar;
using namespace std::chrono_literals;
namespace bpo = boost::program_options;

// Asks the other shard to work for a moment, and then to ask this shard,
// in turn, to do nothing, all in one group; a nested call that waits a
// second for its turn fails.
future<> call_and_call_back(smp_service_group group) {
    shard_id me = this_shard_id();
    shard_id other = 1 - me;
    co_await smp::submit_to(other, group,
            [me, group] (this auto) -> future<> {
        co_await sleep(10ms);
        auto deadline = lowres_clock::now() + 1s;
        co_await smp::submit_to(me, smp_submit_to_options(group, deadline),
                                [] {});
    });
}

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("units", bpo::value<unsigned>()->default_value(2),
         "the group's max_nonlocal_requests")
        ("calls", bpo::value<unsigned>()->default_value(1),
         "how many calls each shard starts concurrently");
    return app.run(argc, argv, [&app] (this auto) -> future<> {
        if (this_smp_shard_count() != 2) {
            throw std::runtime_error("run with two shards (-c2)");
        }
        auto units = app.configuration()["units"].as<unsigned>();
        auto calls = app.configuration()["calls"].as<unsigned>();
        smp_service_group_config config;
        config.max_nonlocal_requests = units;
        auto group = co_await create_smp_service_group(config);
        auto f = co_await coroutine::as_future(smp::invoke_on_all(
            [group, calls] {
                return parallel_for_each(
                    std::views::iota(0u, calls),
                    [group] (unsigned) {
                        return call_and_call_back(group);
                    });
            }));
        if (f.failed()) {
            fmt::print("{} units, {} concurrent calls: {}\n", units, calls,
                       formattable(f.get_exception()));
        } else {
            fmt::print("{} units, {} concurrent calls: done\n", units, calls);
        }
        co_await destroy_smp_service_group(group);
    });
}
```

In three runs of each (`-c2`):

| Units | Concurrent calls on each shard | Result |
|---|---|---|
| 1 | 1 | deadlock (the timeout) |
| 2 | 1 | done |
| 2 | 2 | deadlock |
| 3 | 2 | done |
| 4 | 2 | done |
| 4 | 4 | deadlock |
| 4 | 5 | deadlock |

With two units, one call at a time no longer deadlocks: each outer call
holds one of its shard's two units, and its nested call takes the other.
But two concurrent calls deadlock again, and so does every case where each
shard starts as many calls as the group has units, or more: the outer
calls hold every unit, and every nested call waits for one of them.

So a larger limit doesn't remove the deadlock; it only raises the load
at which it happens. In a test, with little load, it may never happen;
in production, the first burst of requests that fills the group locks
up both shards. And a limit is there precisely to be reached, under
load. The only cure is the chapter's rule: nested calls in groups of
their own, so that the calls that hold units never wait for units of the
same group.
