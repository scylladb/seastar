# Coordination {#sol:coordination}

## Exercise 1

The solution is a patch to Shoal version 6,
`examples/solutions/shoal-brpop.patch`. Its tests came first, and pass
against Valkey:

```{.python include="examples/solutions/shoal-brpop.patch" file="test_solutions.py"}
```

They answer the exercise's question. Clients blocked on the same key are
served in the order in which they blocked, whichever command each one
used, and each takes the element at its own end of the list: when a
client blocked in `BRPOP` and then one blocked in `BLPOP` wait for a key,
and another client pushes `a`, `b` and `c`, the first gets `c`, the last
element, the second gets `a`, the first, and `b` stays in the list. With
the `BLPOP` client blocked first, they get the same elements: the order
decides who is served first, and the command decides from which end.

So a waiting client must remember which end it pops from, and
`blocked_pop` gets one more member:

```{.cpp include="examples/solutions/shoal-brpop.patch" file="commands.hh" snippet="blocked-pop"}
```

`serve_blocked()`, which gives the elements of a push to the waiting
clients, takes each element from the end that its waiter asked for:

```{.cpp include="examples/solutions/shoal-brpop.patch" file="commands.cc" snippet="serve-blocked"}
```

And `BLPOP` becomes `bpop()`, with a parameter that says which end to
pop from, both when the list has an element immediately, and in the
`blocked_pop` it waits with; `BLPOP` and `BRPOP` call it:

```{.cpp include="examples/solutions/shoal-brpop.patch" file="commands.cc" snippet="blpop"}
```

with one more line in the table of commands:

```cpp
    {"brpop", {.arity = -3, .run_long = brpop}},
```

Everything else, the timeout, the client hanging up, and the lines of
waiting clients for each key, is shared. With these, all 72 tests pass,
against Valkey and against the patched Shoal.

## Exercise 2

The patch `examples/solutions/shoal-all-args-wait.patch` changes only
`admit()`, so that every admission waits for its units:

```{.cpp include="examples/solutions/shoal-all-args-wait.patch" file="resp.cc" snippet="admit"}
```

This client sends three requests simultaneously, each an `RPUSH` of two
elements of 40 MB, on connections of its own:

```{.python source="examples/solutions/coordination-ex2.py"}
#!/usr/bin/python3
# Chapter 10, exercise 2: three clients, each on a connection of its own,
# simultaneously send an RPUSH of two elements of 40 MB. Prints what each one
# got within 10 seconds. Usage: coordination-ex2.py PORT
import socket
import sys
import threading

port = int(sys.argv[1])
size = 40 << 20                 # 40 MB, in bytes
replies = [None] * 3


def send(i):
    chunk = b'x' * (1 << 20)
    try:
        with socket.create_connection(('localhost', port)) as s:
            s.settimeout(10)
            s.sendall(b'*4\r\n$5\r\nRPUSH\r\n$4\r\nlist\r\n')
            for _ in range(2):
                s.sendall(b'$%d\r\n' % size)
                for _ in range(size // len(chunk)):
                    s.sendall(chunk)
                s.sendall(b'\r\n')
            replies[i] = s.recv(100)
    except OSError as e:
        replies[i] = e


threads = [threading.Thread(target=send, args=(i,)) for i in range(3)]
for t in threads:
    t.start()
for t in threads:
    t.join()
for i, reply in enumerate(replies):
    print(f'client {i}: {reply!r}')
```

With `--max-request-memory 104857600`, 100 MB, none of the three got a
reply in 10 seconds; each client's send timed out, because Shoal had
stopped reading. Shoal version 6 replied immediately: one client got `:2`,
the list's length after its push, and the two others got the error
`not enough memory for the request`.

The three requests deadlocked. Each request's first element waited for
40 MB of units; two of them got theirs, and hold 80 MB of the 100 MB,
and the third waits for its first 40 MB. Then each of the first two
reached its second element, and waited for 40 MB more, while holding
its first 40 MB. Only 20 MB are left, and every request waits for 40 MB:
the third for units that the first two hold, and each of the first two
for units that the other one holds, and the third would. Nobody can go
on, so nobody will give back what it holds. Each request alone needs
only 80 MB, less than the limit, and two requests alone would have
deadlocked too.

That's the classic condition for a deadlock: waiting for a resource
while holding another of the same kind, which others wait for. Version
6 breaks it with the rule that the exercise asked to change: only a
request's *first* admission waits, when the request holds nothing
yet. A later argument takes its units only if they're free, and
otherwise the request is rejected, and gives back what it holds. So a
request that holds units never waits for more. Here, the first request
to reach its second element finds only 20 MB free, and is rejected.
Its 40 MB go to the third request, which was waiting for its first
element. The other request that had its first 40 MB then finds only
20 MB free, and is rejected too. The third gets the 40 MB that this
rejection frees for its second element, and finishes. One success
instead of three is the price of never deadlocking; a request could
also announce all its arguments' sizes first and wait once for the
total, but RESP doesn't announce them.

## Exercise 3

`withdraw.cc`, with `withdraw_safely()` holding a `std::mutex`:

```{.cpp source="examples/solutions/coordination-ex3.cc"}
// Chapter 10, exercise 3: withdraw.cc, with withdraw_safely() holding a
// std::mutex, instead of a semaphore's unit, across its co_await.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/sleep.hh>
#include <seastar/coroutine/all.hh>
#include <chrono>
#include <mutex>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

int balance = 100;

// Writes a record of the withdrawal to a log, which takes a moment.
future<> log_withdrawal(int amount) {
    co_await sleep(1ms);
}

// Withdraws an amount, if the balance allows it, and returns whether it did.
future<bool> withdraw(int amount) {
    if (balance < amount) {
        co_return false;
    }
    co_await log_withdrawal(amount);
    balance -= amount;
    co_return true;
}

// A lock of threads: only one withdrawal at a time may check and update
// the balance.
std::mutex account_lock;

future<bool> withdraw_safely(int amount) {
    std::lock_guard held(account_lock);
    if (balance < amount) {
        co_return false;
    }
    co_await log_withdrawal(amount);
    balance -= amount;
    co_return true;
}

future<> twice(future<bool> (*how)(int), const char* name) {
    balance = 100;
    auto [first, second] = co_await coroutine::all(
        [how] { return how(80); }, [how] { return how(80); });
    std::println("{}: {} of 2 withdrawals done, balance {}", name,
                 int(first) + int(second), balance);
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        co_await twice(withdraw, "withdraw");
        co_await twice(withdraw_safely, "withdraw_safely");
    });
}
```

It printed the first line, `withdraw: 2 of 2 withdrawals done, balance
-60`, and then hung, its thread asleep. `kill`, which sends SIGTERM,
didn't end it; only `kill -KILL` did. (With the output
redirected to a file, even the first line was lost, still in
`std::println()`'s buffer when the program was killed; `stdbuf -oL`
shows it.)

The first call of `withdraw_safely()` locks the mutex, and then, at its
`co_await`, returns to the reactor, still holding it: the lock is held
by the shard's thread, not by the coroutine, and the thread goes on to
run other work. The other work is the second call, which, on the same
thread, tries to lock the same mutex. A `std::mutex` doesn't know about
coroutines: it blocks the thread until the lock is free, and the thread
that would free it is the one blocked. (Locking a `std::mutex` that the
same thread already holds is, by the standard, undefined behavior; in
practice, the thread waits for itself forever.) The first coroutine
would unlock it when it resumes, but resuming it is the reactor's job,
on this very thread.

SIGTERM doesn't help, for the same reason. Seastar's signal handler
doesn't stop the program by itself: it only notes that the signal
arrived, and the reactor, the next time it polls, runs the function that
the application registered for it, which for `app_template` starts a
clean stop. The reactor never polls again, so nothing runs that
function. That's why a Seastar program must never block its thread:
everything on the shard, even the response to signals, waits for it.
A semaphore of one unit, or Seastar's `shared_mutex`, does the job,
because waiting for it is a future, which gives the thread back to the
reactor.

## Exercise 4

`gate.cc`, with the gate destroyed, without `close()`, while a save
holds it:

```{.cpp source="examples/solutions/coordination-ex4.cc"}
// Chapter 10, exercise 4: gate.cc, with the gate destroyed, without
// close(), while a save in the background still holds it.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/sleep.hh>
#include <chrono>
#include <print>

using namespace seastar;
using namespace std::chrono_literals;

// Saves a file in the background. The holder, a parameter, lives in the
// coroutine's frame until the coroutine ends, and until then, the gate
// counts this work.
future<> save(int i, gate::holder) {
    co_await sleep(i * 10ms);
    std::println("saved file {}", i);
}

future<> run() {
    {
        gate background;
        (void)save(1, background.hold());
        std::println("destroying the gate, without close()");
    }
    co_await sleep(50ms);
    std::println("done");
}

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, run);
}
```

Both builds stopped immediately, at the end of the block that destroys the
gate, with the same message, and exit status 134:

```
.../seastar/core/gate.hh:105: virtual seastar::gate::~gate(): Assertion
`!_count && "gate destroyed with outstanding requests"' failed.
Aborting on shard 0, in scheduling group main. Backtrace: ...
```

(The line `destroying the gate, without close()` didn't appear: it was
still in the buffer of the standard output, which an abort doesn't
flush.) The assertion is in the gate's destructor, which Seastar checks
in every build, not only in `debug` mode.

Letting the save go on would be worse. The save's `gate::holder` points
to the gate, and when the save ends, 10 milliseconds later, the holder's
destructor tells the gate that one holder fewer is left, by changing the
gate's count, in memory that is no longer the gate's. In a `release`
build, that's a write to freed memory, which corrupts whatever object
has since been put there, and the program fails later, somewhere else,
or not at all, for a while. A `debug` build would catch the write,
with AddressSanitizer, but only when the save ends, long after the
mistake, in code that did nothing wrong. The assertion stops the program
at the mistake itself, the destruction of a gate whose work isn't done,
with a backtrace that points to it: the cheapest moment to find a
lifetime bug.

## Exercise 5

This client subscribes three clients that never read, and then
publishes 1,000 messages of 100 KB, waiting at most 15 seconds for each
reply:

```{.python source="examples/solutions/coordination-ex5.py"}
#!/usr/bin/python3
# Chapter 10, exercise 5: three subscribers that never read, and a
# publisher of 1,000 messages of 100 KB. Prints how many PUBLISHes were
# done, in how long, and the last reply, waiting at most 15 seconds for
# each. Usage: coordination-ex5.py PORT
import socket
import sys
import time

port = int(sys.argv[1])
subscribers = []
for _ in range(3):
    s = socket.create_connection(('localhost', port))
    # A small receive buffer, so that little of what Shoal sends fits.
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.sendall(b'*2\r\n$9\r\nSUBSCRIBE\r\n$2\r\nch\r\n')
    subscribers.append(s)
time.sleep(0.3)
publisher = socket.create_connection(('localhost', port), timeout=15)
message = b'x' * 100000
command = b'*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$%d\r\n%s\r\n' % (
    len(message), message)
done = 0
reply = b''
start = time.time()
try:
    for _ in range(1000):
        publisher.sendall(command)
        reply = b''
        while not reply.endswith(b'\r\n'):
            reply += publisher.recv(100)
        done += 1
except OSError as e:
    print(f'stopped: {e!r}')
print(f'{done} of 1000 PUBLISHes done in {time.time() - start:.1f} s,',
      f'the last reply {reply!r}')
```

Against Shoal version 6, with `--pubsub-max-total-pending 10000000`,
51 `PUBLISH`es were done, and then the publisher waited, until the client
gave up after 15 seconds. No subscriber was disconnected.

The publisher waits for units of the semaphore that limits the memory of
all the waiting messages, 10 MB, and the units come back only when
subscribers read their messages, which these never do. The
per-subscriber limit, which disconnects a subscriber that is too far
behind, is 32 MB by default, and none of the subscribers ever got near
it: the total limit, divided among three subscribers, stopped the
publisher first, at a few MB each. The first 51 messages got through
because Shoal's units are given back when a message is written to the
socket, and the kernel's socket buffers took some of them. So two
limits that each make sense block each other: the total limit stops the
publisher before the per-subscriber limit can find a culprit, and the
publisher waits forever.

The patch `examples/solutions/shoal-publish-timeout.patch` gives the wait a
timeout of a second, after which it disconnects the subscriber that is
furthest behind, and waits again:

```cpp
    // Don't wait forever: when the wait takes longer than a second,
    // disconnect the subscriber that is furthest behind, whose messages
    // hold the units, and wait again.
    semaphore_units<> units;
    while (true) {
        try {
            units = co_await get_units(
                _memory, std::min(cost * subscribers, _memory_limit),
                std::chrono::seconds(1));
            break;
        } catch (semaphore_timed_out&) {
            disconnect_slowest();
        }
    }
```

```{.cpp include="examples/solutions/shoal-publish-timeout.patch" file="pubsub.cc" snippet="disconnect-slowest"}
```

Now all 1,000 `PUBLISH`es were done, in 3.1 seconds, and Shoal logged
three disconnections, of subscribers with 3.3, 4.9 and 9.9 MB of unsent
messages. Each took one second of waiting: the publisher waited a
second, disconnected the subscriber furthest behind, whose messages then
gave their units back, and went on until the total limit stopped it
again, this time with two subscribers, and then with one. After the
third, nobody was subscribed, and the remaining `PUBLISH`es replied `0`
immediately. The patched Shoal passes all of version 6's 68 tests.

A timeout is a blunt cure: it disconnects a subscriber after a second,
whether it's stuck or only slow, and makes every publisher wait that
second first. But it turns a wait that could last forever into one that
can't, which is what matters here. A finer design would notice the
problem without waiting, for example by disconnecting the subscriber
furthest behind as soon as the total limit is reached. Redis limits each
subscriber's unsent messages, with `client-output-buffer-limit`, but not
their total, and so doesn't have this problem, at the price of letting
the total grow with the number of subscribers.
