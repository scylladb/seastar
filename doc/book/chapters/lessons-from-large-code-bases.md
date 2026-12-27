# Lessons from large Seastar code bases {#ch:lessons-from-large-code-bases}

ScyllaDB and Redpanda, the two largest programs built on Seastar
([chapter](#ch:who-uses-seastar)), each keep a library of utilities on
top of it: ScyllaDB in its `utils/` directory, Redpanda in `ssx/`,
`utils/` and `container/`. Much of what is in them has nothing to do
with a database or with Kafka, and some of it was written by both
projects, separately. That is the strongest evidence of what a large Seastar program needs beyond
Seastar itself, and what yours will probably need too.

This chapter goes through those utilities. Earlier chapters already
explained most of them, where their topic came up, and the first
section lists them, with where. The next sections explain the rest,
each as a design: the problem, the shape of a solution, and its
pitfalls, with code of our own, not copied from either project. Then
come two bugs from these code bases, each with a lesson, and what
Seastar doesn't have yet.

## What both of them wrote {index="Seastar!utilities that applications write"}

These are the utilities that both projects wrote, with the names that
each gave them:

| What, and where it is explained | ScyllaDB | Redpanda |
|---|---|---|
| Stopping on `SIGINT` and `SIGTERM` ([chapter](#ch:clean-shutdown)) | `stop_signal` | `stop_signal` |
| Clearing a huge container without a stall ([chapter](#ch:stalls)) | `utils::clear_gently()` | `ssx::async_clear()` |
| Containers that make no large allocation ([chapter](#ch:memory)) | `utils::chunked_vector` | `chunked_vector`, `chunked_hash_map` |
| Admission control ([chapter](#ch:coordination)) | `reader_concurrency_semaphore` | `adjustable_semaphore` |
| Errors without exceptions ([chapter](#ch:errors)) | `utils::result_with_exception` | `result<>` |
| Error injection ([chapter](#ch:testing)) | `utils::error_injection` | `finjector` |
| A thread for blocking calls ([chapter](#ch:outside-world)) | `utils::alien_worker` | `ssx::thread_worker` |
| Retry with backoff (below) | `exponential_backoff_retry` | `retry_chain_node` |
| Configuration that changes while running (below) | `utils::updateable_value` | `config::binding` |

Each project also wrote some that the other didn't. Redpanda has a
mutex, `ssx::mutex`, where ScyllaDB uses a semaphore of one unit
([chapter](#ch:coordination)); a service that runs on one shard only,
`ssx::single_sharded` ([chapter](#ch:talking-between-shards)); and a
watchdog for hung operations, `ssx::watchdog`
([chapter](#ch:clean-shutdown)). ScyllaDB has a phased barrier,
`utils::phased_barrier` ([chapter](#ch:coordination)).

All of these are small: a class of a few dozen lines, or a few hundred.
None needs anything that Seastar doesn't offer; each only needs the
right Seastar primitives put together the right way, and each is easy
to get subtly wrong, which is why a project writes it once, in its
library, and not again in each place that needs it.

## Retry with backoff {index="retry with backoff"}

A request to another server can fail for temporary reasons: the server
is restarting, or overloaded, or a connection broke. The obvious answer
is to try again, and the obvious way, a loop that retries immediately, makes
things worse: a server that failed because it was overloaded gets the
same load again, immediately, and the loop spins on a shard's CPU for as
long as the failure lasts. The usual answer is
[*exponential backoff*]{index="exponential backoff" .main}: wait between
tries, and double the wait after each failure, up to a maximum, so that
a short failure is retried quickly, and a long one costs little.

Many clients often fail together, when the same server goes down, and
if they all wait the same delays, they all retry together, in waves of
load at the moment when the server comes back. So each client waits a
random part of the delay, which is called
[*jitter*]{index="jitter" .main}, spreading the retries out. Here is a
retry with backoff and jitter:

```{.cpp include="examples/lessons-from-large-code-bases/idioms.cc" snippet="retry"}
```

It waits with `sleep_abortable()`, so that an abort source, such as the
one that a server requests an abort from when it stops
([chapter](#ch:clean-shutdown)), ends the wait immediately, and the server
doesn't wait for a retry's second-long sleep to stop. The random engine
is per thread, as a shard's state should be, and is seeded from
`std::random_device`: a `std::default_random_engine` constructed without
a seed starts from the same seed in every process, so every client
would draw the same "random" delays, and retry together after all.
(Our first version of this example made this mistake: every run waited
exactly the same delays.)

A function that fails three times, and then succeeds, prints:

```
retry: attempt 1 failed
retry: attempt 2 failed
retry: attempt 3 failed
retry: attempt 4 succeeded
```

Three pitfalls come with retrying:

- **Retry only what may succeed.** A request that failed because it was
  wrong, such as a syntax error, fails again, and a retry only delays
  the error. A real retry looks at the error, and gives up immediately on
  those that won't pass.
- **Retry only what is safe to repeat.** A request whose reply was lost
  may have been done, and repeating it does it again: a write that
  appends, or a counter's increment, is done twice. Only an
  [*idempotent*]{index="idempotent request" .main} request, one that does the same when done twice, can be retried
  blindly.
- **Bound the time, not only the attempts.** A caller usually has a
  deadline, its own client's timeout, and retries that go on after it
  are wasted. Exercise 1 bounds the retries by a deadline.

ScyllaDB's `exponential_backoff_retry`, from 2015, doubles its delay up
to a maximum, without jitter. Redpanda's `retry_chain_node` adds jitter,
and a deadline that is shared by a tree of fibers: a fiber that starts
others gives them nodes of its own, whose deadlines can't be later than
its own, so that the retries of all the work done for one request end
by the request's deadline. Seastar itself has a retry only in its HTTP
client, whose `http::retry_strategy` decides whether a failed request
is retried ([chapter](#ch:http)).

## Configuration that changes while running {index="configuration!live updates"}

A server's operators want to change its settings without restarting it:
a limit of memory, a timeout, the shares of a scheduling group. With
Seastar, that brings two problems. The setting is read on every shard,
and shards share nothing ([chapter](#ch:shared-nothing)), so each needs
its own copy, and a change must reach every shard. And code that copied
the setting when it started, into a member or a local variable, never
sees the change.

Both projects solved this the same way. Each shard has its own copy of
the configuration, which one shard updates on every shard, with
`invoke_on_all()`, when the configuration changes. Code that needs a
setting doesn't copy its value: it holds a small object, ScyllaDB's
`updateable_value<T>` or Redpanda's `config::binding<T>`, which the
configuration of its shard knows about, and updates in place when the
setting changes.

Some settings, though, were used to build an object, and changing the
setting doesn't change the object. A limit on how many requests run
concurrently, for example, was used to create a semaphore with that
many units, and the shares of a scheduling group were given to the
group when it was created. For such a setting, the code registers a
callback, which is called when the setting changes, and applies the new
value to the object. For a scheduling group, that's one call,
`set_shares()` ([chapter](#ch:scheduling-groups)). A semaphore is
harder, since Seastar's has no method to change its size: the callback
must add the difference with `signal()`, or take it away with
`consume()`, which can go below zero, so that the semaphore admits
nothing until enough units come back. Redpanda's
`adjustable_semaphore` wraps a semaphore with a `set_capacity()` that
does this.

A callback that does real work, such as giving a scheduling group new
shares on every shard, has one more problem: settings often change in
bursts, and each change calls the callback, while an earlier call may
still be running. ScyllaDB runs such work through a `serialized_action`,
which runs one at a time, and lets the triggers of a burst
[*coalesce*]{index="coalescing" .main} into one or two runs. A trigger
is promised only that a run will start after it: a run that was already
running when the trigger came may have read the setting before it
changed. So ten triggers that come together cause two runs, the first,
and one more for the nine that came while the first ran.

Both projects use these live settings widely. The pitfall is a setting
that can't change, because the code that uses it read it once: the operator changes it, the server says it accepted the
change, and nothing happens. A test that changes each live setting and
checks its effect catches it.

## Two bugs and their lessons {index="bugs, lessons from"}

### Locking every shard {index="deadlock!between shards"}

In 2026, ScyllaDB's tests began to hang, now and then, while a node
joined a cluster.[^lock-tables] The cause was a lock: ScyllaDB keeps a lock on each
shard that protects the shard's list of tables, and a change of tables
takes the lock on every shard, with `invoke_on_all()`. That takes the
locks in parallel. As [chapter](#ch:talking-between-shards) explained,
`invoke_on_all()` sends a message to every shard simultaneously, and doesn't
wait for one before it sends the next.

That was fine while one fiber at a time took the locks. Then a change
added a second fiber that did, at the same time as the first, when a
node started. Two fibers took the locks in parallel, and nothing made
each shard grant its lock to the same fiber: on one shard, the first
fiber's message came first, and on another, the second fiber's. Each
fiber then held some of the locks, and waited forever for the others,
which the other fiber held. This is a classic deadlock, of two locks
taken in different orders. It was most likely in the `debug` build,
whose tasks run in a shuffled order ([chapter](#ch:testing)), but,
as its developers explained, possible in a `release` build too, only
much less likely.

The fix took shard 0's lock first, and only then the others, in
parallel: whichever fiber gets shard 0's lock has no competitor for the
rest. Its developers reproduced the deadlock with delays, added in a
test build, that made each fiber slow to take a different shard's lock;
exercise 2 does the same.

The lesson is the old one for locks, which Seastar doesn't change: locks
taken together need an order. What Seastar adds is that "taking the
locks of all shards" looks like one operation, with `invoke_on_all()`,
and is many, done in parallel and in no particular order.

### A container that grew too large {index="large allocations"}

In 2017,[^chunked-vector] ScyllaDB kept lists that grow with the size of its files in
`std::deque`. In GCC's standard library, a deque keeps its elements in
chunks of 512 bytes, so that the elements never need much memory in one
piece. But the deque also keeps an array of pointers to its chunks, one
for each 512 bytes of elements, and that array grows with the deque. With large enough files, it grew
past 256 KB, which ScyllaDB's developers considered too large an
allocation to be safe. As [chapter](#ch:memory) explained, Seastar's
allocator serves a large allocation from a block of contiguous memory,
which a shard's fragmented memory may not have, however much is free.

The fix was a container of their own, `utils::chunked_vector`, which
keeps elements in chunks of 128 KB, and makes its array of pointers to
them small. It is now one of ScyllaDB's most used containers. Redpanda
wrote a `chunked_vector` of its own, and a `chunked_hash_map`. The lesson
is that a container whose size depends on the data, rather than on the
program, will one day be large: in a server that runs for months, any
`std::vector`, string or hash table that grows with the data should be a
chunked one, from the start.

[^lock-tables]: ScyllaDB commit `ebaf536449`, "replica/database: fix
    cross-shard deadlock in lock_tables_metadata()", April 2026, pull
    request <https://github.com/scylladb/scylladb/pull/29678>.

[^chunked-vector]: ScyllaDB commit `3ba2c0652d`, "utils: add a new
    container type chunked_vector", August 2017.

## What Seastar doesn't have yet {index="Seastar!what it lacks"}

What both projects wrote for themselves is what Seastar doesn't have
yet. Some of it may move into Seastar one day; meanwhile, a new project
must write it too, or borrow it. Here is what is missing, as of
November 2026:

- **Chunked containers.** Seastar has `chunked_fifo`, a queue
  ([chapter](#ch:memory)), and nothing else. Issue 2133, "chunked_map in
  seastar", opened by a Redpanda engineer, asks for a hash map that
  makes no large allocations; it's still open.
- **An evictable, compactable allocator.** ScyllaDB's cache lives in its
  [log-structured allocator]{index="log-structured allocator"}, which can move objects to defragment
  memory, and evict them when memory runs short ([chapter](#ch:memory)
  described the idea). It's part of ScyllaDB, under ScyllaDB's own
  license, so other projects can't freely use it.
- **A JSON parser.** Seastar can write JSON, for its HTTP API
  ([chapter](#ch:http)), but not parse it. Both projects use RapidJSON,
  which ScyllaDB wraps in its own `rjson`.
- **Small utilities.** A retry with backoff, except for the HTTP
  client's; live configuration; a phased barrier
  ([chapter](#ch:coordination)).
- **Data that every shard reads.** A container of data that one shard
  changes and every shard reads, with a copy on every shard, or one
  shared copy, and versions that requests can hold, as
  [chapter](#ch:patterns-of-sharded-servers) describes.
  Shoal, ScyllaDB and Redpanda each wrote theirs by hand.
- **A worker thread for blocking calls.** Seastar has the functions
  that a thread of its own uses to send work to the shards, but not the
  worker itself, with its queue and its stopping
  ([chapter](#ch:outside-world)); ScyllaDB and Redpanda each wrote one.
- **Error injection.** Seastar can make memory allocations fail, but
  has nothing for making other operations fail or wait on purpose in a
  test ([chapter](#ch:testing)); both projects wrote their own.
- **Detecting deadlocks.** A deadlock of semaphores or locks, such as
  the one above, leaves fibers waiting forever, with no message.
  Seastar's issue 1777, "dead lock detection", asks for it; it's still
  open. Meanwhile, timeouts on waits, and the watchdogs of
  [chapter](#ch:clean-shutdown), at least report one.
- **A throwing assertion.** An assertion macro that reports a failure
  with `on_internal_error()`, and so fails only the operation that found
  the bug, rather than the whole server, as [chapter](#ch:errors)'s
  `CHECK()` does. It takes a few lines. ScyllaDB added its own,
  `throwing_assert()`, only in 2026, and converts its assertions to it
  one at a time: so far about 100, while about 1,350 plain assertions
  remain. It also calls `on_internal_error()` directly about 850
  times.

## Exercises

1. Change `retry_with_backoff()` to give up at a deadline, rather than
   after a number of attempts. It should give up as soon as it knows
   that its next wait would end after the deadline, rather than sleep
   only to fail. Test it with a function that always fails, and a
   deadline 200 milliseconds away. What part of the time does the
   deadline still not bound?

2. Write a lock of every shard: a `sharded<>` service whose instance on
   each shard holds a semaphore of one unit, and a function that takes
   all of them in parallel, with `sharded::map()`. Run two fibers that
   take the locks concurrently. Make them deadlock every time, by delaying
   each fiber's wait for a different shard's lock by 20 milliseconds,
   and give each wait a timeout, so that the deadlock ends and you can
   see it. Then take shard 0's lock first, as ScyllaDB's fix did, and
   check that the same delays don't deadlock it, with 2 shards and
   with 4.
