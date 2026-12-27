# Clean shutdown {#sol:clean-shutdown}

## Exercise 1

```{.bash source="examples/solutions/clean-shutdown-ex1.sh"}
#!/bin/bash
# Chapter 12, exercise 1: starts Shoal versions 6 and 7 in the background,
# with &, sends each kill -INT a second later, and tells whether it
# stopped. SHOAL6 and SHOAL7 name the two programs.
for shoal in "$SHOAL6" "$SHOAL7"; do
    $shoal -c1 -m512M --overprovisioned --port 6597 > /dev/null 2>&1 &
    pid=$!
    sleep 1
    grep SigIgn /proc/$pid/status
    kill -INT $pid
    sleep 1
    if kill -0 $pid 2>/dev/null; then
        echo "$shoal: still running after SIGINT"
        kill -KILL $pid
        wait $pid 2>/dev/null
    else
        wait $pid
        echo "$shoal: stopped, with exit status $?"
    fi
done
```

With `SHOAL6` and `SHOAL7` naming the two versions' programs, it
printed:

```
SigIgn:	0000000000000006
.../shoal/v6/shoal: still running after SIGINT
SigIgn:	0000000000000004
.../shoal/v7/shoal: stopped, with exit status 0
```

`SigIgn` is a mask of the signals that the process ignores, with bit
*n* − 1 for signal *n*. Version 6's 6 is bits 1 and 2, signals 2 and 3:
`SIGINT` and `SIGQUIT`. A shell that runs a script, without job control,
starts each background job with those two signals ignored, so that a
Ctrl-C meant for the script doesn't stop its background jobs too, and a
program inherits that setting. Version 6 sets
`auto_handle_sigint_sigterm` to `false`, so neither Seastar nor Shoal
installs a handler for `SIGINT`, the inherited "ignore" stays, and `kill
-INT` does nothing. Version 7 installs its own handler, with
`handle_signal()`, and installing a handler replaces the "ignore": its
mask is 4, only `SIGQUIT`, and `kill -INT` stops it cleanly. (Version 6
would have stopped on `kill`, which sends `SIGTERM`, a signal that the
shell doesn't ignore.)

## Exercise 2

`periodic.cc`, without the `try` and `catch`:

```{.cpp source="examples/solutions/clean-shutdown-ex2.cc"}
// Chapter 12, exercise 2: periodic.cc, without the try and catch around
// sleep_abortable(), so that sleep_aborted ends the coroutine.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

void save_snapshot() {
    std::println("saved a snapshot");
}

// Saves a snapshot every second, until stopping is requested.
future<> save_periodically_slow(abort_source& stopping, gate::holder) {
    while (true) {
        co_await sleep(1s);
        if (stopping.abort_requested()) {
            co_return;
        }
        save_snapshot();
    }
}

// The same, but a request to stop ends the wait, with an exception.
future<> save_periodically(abort_source& stopping, gate::holder) {
    while (true) {
        co_await sleep_abortable(1s, stopping);
        save_snapshot();
    }
}

// Saves a snapshot whenever there are changes, until stopping is requested.
// A condition variable's wait doesn't take an abort source, so a
// subscription wakes the wait instead.
future<> save_changes(abort_source& stopping, gate::holder,
                      condition_variable& changed) {
    auto wake = stopping.subscribe([&changed] () noexcept {
        changed.broadcast();
    });
    while (!stopping.abort_requested()) {
        co_await changed.wait();
        if (!stopping.abort_requested()) {
            save_snapshot();
        }
    }
}

// Starts the work in the background, and a tenth of a second later, stops
// it, and measures how long the stop took.
template <typename Work>
future<> stop_after_a_while(const char* name, Work work) {
    abort_source stopping;
    gate background;
    (void)work(stopping, background.hold());
    co_await sleep(100ms);
    auto start = std::chrono::steady_clock::now();
    stopping.request_abort();
    co_await background.close();
    std::chrono::duration<double> took =
        std::chrono::steady_clock::now() - start;
    std::println("{}: stopping took {:.1f} seconds", name, took.count());
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        co_await stop_after_a_while("sleep()", save_periodically_slow);
        co_await stop_after_a_while("sleep_abortable()", save_periodically);
        condition_variable changed;
        co_await stop_after_a_while("condition_variable",
                [&changed] (abort_source& stopping, gate::holder h) {
            return save_changes(stopping, std::move(h), changed);
        });
    });
}
```

It printed

```
sleep(): stopping took 0.9 seconds
WARN  ... seastar - Exceptional future ignored: seastar::sleep_aborted (Sleep is aborted), backtrace: ...
sleep_abortable(): stopping took 0.0 seconds
condition_variable: stopping took 0.0 seconds
```

and exited with status 0, in both a `release` and a `debug` build. The
stop is as quick as it was: the gate still closes immediately. Now
`sleep_aborted` ends `save_periodically()`, and a coroutine that ends
with an exception ends all the same: its frame is destroyed, with its
parameters, so the `gate::holder` is destroyed, and the gate counts one
holder fewer. That's why the chapter made the holder a parameter: it's
released however the coroutine ends. What's new is the warning. The
exception went into the coroutine's future, and `stop_after_a_while()`
started the work with `(void)`, so nobody looked at that future: when
it's destroyed, still holding an exception, Seastar logs it as ignored,
as [chapter](#ch:futures-and-promises) showed. The `catch` was the
coroutine's way of saying "an abort is how I'm meant to end", which
keeps the expected ending out of the log of unexpected ones.

## Exercise 3

```{.cpp source="examples/solutions/clean-shutdown-ex3.cc"}
// Chapter 12, exercise 3: subscribing to an abort source after the abort
// was requested.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <print>

using namespace seastar;

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] {
        abort_source as;
        as.request_abort();
        bool called = false;
        auto subscription = as.subscribe([&called] () noexcept {
            called = true;
        });
        std::println("subscription engaged: {}, function called: {}",
                     bool(subscription), called);
        return make_ready_future<>();
    });
}
```

It printed `subscription engaged: false, function called: false`. The
function isn't called, and `subscribe()` returns an empty subscription,
which converts to `false`: an abort source calls its subscribers only
when the abort is requested, and a function that subscribes later has
missed that moment, which won't come again. A caller that may subscribe
late must check `abort_requested()` itself, or test the subscription it
got.

In Shoal's `handle_connection()`, the subscription `stop_reading` shuts
down the connection's input when Shoal starts to stop, which ends the
loop that reads the client's requests. It comes before the first
`co_await`, and the accept loop checks `stopping` after each `accept()`,
so no stop can slip in between. If it came after a `co_await`, a stop
requested during that wait would find the connection not yet subscribed,
and its later `subscribe()` would get an empty subscription, without the
call. The connection would go on reading: for a client that sends
nothing, forever. Shoal's `connections.close()` would wait for it, and
the grace period wouldn't help, since giving up only stops writing, and
this connection isn't writing anything. Shoal would never stop.

## Exercise 4

The patch to Shoal version 7, `examples/solutions/shoal-second-signal.patch`,
changes only the signal handlers: the first signal requests `stopping`,
as before, and a second one requests `giving_up`, which the grace
period's timer would have requested later:

```{.cpp include="examples/solutions/shoal-second-signal.patch" file="main.cc" snippet="signals"}
```

A second request of the same abort source would do no harm, since
`request_abort()` does nothing the second time; the checks only keep the
log message for the case that needs it. Requesting `giving_up` early is
enough, because everything else is already there: each connection's
`stop_writing` subscription shuts down the output, the write that waits
for a client that doesn't read fails, the connection ends, and the
gate closes.

The patch's test, which passes against Valkey and against the patched Shoal,
sends two signals a tenth of a second apart, with a client that doesn't
read its replies, and expects the server to exit well within `./run`'s
grace period of a second:

```{.python include="examples/solutions/shoal-second-signal.patch" file="test_solutions.py"}
```

Against version 7 itself, it fails, as it should: version 7 exits only
when the grace period ends.

This script measures the exercise's case, with a grace period of 100
seconds:

```{.python source="examples/solutions/clean-shutdown-ex4.py"}
#!/usr/bin/python3
# Chapter 12, exercise 4: starts Shoal with --shutdown-grace 100, makes a
# client that never reads its replies, and tells how long Shoal takes to
# stop after one SIGINT, and after a second one, five seconds later.
# Usage: clean-shutdown-ex4.py SHOAL
import signal
import socket
import subprocess
import sys
import time

import redis

port = 6598
shoal = subprocess.Popen([sys.argv[1], '-c1', '-m1G', '--port', str(port),
                          '--shutdown-grace', '100'],
                         stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
time.sleep(1)
r = redis.Redis(port=port)
r.set('big', 'x' * 1000000)
lazy = socket.create_connection(('localhost', port))
lazy.sendall(b'*2\r\n$3\r\nGET\r\n$3\r\nbig\r\n' * 100)
r.ping()


def wait_for_exit(seconds):
    start = time.monotonic()
    try:
        status = shoal.wait(timeout=seconds)
        return f'exited with status {status} after ' \
               f'{time.monotonic() - start:.2f} s'
    except subprocess.TimeoutExpired:
        return f'still running after {seconds} s'


shoal.send_signal(signal.SIGINT)
print('the first SIGINT:', wait_for_exit(5))
if shoal.poll() is None:
    shoal.send_signal(signal.SIGINT)
    print('the second SIGINT:', wait_for_exit(10))
if shoal.poll() is None:
    shoal.kill()
    shoal.wait()
```

| | After the first `SIGINT` | After the second |
|---|---|---|
| Shoal version 7 | still running after 5 s | still running after 10 s |
| The patched Shoal | still running after 5 s | exited with status 0 after 0.03 s |

After one signal, both wait, as they should: the client has requests
whose replies Shoal can't write, and Shoal waits up to its grace period
for them. After the second, version 7 still waits out the 100 seconds,
while the patched Shoal gives up immediately, and exits cleanly, in 30
milliseconds: giving up is the same clean path as at the end of the
grace period, only earlier.

## Exercise 5

`periodic.cc`, without the subscription in `save_changes()`:

```{.cpp source="examples/solutions/clean-shutdown-ex5.cc"}
// Chapter 12, exercise 5: periodic.cc, without the subscription in
// save_changes() that wakes the condition variable's wait.
#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

void save_snapshot() {
    std::println("saved a snapshot");
}

// Saves a snapshot every second, until stopping is requested.
future<> save_periodically_slow(abort_source& stopping, gate::holder) {
    while (true) {
        co_await sleep(1s);
        if (stopping.abort_requested()) {
            co_return;
        }
        save_snapshot();
    }
}

// The same, but a request to stop ends the wait.
future<> save_periodically(abort_source& stopping, gate::holder) {
    while (true) {
        try {
            co_await sleep_abortable(1s, stopping);
        } catch (sleep_aborted&) {
            co_return;
        }
        save_snapshot();
    }
}

// Saves a snapshot whenever there are changes, until stopping is requested.
// Nothing wakes the condition variable's wait when stopping is requested.
future<> save_changes(abort_source& stopping, gate::holder,
                      condition_variable& changed) {
    while (!stopping.abort_requested()) {
        co_await changed.wait();
        if (!stopping.abort_requested()) {
            save_snapshot();
        }
    }
}

// Starts the work in the background, and a tenth of a second later, stops
// it, and measures how long the stop took.
template <typename Work>
future<> stop_after_a_while(const char* name, Work work) {
    abort_source stopping;
    gate background;
    (void)work(stopping, background.hold());
    co_await sleep(100ms);
    auto start = std::chrono::steady_clock::now();
    stopping.request_abort();
    co_await background.close();
    std::chrono::duration<double> took =
        std::chrono::steady_clock::now() - start;
    std::println("{}: stopping took {:.1f} seconds", name, took.count());
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        co_await stop_after_a_while("sleep()", save_periodically_slow);
        co_await stop_after_a_while("sleep_abortable()", save_periodically);
        condition_variable changed;
        co_await stop_after_a_while("condition_variable",
                [&changed] (abort_source& stopping, gate::holder h) {
            return save_changes(stopping, std::move(h), changed);
        });
    });
}
```

It printed the first two lines, for `sleep()` and `sleep_abortable()`,
and then hung, at the condition variable's case. `kill -INT`, the
signal that Ctrl-C sends, didn't stop it; only `kill -KILL` did.

`stop_after_a_while()` requested the abort, and then waited for the gate
to close, which waits for `save_changes()`. But `save_changes()` is
inside `changed.wait()`, and nothing will signal `changed`: nothing
changes, and the subscription that turned the abort into a
`broadcast()` is gone. The coroutine checks `stopping` only between
waits, so it never sees the request. An abort source isn't a signal that
reaches every waiting coroutine: it reaches only the operations that
were given it, such as `sleep_abortable()`, and the functions subscribed
to it. Anything else that waits, a condition variable, a semaphore
without an abort source, a read, must be connected to it by hand, or it
waits on.

Ctrl-C can't help either, for the reason the chapter gave: the program
uses `app_template`'s default handlers, which start Seastar's own
shutdown, and that shutdown first waits for the function given to
`run()`, which waits for the gate, which waits for `save_changes()`. The
program's own abort source has nothing to do with the signals: nothing
connects `SIGINT` to it, and if something did, it would only request an
abort that `save_changes()` doesn't hear.
