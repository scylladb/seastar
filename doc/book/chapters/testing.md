# Testing {#ch:testing}

This chapter explains how to test a Seastar application, with Shoal as
the example:

- *Integration tests*, which start a whole server and test it from the
  outside, with a client, and what to take care of when that server is
  a Seastar server.
- *Unit tests*, which test one part of a program from the inside, with
  Seastar's testing library, which runs each test in a reactor.
- The `debug` build, which changes how the reactor runs tasks, to find
  bugs that the `release` build hides. Tests should run in it too.
- Code coverage: measuring how much of a program's code its tests run.
- *Fuzzing*, which lets a program make up inputs, to find the bugs
  that the tests' inputs miss.
- Benchmarks, with Seastar's library for them.

Shoal's version 16[]{index="Shoal!version 16@version 16"} adds unit tests, a fuzz test, and the fix of a bug
that the `debug` build found, and also, for
[chapter](#ch:memory-leaks), routes of its admin API for heap
profiling.

## Integration tests {index="testing!integration tests"}

An integration test starts the server, talks to it with a client, as
its users would, and checks the replies. Since it's outside the server,
it can be written in any language. ScyllaDB's are mostly in Python, with
`pytest`, and so are Shoal's, which have come with every version since
the first: `shoal/test/` has a file of tests for each version, which use
the `redis` client library, and a script, `run`, which starts a Shoal,
runs the tests of its version and of all the versions before it, and
stops it. A few things make such tests better, and some are particular
to Seastar servers.

**Test the tests.** If there's another server with the same protocol,
run the tests against it too. `./run 16 --valkey` runs Shoal's tests
against a real Valkey server. A test that fails against Valkey tests the
wrong thing, or tests Shoal's quirks rather than Redis's behavior; a
test that passes against both tests what Shoal promises. Tests of what
Valkey doesn't have, such as Shoal's admin API, skip themselves when
they find Valkey. This has caught mistakes in our tests more than once.
ScyllaDB does the same: its CQL tests can run against Cassandra, and the
tests of its DynamoDB-compatible API against Amazon's DynamoDB.

**Share one server among the tests that can.** Starting and stopping a
Shoal takes about a quarter of a second, more than ten times as long as
half of Shoal's 123 tests take, less than 20 milliseconds each. A
server for each test would add about half a minute to a run that takes
45 seconds, two thirds of them in eleven slow tests. So most
tests share the one server that `run` started, and each uses keys of
its own, so that the tests don't see each other's keys. Only a test that
can't share the server starts servers of its own: a test that stops the
server, restarts it, or needs other options, such as a replica. It
starts them with `start_server()` of `conftest.py`, which picks a free
port, gives each server its own directory, and waits until the server accepts
connections. That waiting must allow for one surprise: a killed
Seastar server's port may go on accepting connections for a moment, so
the replication test of [chapter](#ch:rpc), which kills a server and
starts another on the same port, first waits until connections to the
port are refused. When the test ends, servers still running are stopped as a user
would stop them, with `SIGTERM`, and are killed only if they don't stop
in 10 seconds: a server that's killed doesn't do what it does as it
exits, such as writing its code coverage, as a section below shows.

**The server runs as tests need.** `run` starts Shoal with `-c2 -m1G
--overprovisioned`, the same options with which ScyllaDB's test
framework starts its servers. Two shards are the fewest that find
the bugs of talking between shards, and a gigabyte is enough.
`--overprovisioned`, which [chapter](#ch:how-seastar-runs-your-code)
introduced, is `--idle-poll-time-us 0 --thread-affinity 0 --poll-aio 0`.
With it, the shards don't poll when they have nothing to do. Tests
often run several servers on one machine, such as a primary and its
replica, together with the clients that test them, and all of these
need to share the machine's cores. The shards' threads aren't pinned to cores, so that two
servers' shards don't fight over the same ones. And disk I/O isn't
polled either. It also lets `-c` ask for more shards than the machine
has cores, which a small machine or container for continuous integration
may need: without it, a test that asks for two shards where there is one
core doesn't start, with "insufficient processing units".
[Chapter](#ch:observability) measured what idle polling costs a machine,
and what turning it off costs a server.

## Unit tests {index="testing!unit tests"}

A unit test tests a piece of a program, such as Shoal's parser, by
calling it, in a program of its own, which is faster than a server and a
client, and can try what a client can't easily make happen. Seastar's
testing library, `seastar_testing`, which Seastar installs next to
Seastar itself, runs tests written with Boost.Test, the testing
framework of the Boost libraries, in a Seastar program. Shoal's version
16 builds one, `shoal_unit_tests`, from `unit_tests.cc` and the Shoal
sources that it tests:

```{.cmake include="shoal/v16/CMakeLists.txt" snippet="unit-tests"}
```

`unit_tests.cc` has no `main()` of its own. It starts like this:

```{.cpp include="shoal/v16/unit_tests.cc" snippet="main"}
```

Because `SEASTAR_TESTING_MAIN` is defined before Seastar's testing
headers are included, those headers define `main()`. That `main()` runs
Boost.Test, in the program's main thread, and starts
a Seastar application, on a thread of its own, which runs each test
case that needs Seastar, one at a time, on shard 0. Boost.Test's own
options come before a `--` on the command line, and Seastar's after it:

```
$ build/shoal_unit_tests -- -c2 -m1G
Running 5 test cases...
build_id=23856dfc81d6e5305d482a58ea87f3eda46be193
random-seed=3711795196

*** No errors detected
```

There are three kinds of test case, in one program.
[`SEASTAR_TEST_CASE`]{index="`SEASTAR_TEST_CASE`" .main}, from
`<seastar/testing/test_case.hh>`, is a test whose body returns a future,
usually a coroutine, which runs in the reactor. Shoal's parser is given
a request cut in two at every possible place, and must find the same
requests every time:

```{.cpp include="shoal/v16/unit_tests.cc" snippet="reader-test"}
```

[`util::as_input_stream()`]{index="`seastar::util::as_input_stream()`" .main}, from `<seastar/util/memory-data-source.hh>`,
makes an input stream of the buffers that it's given, which is how a
test feeds a parser what would otherwise come from a socket. Our first
version of this test failed, at the first cut, and not because of the
parser: an empty buffer, which a cut at either end makes, is the end of
the stream, so the parser saw no input at all.

[`SEASTAR_THREAD_TEST_CASE`]{index="`SEASTAR_THREAD_TEST_CASE`" .main},
from `<seastar/testing/thread_test_case.hh>`, runs its body in a
Seastar thread ([chapter](#ch:seastar-threads)), where `get()` waits for a
future, which suits a test that reads as a list of steps:

```{.cpp include="shoal/v16/unit_tests.cc" snippet="thread-test"}
```

`BOOST_REQUIRE_EXCEPTION` checks that an expression throws an exception
of a type, which a predicate also accepts. Seastar's
`testing::exception_predicate` has two functions that make predicates
that check the exception's message, `message_contains()` and
`message_equals()`, in `<seastar/testing/seastar_test.hh>`. And a test
that needs no reactor at all is a plain `BOOST_AUTO_TEST_CASE`, which the
same program runs, in its main thread:

```{.cpp include="shoal/v16/unit_tests.cc" snippet="boost-test"}
```

The test cases share one Seastar application, so what one leaves on a
shard, such as a `thread_local` variable that it set, or a background
fiber that it didn't wait for, the next one finds. The runner checks one
thing at the end: if any failed future was abandoned, without anyone
looking at its exception, the program fails at the end, with exit code
3. It also prints the seed of the random-number engine that it gives
each shard, `testing::local_random_engine`, from
`<seastar/testing/random.hh>`: a test that draws its random numbers from
it can be run again with the same numbers, with `--random-seed`.

### Fixtures {index="testing!fixtures"}

Many tests need the same thing set up before them, and taken down after
them, even when they fail: a *fixture*. Boost.Test's fixtures can't
wait, so Seastar has its own:
[`SEASTAR_FIXTURE_TEST_CASE`]{index="`SEASTAR_FIXTURE_TEST_CASE`" .main},
from `<seastar/testing/test_fixture.hh>`. The fixture is
a class whose `setup()` and `teardown()` may return futures; the test's
body is a member function of a class derived from the fixture, so it
uses the fixture's members as its own. Shoal's fixture starts the
store on every shard:

```{.cpp include="shoal/v16/unit_tests.cc" snippet="fixture"}
```

Test cases run on shard 0, so a test reaches the other shards as the
program does, through `sharded<>` services and `invoke_on()`: here,
`execute()` forwards each request to its key's shard, so these tests
cross shards, as long as they run with `-c2` or more, as above.
The test's body is a `const` member function, as the macro declares it,
so the members that it changes must be `mutable`. A fixture can also be
shared by the tests of a test suite, with
`BOOST_AUTO_TEST_SUITE(name, *testing::async_fixture<F>())`, which sets
it up once before the suite's first test, and takes it down after the
last.

### Files, time and failures {index="testing!failure injection"}

Three more of Seastar's tools for tests are worth knowing, though
Shoal's unit tests don't need them.

[`tmp_dir`]{index="`seastar::tmp_dir`" .main}, from `<seastar/util/tmp_file.hh>`,
makes a new directory for a test's files, under `$TMPDIR`, or `/tmp`,
and removes it, with everything in it, when the test is done, even if
it failed: `tmp_dir::do_with()` calls a function with the `tmp_dir`,
whose `get_path()` is the directory, and `tmp_dir::do_with_thread()`
calls it in a Seastar thread.

`manual_clock`, which [chapter](#ch:time) introduced, is a clock whose
time moves only when a test calls `manual_clock::advance()`, which
schedules the functions of the timers that it made due, on every shard.
A test of something that happens after an hour then takes no time at
all, if the code that it tests lets it choose the clock, as a template
parameter. Shoal's store doesn't: its timers are `timer<expiry_clock>`,
and `expiry_clock` is `lowres_clock`, so Shoal's tests of expiry wait in
real time, with margins.

Code that handles a failure is code too, and is rarely run. As
[chapter](#ch:memory) explained, Seastar's allocator can fail on
purpose: `memory::with_allocation_failures()`, from
`<seastar/util/alloc_failure_injector.hh>`, calls a function again and
again, making its first allocation throw `std::bad_alloc`, then its
second, and so on, until a call has no failure, so that a test can check
that every failure leaves things as they should be. It needs Seastar's
own allocator, which the `debug` build replaces, so the failures are
injected only in the `dev` build, or in a Seastar configured with
`--enable-alloc-failure-injector`. For other failures, Seastar has nothing,
and both of the large Seastar projects wrote their own *error
injection*: named points in the server's code at which a test, through
the server's REST API, makes it throw an exception, sleep, or wait.
ScyllaDB's `utils::error_injection` is compiled in only in its `debug`,
`dev` and `sanitize` builds, and Redpanda's `finjector::honey_badger`
only in builds without `NDEBUG`, so that a `release` build pays nothing
for them.

## The debug build {index="debug build"}

Seastar's `debug` build helps find bugs that in a `release` build happen
only rarely, or are hard to diagnose when they do happen. It makes such
bugs happen quickly, and reports them where they happen. For example, a
bug that shows only when tasks run in an unusual order may hide in a
`release` build for a long time, but the `debug` build runs tasks in a
random order, so the bug soon shows. And a use of memory after it was
freed may crash a `release` build much later, somewhere else, or not at
all, but the `debug` build stops the program at the bad access, and
reports where the memory was allocated and where it was freed.

This makes the `debug` build slow: about 150 times slower than the
`release` build, in [chapter](#ch:futures-and-promises)'s measurement.
So during development, a developer normally builds and tests in the
`dev` build, whose tests build and run much faster. The tests run in the `debug`
build when the code is ready, before it's accepted, and when the
developer looks for a bug that the `debug` build is good at finding,
such as a use of freed memory.

These are the changes that the `debug` mode makes in Seastar, and so
does the `sanitize` mode, which is the same but optimized:

- **Sanitizers check the program as it runs.** The compiler adds checks
  to every memory access and to many other operations, and these checks
  cause much of the `debug` build's slowness. Three sanitizers are on:
  - *AddressSanitizer* stops the program at an access to memory after
    it was freed, or beyond the end of an allocation, and reports where
    the memory was allocated and where it was freed.
  - *LeakSanitizer* reports, when the program exits, the memory that was
    never freed ([chapter](#ch:memory-leaks)). On Linux, the compiler
    option that turns on AddressSanitizer, `-fsanitize=address`, also
    turns on LeakSanitizer.
  - [*UndefinedBehaviorSanitizer*]{index="UndefinedBehaviorSanitizer" .main} checks for what C++ leaves undefined,
    such as a signed integer that overflows, a shift by too many bits,
    or a `static_cast` to a derived class that the object isn't. Unlike
    AddressSanitizer, it only prints a message, and lets the program go
    on, so a test that runs into undefined behavior still passes, unless
    it runs with the environment variable
    `UBSAN_OPTIONS=halt_on_error=1`, as Seastar's own tests do.
- **Every `co_await` and every continuation yields.** `need_preempt()`
  always says yes, and a continuation of a future that is already ready,
  which a `release` build runs immediately, is scheduled as a task. So code
  that works correctly only when some future is always ready, or only
  when nothing else happens across a preemption point, is much more
  likely to break, and to break quickly.
- **Tasks run in a shuffled order.** Each new task swaps places with a
  random one in the queue, and the reactor runs a random number of tasks
  between polls, so code that works correctly only when independent
  tasks run in a particular order is likely to break quickly too.
- **The system's allocator replaces Seastar's,** so that
  AddressSanitizer can watch every allocation. Memory isn't divided
  among the shards, and `-m` has no effect.
- **Extra checks.** Seastar checks things that are too expensive to
  check in production, and stops the program when a check fails. For
  example, it checks for:
  - a `shared_ptr` or `lw_shared_ptr` whose reference count is used on
    a shard other than the one that created it, and a `foreign_ptr`
    used on a shard other than its owner's
    ([chapter](#ch:shared-nothing));
  - a promise made ready on a shard other than the one where a
    continuation was attached to its future;
  - a `gate` that is moved or destroyed while a `gate::holder` still
    holds it;
  - a `data_sink`, which is what an `output_stream` writes to, given a
    `put()` before its previous `put()` finished, or destroyed while a
    `put()` is in progress.
- **Stacks are guarded.** A Seastar thread's stack gets a guard page,
  and the compiler adds stack-clash protection, so an overflow crashes
  immediately, rather than overwriting memory. The `dev` build has these
  guards too, but the `release` build doesn't.

A program built against a `debug` Seastar gets its debug-mode
definitions, such as `SEASTAR_DEBUG`, whatever the program's own build
type, as [chapter](#ch:getting-started) explained; building it as
`Debug` too leaves its own code unoptimized, which is easier to follow
in gdb. For Shoal, in a build directory of its own, with an installed
`debug` Seastar (as [chapter](#ch:getting-started) configured Shoal with
an installed `release` one), and its tests run against that build:

```
$ cmake -S . -B build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_PREFIX_PATH=\
"$HOME/seastar-install-debug;$SEASTAR_SRC/build/debug/_cooking/installed"
$ cmake --build build-debug
$ cd ../test && ./run 16 --shoal ../v16/build-debug/shoal
```

> **Draft note, for the editors:** the paragraph above assumes that
> Seastar pull request <https://github.com/scylladb/seastar/pull/3817> is
> merged, as [chapter](#ch:getting-started)'s note does. Until it is, the
> debug-mode definitions apply only to a program built as `Debug`, so a
> program built against a `debug` Seastar must be built as `Debug`, as
> the command above does. Remove this note when the pull request is
> merged.

Shoal 16 in a `debug` build passes its unit tests, but the first time we
ran its integration tests in one, nine of them failed. Seven failed
because Shoal crashed when it started with a log to replay, with an
assertion:

```
future.cc:144: void seastar::future_state_base::ignore(): Assertion `0 && "invalid state for ignore"' failed.
```

The replay of the log, since version 10
([chapter](#ch:files-and-storage)), executed each request with
`execute_here()`, and ignored the future that it returned, with
`ignore_ready_future()`, which assumes that the future is ready: with
no log to commit to yet, nothing waits. In a `release` build it was
ready. But `execute_here()` ends with a `handle_exception()`, a
continuation, which a `debug` build schedules instead of running, so
the future wasn't ready yet. That was a bug in every version since 10,
which only the `debug` build showed: the code relied on something that
Seastar doesn't promise. Version 16 replays a request with the command's
own function, which doesn't wait at all:

```{.cpp include="shoal/v16/commands.cc" snippet="replay"}
```

Of the other two failures, one was a mistake in a test.
`test_copy_keys`, from [chapter](#ch:rpc), gives a key 1,000 seconds to
live, starts a replica, and checked that the replica's copy of the key
had more than 990 seconds left. In a `debug` build the copy took more
than 10 seconds. The test now allows 100: a margin in a test must allow
for the slowest build that it runs in.

The last one was a bug in Seastar. `test_many_large_values`, which
[chapter](#ch:coordination) added, sends ten values of 60 MB simultaneously,
600 MB that Shoal writes to its log. In a `debug` build, the test timed
out in about half of the runs, because Shoal wrote its log at about 2.4
MB a second. That wasn't the `debug` build's slowness: in the other runs
of the same program, the test passed. And the slow processes
weren't busy. Their threads were asleep most of the time, while each
write, which the disk finished in about a millisecond, took about 75.

The reactor's loop, as [chapter](#ch:how-seastar-runs-your-code)
explained, calls its pollers one after another, small objects that each
check for one kind of event. Two of them must run in a fixed order. The
I/O scheduler's poller ([chapter](#ch:io-scheduler)) puts the requests
that it decides to send now in a buffer, and the kernel submission
poller, which must come after it, gives the buffer's requests to the
kernel. The reactor creates the two in that order, but it adds each
poller to its list with a task, and the `debug` build shuffles all
tasks, these too. So in a `debug` build each shard gets its pollers in a
random order, and in about half of the processes the shard that wrote
the log had these two the wrong way around. Then a request that the
I/O scheduler put in the buffer waited there until the next pass. With
the io_uring backend, the reactor may sleep while I/O is in flight, and
the I/O scheduler's poller doesn't report that it did anything, so the
reactor often went to sleep first. The request stayed in the buffer
until something else, a timer, woke the reactor up, about 75
milliseconds later. Every write of the log waited that long.

A `release` build runs tasks in order, so it adds the pollers in the
order that it creates them, and has no such bug. The `debug` build
didn't make the bug more likely; it made it possible, in code that
relied on something that the `debug` build deliberately doesn't keep,
the order of tasks. That's twice in one chapter: Shoal's replay relied
on a future being ready, and Seastar's reactor on the order of its
tasks, and both worked in `release` only because of something that they
weren't promised. We reported the bug as Seastar issue
<https://github.com/scylladb/seastar/issues/3844>. Until it's
fixed, the tests of a `debug` build can avoid it with a longer
`--idle-poll-time-us`, which [chapter](#ch:how-seastar-runs-your-code)
introduced: the reactor polls for that long before it sleeps, so a
request in the buffer is sent in the next pass:

```
$ ./run 16 --shoal ../v16/build-debug/shoal --server-option="--idle-poll-time-us 100000"
```

With it, all of Shoal 16's tests pass in a `debug` build, in 116
seconds, against 30 in a `release` build.

## Code coverage {index="testing!code coverage"}

How much of a program do its tests run? A *coverage* build records, as
the program runs, which pieces of its code ran, and a tool then shows
the lines that no test reached. The tools aren't particular
to Seastar. The most precise today is Clang's [*source-based*]{index="testing!code coverage!source-based" .main} coverage,
which ties what it records to the source rather than to the compiled code, so
that its report follows the source even in an optimized build: the
compiler options
`-fprofile-instr-generate -fcoverage-mapping`, and the tools
[`llvm-profdata`]{index="testing!code coverage!`llvm-profdata`"} and [`llvm-cov`]{index="testing!code coverage!`llvm-cov`"}. GCC has its own, the option `--coverage`
and the tool `gcov`. Redpanda uses Clang's, through its Bazel build, and
so does ScyllaDB, whose
`test.py --coverage` runs its tests and makes the report. For Shoal,
with a Seastar built by Clang, and with two more options, which the
third point below explains:

```
$ cmake -S . -B build-coverage -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_PREFIX_PATH="$HOME/seastar-install-clang;$SEASTAR_SRC/build/release/_cooking/installed" \
    -DCMAKE_CXX_FLAGS="-fprofile-instr-generate -fcoverage-mapping \
        -mllvm -enable-single-byte-coverage -mllvm -conditional-counter-update" \
    -DCMAKE_EXE_LINKER_FLAGS=-fprofile-instr-generate
$ cmake --build build-coverage
$ export LLVM_PROFILE_FILE=$PWD/coverage/%p.profraw
$ build-coverage/shoal_unit_tests -- -c2 -m1G
$ (cd ../test && ./run 16 --shoal ../v16/build-coverage/shoal)
$ llvm-profdata merge -o shoal.profdata coverage/*.profraw
$ llvm-cov report build-coverage/shoal -object build-coverage/shoal_unit_tests \
      -instr-profile shoal.profdata -ignore-filename-regex=unit_tests.cc $PWD
```

Each process writes what it recorded to a file of its own, which
`LLVM_PROFILE_FILE` names, with `%p` for its process ID, since the tests
start many servers; `llvm-profdata` adds them up, and `llvm-cov report`
gives each file's coverage, of Shoal's own files (Seastar's weren't
compiled for coverage), and `llvm-cov show` the source, with whether
each line ran. Three things about a Seastar program matter here.

**The coverage is written when the program exits.** The coverage
runtime writes it in a function that runs when the process exits normally,
from `exit()` or a return from `main()`. A server that's killed, or
ends with `_exit()` or an abort, writes nothing. Shoal's tests killed,
with `SIGKILL`, the servers of their own that were still running when a
test ended, and the first time we measured Shoal's coverage, 34 of the
56 servers that the tests started left empty files:

| Servers left running are stopped by | Servers whose coverage was written | Lines | Functions |
|---|---:|---:|---:|
| `SIGKILL` | 22 of 56 | 81.2% | 82.2% |
| `SIGTERM` | 52 of 56 | 94.4% | 96.8% |

With `SIGTERM`, which makes Shoal stop cleanly, as
[chapter](#ch:clean-shutdown) explained, the tests now find that they
run 94.4% of Shoal's lines, not 81.2%: the code of the admin API, for
example, was run by tests whose servers were killed, and seemed never to
run at all. The 4 servers whose coverage is still lost are those that
tests kill on purpose, to check that Shoal survives a crash. A server
that ends with `_exit()` must write its coverage itself, by calling the
runtime's `__llvm_profile_dump()`, as ScyllaDB does before its own
`_exit()`; ScyllaDB's REST API can also call it, so that a test can
collect the coverage of a server that it's about to kill.

Stopping the servers cleanly found something else, too. Two tests' servers
now took 10 seconds each to stop: tests of Shoal's TLS port, which left
a client connected. When a Seastar TLS connection closes, Seastar sends
the TLS alert that closes the session, and then, in the background,
waits for the client's, up to `tls::options::bye_timeout`, 10 seconds
by default, and the reactor doesn't exit until that wait is over. A
server can't choose a shorter one, since `tls::listen()` takes no
options, though TLS doesn't require the wait at all. We reported it as
Seastar issue <https://github.com/scylladb/seastar/issues/3845>, and the
tests now close their clients.

**Use bytes, set only once, instead of counters.** By default, each
piece of code gets a counter, an ordinary global variable, which every
shard's thread increments. Shards that run the same code then write the
same memory, whose cache line moves from core to core at every
increment, as [chapter](#ch:shared-nothing) explained for any memory
that shards share. But coverage doesn't need counts, only whether each
piece of code ran. With `-mllvm -enable-single-byte-coverage`, each
piece of code gets a byte instead of a counter, and with `-mllvm
-conditional-counter-update`, the code sets the byte only if it isn't
set yet: after the first time, the shards only read it, and each keeps
the cache line in its own cache. The build above uses both options. We
measured Shoal's speed with `valkey-benchmark`, as
[chapter](#ch:designing-a-sharded-application) did: 20 million `SET`s
and then `GET`s of random keys out of ten million, in pipelines of 64
requests on 64 connections, without the log. In thousands of requests a
second, the best of three to six runs:

| Build | 1 shard: `SET` | 1 shard: `GET` | 2 shards: `SET` | 2 shards: `GET` |
|---|---:|---:|---:|---:|
| No coverage | 2,809 | 3,210 | 3,977 | 4,465 |
| Counters (the default) | 2,534 | 2,938 | 1,798 | 2,288 |
| Bytes, set only once | 2,150 | 2,600 | 3,202 | 3,787 |

With counters, two shards serve fewer requests than one did, because
they fight over the cache lines. With bytes set only once, two shards
keep 80% to 85% of the speed that they have without coverage. Shoal's tests, which run it on two
shards, took 55 seconds with counters, 31 with bytes set once, and 29
without coverage.

Bytes give up two things that counters give. One is how many times
each line ran: `llvm-cov show` reports 1 for every line that ran. The
other is [*branch coverage*]{index="testing!code coverage!branch" .main}, whether each condition in an `if` was both
true and false, which `llvm-cov` then doesn't report at all. That's
because Clang doesn't give every branch a counter of its own: it
computes how many times a condition was false by subtracting, from how
many times the `if` ran, how many times the condition was true. Bytes,
which only say whether code ran, can't be subtracted, so Clang 22
records no branches with them. Also, both
`-mllvm` options are LLVM's own settings, not documented options of
Clang, so a new version of Clang may change them; we used
Clang 22. Clang's other kind of coverage, `-fsanitize-coverage`, made for
fuzzers, is also cheap. But it records which pieces of the optimized
code ran, and finds their source lines only through the debug
information, so in an optimized build, where the compiler merged or
removed pieces of code, it can't say as exactly which lines ran.

**Coverage has nothing to do with the build's checks.** A coverage
build can be any build: it tells which code ran, not whether it
ran correctly, so the `debug` build's shuffling and sanitizers add
nothing to it, and its slowness only makes the tests take longer. The
build above is Shoal's ordinary optimized one.

A line that no test runs is a question, not necessarily a fault: most of
Shoal's are the handling of errors that tests don't make happen, such as
a short write to the log, the kind of code that the error injection
earlier in this chapter is for. But some are a test that's missing.
`llvm-cov show` prints a file's source, with each line preceded by its
number and by how many times it ran, which with bytes is 1 or 0, and
empty for a line with no code. Here it shows part of Shoal's rewrite of
its log (we removed some of the source's indentation, to fit the page):

```
$ llvm-cov show build-coverage/shoal -object build-coverage/shoal_unit_tests \
      -instr-profile shoal.profdata commands.cc
...
 1529|      1|size_t position = 0;
 1530|      1|do {
 1531|      1|    position = data.scan(position, [this] (auto& element) {
 ...
 1536|      1|    if (rewriting->uncommitted() >= max_uncommitted) {
 1537|       |        // Written, but not flushed: the new log must be durable
 1538|       |        // only when it replaces the old one, and hand_over()
 1539|       |        // commits it then.
 1540|      0|        co_await rewriting->write();
 1541|      1|    } else {
 1542|      1|        co_await coroutine::maybe_yield();
 1543|      1|    }
 1544|      1|} while (position != 0 && !stopping.abort_requested());
...
```

Line 1540 never ran. It writes the new log before the rewrite is done,
when more than a megabyte of it waits in memory, and no test rewrote a
log that large (exercise 5).

## Fuzzing {index="testing!fuzzing"}

A test checks the inputs that its author thought of. Shoal's unit test
of its parser cuts a request at every possible place, but it's still
one input, which we chose. A server's parser gets whatever its clients
send, cut into buffers wherever the network happened to cut it, and its
bugs hide in combinations that nobody thought to write a test for: a
buffer that ends between a `\r` and its `\n`, or in the middle of a
length, or just after a request that was refused.

A [*fuzzer*]{index="fuzzer" .main} looks for those combinations.
[libFuzzer]{.index}, which is part of Clang, calls a function of the
program again and again, each time with an input that it made by
changing an earlier one: flipping bits, inserting and erasing bytes,
splicing two inputs together. It also measures each input's code
coverage, which parts of the program it ran, as the previous section
measured the tests', and keeps the inputs that ran something that no
earlier input ran, so that its next changes start from them. In this
way it works its way into the program, thousands of inputs a second,
for as long as it's allowed to run, until the function crashes, a
sanitizer reports a bug, or a check that the function makes fails. Then
it saves the input that did it, which is a ready reproducer of the bug.

### A fuzz test of Shoal's parser

The function that libFuzzer calls is `LLVMFuzzerTestOneInput()`, with
the input's bytes. Crashes and the sanitizers' reports come for free,
but a fuzz test finds more bugs if it can also tell whether a result is
correct, without knowing what the correct result is. A common way to do
that is to compute the same thing in two ways that must agree. For a
parser of a stream there's a natural pair: parsing the input in one
buffer, and parsing it cut into small buffers. Shoal's parser must find
the same requests, and the same error, either way. This is Shoal 16's
fuzz test, in `resp_fuzz.cc`:

```{.cpp include="shoal/v16/resp_fuzz.cc" snippet="fuzz-check"}
```

`parse()` is like the unit test's helper, but it also returns the
protocol error that ended the input, if one did, and its memory
semaphore has only a megabyte, so that a large length after a `$` makes
the parser refuse the request, rather than allocate up to half a
gigabyte.

Why buffers of 1 to 8 bytes? Buffers of one byte end after every byte
of the input, so the parser meets the end of a buffer at every place
where one can be. But such a buffer never holds the end of one part of
a request together with the beginning of the next, as a real buffer
usually does, and buffers of 2 to 8 bytes do. Cutting the input in two
at every place, as the unit test does, would test both too, but it
would parse an input of 200 bytes 200 times. With the eight sizes, each
input is parsed only nine times, counting the parse in one buffer, so
libFuzzer can try more inputs.

The parser needs a reactor: it reads an `input_stream`, waits on a
semaphore, and returns futures. But libFuzzer gives the program its
`main()`, and calls `LLVMFuzzerTestOneInput()` in its own thread, where
no reactor runs. Seastar's own fuzz test, of `sstring`, doesn't need
one, and Seastar's documentation of fuzzing is about such code. But a
Seastar application's interesting code usually does need a reactor, and
it can be fuzzed too: the reactor can run in a thread of its own, as
Seastar's testing library runs it for unit tests.
[`testing::global_test_runner()`]{index="`seastar::testing::global_test_runner()`" .main},
from `<seastar/testing/test_runner.hh>`, starts it, and its `run_sync()` gives the reactor a function that
returns a future, and waits until that future resolves. The reactor
starts in `LLVMFuzzerInitialize()`, which libFuzzer calls, if the
program defines it, once before the first input:

```{.cpp include="shoal/v16/resp_fuzz.cc" snippet="fuzz-main"}
```

Two parts of this code are there because the reactor and libFuzzer
share one program:

- **libFuzzer must get the crash signals.** It saves the input that
  crashed the program from its handlers of the signals of a crash, such
  as `SIGABRT`, which `abort()` raises. But when the reactor starts, it
  installs its own handlers, which print a backtrace and kill the
  program, and libFuzzer, which installs its handlers after
  `LLVMFuzzerInitialize()`, doesn't replace another's. And the test
  runner blocks most signals in the thread that starts it, so that only
  the reactor handles them, and the reactor's thread, which starts from
  there, inherits that. Without putting back the old handlers and
  unblocking the signals, a failed check would kill the program without
  saving the input that failed it.
- **A false leak must be suppressed.** After an input that allocated
  more memory than it freed, libFuzzer asks LeakSanitizer to look for
  leaks, while the reactor runs, unlike LeakSanitizer's usual check at
  the program's exit, after the reactor stopped. A running reactor has a
  queue through which other threads send it work, a
  `boost::lockfree::queue`, which keeps a tag in its pointers' high
  bits, so LeakSanitizer doesn't recognize them as pointers, and reports
  the queue's memory as leaked.
  [`__lsan_default_suppressions()`]{index="`__lsan_default_suppressions()`"}
  tells LeakSanitizer to ignore it. Redpanda suppresses the same report.

### Building and running it

The fuzz test is built with Clang, against a Seastar built in its
[`fuzz` mode]{index="build modes!fuzz"} (by `./configure.py
--mode=fuzz --compiler=clang++`, and installed, here, in
`$HOME/seastar-install-fuzz`). This mode is the `sanitize` build, with
its sanitizers, its extra checks and the system's allocator that
AddressSanitizer needs, plus the code that measures coverage for
libFuzzer, which the compiler option `-fsanitize=fuzzer-no-link` adds.
Seastar passes that option on to the code of a program built against it,
so Shoal's coverage is measured too. Shoal's `CMakeLists.txt` builds the
fuzz test only when it's asked to:

```{.cmake include="shoal/v16/CMakeLists.txt" snippet="fuzz"}
```

The program links with `-fsanitize=fuzzer`, which adds libFuzzer
itself, and its `main()`. `Sanitizers::fuzzer` is the target through
which Seastar passes its option on; Seastar's installed package should
define it, but doesn't yet, so Shoal defines it if it's missing. As
with the `debug` build, Shoal is built in Seastar's mode, `Fuzz`:

```
$ cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Fuzz \
    -DSHOAL_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_PREFIX_PATH=\
"$HOME/seastar-install-fuzz;$SEASTAR_SRC/build/fuzz/_cooking/installed"
$ cmake --build build-fuzz --target shoal_resp_fuzz
```

Left to itself, libFuzzer starts from an empty input, and knows nothing
of the protocol: it can discover a request only by chance, one change
at a time. The first steps came quickly. An input that starts with a
`*` runs the code that reads an array's count, which no earlier input
ran, so libFuzzer kept the first such input, within a second; a digit
and a newline after the `*` ran more new code, and so did a `$` after
them, and after 18 seconds libFuzzer had an input that started with
`*3`, a newline and a `$`. But a request needs much more: after each
`$`, a length, a `\r\n`, an argument exactly as long as the length
says, and another `\r\n`. Each step is a guess, of which of the
hundreds of inputs that libFuzzer kept to change, where, and to what,
and in three minutes on our machine, about 240,000 inputs, it never got
past that `$`. Almost all the inputs it kept didn't start with a `*`,
and the parser read them as inline requests, words on a line. The
length is the hardest step: libFuzzer doesn't know that the number
after the `$` says how many bytes follow, so an argument of the right
length comes only by luck. Fuzzers are bad at such fields, whose value
depends on other parts of the input. Two of libFuzzer's options help:

- **A dictionary**, `fuzz/resp.dict`, lists pieces of the protocol, here
  `"*"`, `"$"` and `"\x0D\x0A"` (`\r\n`), which libFuzzer inserts into
  its inputs.
- **Seeds**, in `fuzz/seeds`, are valid inputs to start from: here a
  `GET`, and a pipeline of a `SET` and a `PING`. libFuzzer changes them
  as it changes its own inputs, including numbers written in digits, so
  that a `$3` can become a much larger length.

The first directory on the command line is the [*corpus*]{index="fuzzer!corpus" .main}: libFuzzer
reads the inputs it kept in an earlier run from it, and saves the new
ones it keeps there. `-max_len` limits the inputs' length, since each
input is parsed nine times, and a parser's bugs usually show in short
inputs. Without `-max_total_time`, it runs until it finds a bug, or
until it's stopped. We ran it for ten minutes (and cut the ends of its
output's lines):

```
$ mkdir corpus
$ build-fuzz/shoal_resp_fuzz corpus fuzz/seeds -dict=fuzz/resp.dict \
      -max_len=256 -max_total_time=600
...
INFO: seed corpus: files: 2 min: 22b max: 41b total: 63b
#3      INITED cov: 1335 ft: 1839 corp: 2/63b exec/s: 0
#4      NEW    cov: 1401 ft: 1984 corp: 3/104b lim: 41 exec/s: 0
#5      NEW    cov: 1542 ft: 2402 corp: 4/145b lim: 41 exec/s: 0
#6      NEW    cov: 1542 ft: 2404 corp: 5/186b lim: 41 exec/s: 0
...
#65536  pulse  cov: 1805 ft: 6803 corp: 328/14524b lim: 132 exec/s: 2048
...
#524288 pulse  cov: 1982 ft: 8307 corp: 485/39Kb lim: 256 exec/s: 1094
...
#633222 DONE   cov: 1982 ft: 8310 corp: 488/39Kb lim: 256 exec/s: 1053
```

Each line starts with the number of inputs run so far. `NEW` marks an
input that libFuzzer kept, and `pulse` lines come now and then. `cov`
counts the connections between pieces of code that the inputs ran, in
the whole program, including Seastar's code, whose coverage is
measured too;
`ft` counts finer distinctions, such as how many times each ran; `corp`
gives the number and size of the inputs kept; and `lim` is the inputs'
length limit, which libFuzzer raises slowly up to `-max_len`. In ten
minutes, it ran 633,222 inputs, about a thousand a second, and found
no bug.

How much of the parser did it reach? A build with coverage, as the
previous section built, can run the inputs that libFuzzer kept, once
each (`-runs=0` runs only the corpus). They ran three quarters of
`resp.cc`'s lines, and all of the parser's except a few, among them
the admission of large arguments and the refusal of the requests that
need more memory than the semaphore has. Apart from a report of an
internal error, which should never run, every line they missed needs an
input longer than 64 KB, which `-max_len=256` didn't allow: a line
of more than 64 KB, a second argument after an admitted large one, or
the end of a refused argument longer than the megabyte. A larger
`-max_len` would let libFuzzer make such inputs, but each of them would
take much longer to parse nine times.

To see what a bug looks like, we planted one in the parser. It strips
the `\r` at the end of an inline request by looking at the character
before the `\n` in the current buffer, which is wrong when the `\r`
came at the end of the previous buffer. Shoal's unit tests, which have
no inline request, don't notice. libFuzzer, whose seeds have no inline
request either, found the bug in three runs out of three, after 13 to
91 inputs, in less than a second. This is one of those runs, with the
same command as above:

```
...
#11     NEW    cov: 1568 ft: 2979 corp: 9/260b lim: 41 exec/s: 0
#13     NEW    cov: 1568 ft: 2980 corp: 10/299b lim: 41 exec/s: 0
different in buffers of 1 bytes
==132148== ERROR: libFuzzer: deadly signal
...
+3\015\012\015\012$1\015\012k\015\012$1\015\012v\015\012*1\015\012$4\015\012
artifact_prefix='./'; Test unit written to ./crash-1c7521d28fa976e4352c4020e
```

The input that failed is in the file `crash-1c75...`, and libFuzzer
also printed it, with octal escapes. Running the program with that
file, instead of a directory, runs just that input, which is how to
reproduce the bug, in a debugger if needed. And with
`-minimize_crash=1`, libFuzzer looks for a shorter input that fails in
the same way, by erasing and changing parts of it. From the 37 bytes of
`crash-1c75...`, it got down to two, `\r\n`, in 7 seconds. Then it
spent 10 minutes, its default time limit, running over four million
inputs of one byte: its changes are random, so it doesn't notice that
it has already tried all 256 of them. A shorter `-max_total_time` ends
the search sooner. In one buffer,
that's an empty line, which is no request; in buffers of one byte, the
parser returns a request whose only word is `\r`.

Neither of the large Seastar applications fuzzes much. ScyllaDB has no
fuzz tests. Its tests make random inputs of their own, such as random
schemas and data (`random_schema` and `random_mutation_generator`), and
Raft's `randomized_nemesis_test` runs a cluster through random failures;
but these tests choose their inputs blindly, without libFuzzer's
measuring of each input's coverage. Redpanda has five libFuzzer
tests: of its buffers (`iobuf`), its serialization format (`serde`), a
radix tree, a compressed store of segments' metadata, and its store of
access-control lists (`acl_store`). The last needs a reactor, and runs
it, as Shoal's test does, in a thread of its own, with libFuzzer's
signal handlers restored. Its build runs each of these tests, for 30 or
60 seconds, when it's configured for fuzzing.

## Benchmarks {index="testing!benchmarks"}

A *benchmark* measures, rather than checks. Seastar's `perf_tests`
library runs a function again and again, in a reactor, for a while, and
reports the time of each call, and what the CPU did for it; a program
links it as `seastar_perf_testing`. Shoal 16 has two, in `perf_tests.cc`, written with
[`PERF_TEST`]{index="`PERF_TEST`" .main} and
[`PERF_TEST_F`]{index="`PERF_TEST_F`" .main}, from
`<seastar/testing/perf_tests.hh>`:

```{.cpp include="shoal/v16/perf_tests.cc" snippet="perf-parse"}
```

```{.cpp include="shoal/v16/perf_tests.cc" snippet="perf-table"}
```

`PERF_TEST_F`'s class is a fixture, whose constructor runs once, before
the test's calls, which are calls of a member function of a class
derived from it.
[`perf_tests::do_not_optimize()`]{index="`perf_tests::do_not_optimize()`"}
keeps the compiler
from dropping a computation whose result nobody uses. And the test
returns how many things it did, so that each is timed.

By default, `perf_tests` runs each test five times, for a second each
time, and a test whose future is ready immediately, as both of these are, is
called again and again for that whole second, without yielding. The reactor's stall detector,
which [chapter](#ch:stalls) explained, would report that, every time, so
we raise its threshold to two seconds. And we keep only the columns that
the text below discusses (the others are the iterations, the tasks, and
the library's own overhead):

```
$ build/shoal_perf_tests -c1 -m1G --blocked-reactor-notify-ms 2000 \
    --columns runtime,allocs,inst,cycles
single run iterations:    0
single run duration:      1.000s
number of runs:           5
number of cores:          1
random seed:              2111200820
start/stop overhead:      2.218µs (3.753µs)

test                           runtime     allocs       inst     cycles
resp.parse_pipeline    41.79ns ± 0.13%      2.120    1046.34      191.6
table_fixture.find     73.77ns ± 1.04%      0.000     158.69      338.2
```

The columns are the time of each request or lookup, with its spread over
the runs, then its allocations, and its instructions and cycles, which
the library counts with the CPU's counters. A lookup in a table of a
million keys takes 74 ns, most of it a miss in the CPU's cache: the same
lookup of keys that stay in the cache, as our first version of the test
did, without `next`, took 12.4 ns, with the same 159 instructions. (Each
number is the best of three runs.) Run benchmarks without
`--overprovisioned`, unlike the tests above: a benchmark wants its
shards pinned to their cores, and a shard that sleeps when it's idle
takes longer to wake up. [Chapter](#ch:talking-between-shards) measured
a call to another shard at 950 nanoseconds, and at 5,355 with idle
polling turned off, as `--overprovisioned` turns it off. ScyllaDB has 53 such benchmarks, of its
own parts.

## Exercises

1. Add a unit test of `BLPOP`: one call of `execute()` blocks, waiting
   for a key, and another, an `LPUSH` to that key, wakes it up. How does
   the test make sure that the `BLPOP` waits before the `LPUSH` comes?

2. Write a small Seastar program that works in a `release` build and
   fails in a `debug` build, because it relies on the order in which two
   fibers run. Then make it correct.

3. Write a fuzz test of Shoal's `key_table`: interpret the input as a
   sequence of operations, insertions, lookups and erasures of keys,
   apply them to a `key_table` and to a `std::unordered_map`, and check
   that the two always agree. How many different keys should it use?

4. Add a benchmark of `execute_here()` executing a `GET` of a key that
   exists. Which takes longer, parsing a request or executing it?

5. Write a test that makes Shoal rewrite a log large enough for the
   rewrite to write its new log before it's done, which, as the section
   on coverage found, no test did, and check with a coverage build that
   the code now runs.
