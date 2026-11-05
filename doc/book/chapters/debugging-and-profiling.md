# Debugging and profiling {#ch:debugging-and-profiling}

The earlier chapters of this part found bugs with tests, with the
`debug` build ([chapter](#ch:testing)), and with LeakSanitizer and
repeat tests ([chapter](#ch:memory-leaks)). This chapter is about the
tools for a program that misbehaves anyway: reading the backtraces that
Seastar prints, looking inside a running program, or a dead one, with
gdb, teaching gdb about Seastar, and finding where the time goes, with
`perf` and flame graphs. Most of these tools aren't Seastar's own, but a
Seastar program uses them in its own way: its work is split among
shards, each a thread, and among tasks, which no ordinary backtrace
shows.

## Backtraces {index="backtrace"}

Seastar prints backtraces in several places, as we saw in earlier
chapters: in a stall report ([chapter](#ch:stalls)), in an exception made by
`make_backtraced_exception_ptr()` ([chapter](#ch:errors)), in the
warning about an exceptional future that nobody looked at
([chapter](#ch:futures-and-promises)), and when the program crashes. All
are printed the same way, on one line. Here is a stall report of
[chapter](#ch:stalls)'s `gentle.cc`, which stalls on purpose, by
destroying a table of a million entries in one step:

```
Reactor stalled for 66 ms on shard 0, in scheduling group main. Backtrace: 0x4e01fe
0x491530 0x491a5d 0x491d09 /lib64/libc.so.6+0x19faf 0x42bcc6 0x42c70d 0x49f966 ...
0x42aa84 (BuildId: 484cad2890ae53ffc170ff2fd2d0a7d84c1da728)
```

Each number is the address of a function call that was in progress,
innermost first: a plain address is in the program, and
`/lib64/libc.so.6+0x19faf` is an offset in a shared library. The
[*BuildId*]{index="BuildId" .main} identifies the exact binary that printed it, since the same
addresses mean nothing in another build of the same program; `file`
prints a binary's BuildId, so a backtrace can be matched with the binary
that made it. Seastar prints addresses, which are cheap to collect, even
in a signal handler, rather than names, which the program would have to
look up in its debugging information.

[`seastar-addr2line`]{index="`seastar-addr2line`" .main}, in Seastar's
`scripts` directory, turns them into names. It reads text, a whole log
if need be, finds the backtraces in it, and decodes each with the
program given with `-e`:

```
$ seastar-addr2line -e gentle < stall.txt
Reactor stalled for 66 ms on shard 0, in scheduling group main. Backtrace:
[Backtrace #0]
void seastar::backtrace<...>(...) at include/seastar/util/backtrace.hh:86
seastar::backtrace_buffer::append_backtrace_oneline() at src/core/reactor.cc:861
...
seastar::internal::cpu_stall_detector::on_signal() at src/core/reactor.cc:1292
/lib64/libc.so.6: ELF 64-bit LSB shared object, x86-64, ...

?? at ??:0
std::__detail::_Hash_node<...>::_M_next() const at .../hashtable_policy.h:367
 (inlined by) std::__detail::_Hashtable_alloc<...>::_M_deallocate_nodes(...) at ...
 (inlined by) std::_Hashtable<...>::~_Hashtable() at .../hashtable.h:1902
 (inlined by) std::unordered_map<...>::~unordered_map() at .../unordered_map.h:112
 ...
 (inlined by) main::'lambda'()::operator()(...) (.actor) at gentle.cc:63
seastar::internal::coroutine_traits_base<void>::promise_type::run_and_dispose() ...
seastar::reactor::task_queue::run_tasks() at src/core/reactor.cc:2784
...
```

The first frames are the stall detector's own, which made the report.
Then comes the signal handler, in the C library, which has no debugging
information here, so it's `?? at ??:0`. And then comes the code that was
running when the signal came: the destructor of the `unordered_map`,
called at line 63 of `gentle.cc`, which is `t.reset()`. Lines that say
"inlined by" are functions that the compiler inlined into the next one,
so they have no address of their own; `seastar-addr2line` finds them in
the debugging information. Without it, the decoding has only names, from
the symbol table: built without `-g`, the same program's frames were
`gentle.cc:0`, with no line numbers, and one of them `?? at ??:0`.
Seastar's `release` mode is built with debugging information
(`RelWithDebInfo`), so Seastar's own frames decode, and so does a
program built, as Shoal is, as `RelWithDebInfo` too. A shared library
needs its own debugging information, which distributions install
separately, such as Fedora's `-debuginfo` packages.

In ordinary code, a backtrace tells how the program got where it is:
the function that failed, the function that called it, that function's
caller, and so on, up to `main()`. In asynchronous code, the backtrace
often loses the callers. A coroutine that waits, with `co_await`,
returns to its caller, which waits too, and so on, and their stack is
gone. When the wait ends, the reactor's loop resumes the coroutine, and
that's all its new stack shows. Here, `withdraw()` has two callers, and
one of them forgot to check the balance first:

```{.cpp include="examples/debugging-and-profiling/waiters.cc" snippet="callers"}
```

The backtrace of the internal error, decoded, shows the line of
`withdraw()` that found the bug, but not who called it:

```
withdraw(long&, long) (.resume) at waiters.cc:27
...promise_type::run_and_dispose() at .../coroutine.hh:184
seastar::reactor::task_queue::run_tasks() at src/core/reactor.cc:2784
...
seastar::reactor::run() at src/core/reactor.cc:3341
...
main at waiters.cc:50
```

After its `co_await sleep()`, `withdraw()` was resumed by the reactor's
loop, which `main()` started. Neither `pay_rent()` nor `buy_coffee()`
is on the stack, so the backtrace doesn't tell which of them made the
mistake.

The callers are still there, in memory instead of on the stack: each of
them is a task, waiting for the coroutine it called, and Seastar links
each task to the one waiting for it, to run it when the first is done.
So most backtraces that Seastar prints have a second part, which follows
these links. Here is the message itself, after the addresses:

```
ERROR ... app - negative balance -3, at: 0x54621e 0x546670 ...
   --------
   waiters.cc:24:5
   seastar::internal::coroutine_traits_base<void>::promise_type
   --------
   waiters.cc:39:5
   seastar::internal::coroutine_traits_base<void>::promise_type
   --------
   waiters.cc:44:5
   seastar::internal::coroutine_traits_base<void>::promise_type
   --------
   waiters.cc:53:13
   seastar::internal::coroutine_traits_base<void>::promise_type
   --------
   ...
```

Each entry is a task: the place where it waits, and its type. The first
is the current task itself, `withdraw()`, which last waited at line 24,
in its `sleep()`. The second waits for it, at line 39: so the caller
that forgot the check is `buy_coffee()`. Then come `month()`, at line
44, the lambda in `main()`, at line 53, and tasks of `app_template`,
whose long types are cut here.

[`seastar::current_backtrace()`]{index="`seastar::current_backtrace()`" .main},
of `<seastar/util/backtrace.hh>`, collects both parts. It is what
`on_internal_error()`, `make_backtraced_exception_ptr()` and the warning
about an ignored exceptional future print, and a program can call it
too, and log its result with `{}`. A stall report, and the backtrace
printed when the program crashes, have only the first part: they're
made in a signal handler, from the stack alone.

The place where a coroutine waits is recorded only when it's compiled
with Clang. With GCC, Seastar leaves it out, because recording it
crashes GCC 15.2 (GCC bug 121643, fixed in 15.3), and the entry of each
coroutine has only its type, the same for all of them, which tells
nothing. A continuation
of `then()` has its place with either compiler: the line that called
`then()`. When that line isn't enough, Seastar can record more: built
with `configure.py --enable-task-backtrace`, which
[appendix](#app:building-seastar) listed, it keeps a backtrace of where
each continuation was made, and of where each `seastar::thread` waited,
and prints it in the chain, instead of the type. Coroutines get no such
backtrace. It collects a backtrace for every continuation, so it's for a
build made to chase one bug.

> **Draft note, for the editors:** Seastar pull request
> <https://github.com/scylladb/seastar/pull/4015> limits Seastar's
> workaround for GCC bug 121643 to GCC 15 before 15.3. When it is merged,
> GCC 16 records the place where a coroutine waits too: change the start
> of the paragraph above to say that only GCC 15 before 15.3 leaves it
> out, and remove this note.

## gdb {index="gdb"}

gdb works with Seastar programs, as with any other, but what it shows
needs some interpretation, and some of it needs help.

### Attaching to a running program {index="gdb!attaching"}

`gdb -p PID` attaches to a running process, and stops all its threads.
For a Seastar program, that stops every shard, as one long stall:
clients wait, and timers fire late, once gdb lets the program go on,
with `continue`, or with `detach`, which leaves it running without gdb.
So it's for a program that's already stuck, or for a test machine, but a
quick look at a production server, a few seconds long, is often worth
the pause. Linux lets a user attach to its own processes only if the
setting `kernel.yama.ptrace_scope` allows it. With 0, a user may attach
to any of them, and with 1, the default of some distributions, only to
its children. With 2, only root may attach, and with 3, nobody. A
program can also be started under gdb, as `gdb --args shoal -c2`, which
needs no permission, unless the setting is 3.

The first thing to tell gdb is to ignore a signal. Seastar's stall
detector ([chapter](#ch:stalls)) reports a stall when a signal,
`SIGRTMIN + 1`, arrives in the middle of it, and gdb shows this signal
as `SIG35`, and stops the program every time one arrives:

```
handle SIG35 nostop noprint pass
```

(Older versions of Seastar also used `SIGRTMIN`, `SIG34`, for timers,
so older advice ignores it too; Seastar's timers no longer use signals.)
This, and `set debuginfod enabled off`, which stops gdb from looking
for debugging information on the Internet, belong in a file of gdb
commands, which `gdb -x FILE` runs, or in `~/.gdbinit`.

### Threads {index="gdb!threads"}

gdb lists all of a program's threads, and a Seastar program, as we saw
in [chapter](#ch:outside-world), has more threads than shards. Shoal,
started with `-c2`, waiting for clients:

```
(gdb) info threads
  Id Target Id                         Frame
* 1  ... (LWP 597735) "shoal"          ... in _io_uring_get_cqe ()
  2  ... (LWP 597743) "iou-wrk-597735" ... in ?? ()
  3  ... (LWP 597742) "syscall-1"      ... in __syscall_cancel_arch ()
  4  ... (LWP 597741) "syscall-0"      ... in __syscall_cancel_arch ()
  5  ... (LWP 597740) "reactor-1"      ... in _io_uring_get_cqe ()
  6  ... (LWP 597738) "shoal-ust"      ... in syscall ()
  7  ... (LWP 597737) "shoal-ust"      ... in syscall ()
```

These are the threads that we met there: shard 0 runs on the
program's main thread, named after the program, and the other shards on
`reactor-1` and up; `syscall-0` and up are the shards' system-call
threads; `iou-wrk-...` are the kernel's workers for io_uring, with
nothing for gdb to show; and `shoal-ust` are LTTng's. A shard that has nothing to do
sleeps in the reactor's backend, here io_uring's `_io_uring_get_cqe()`.
`thread apply all bt` prints the backtraces of all the threads, the
last one first, so it ends with shard 0's, on the program's main thread:

```
(gdb) thread apply all bt
...
Thread 1 (Thread ... (LWP 597735) "shoal"):
#0  ... in _io_uring_get_cqe () from /lib64/liburing.so.2
#1  ... in __io_uring_get_cqe () from /lib64/liburing.so.2
#2  ... in seastar::reactor_backend_uring_base::wait_and_process_events
    (...) at src/core/reactor_backend.cc:1776
#3  ... in seastar::reactor::wait_and_process_events (...)
    at src/core/reactor.cc:3553
#4  seastar::reactor::do_run (...) at src/core/reactor.cc:3491
#5  ... in seastar::reactor::run (...) at src/core/reactor.cc:3341
#6  ... in seastar::app_template::run_deprecated (...) at ...
#7  ... in seastar::app_template::run (...) at src/core/app-template.cc:157
#8  ... in seastar::app_template::run (...) at src/core/app-template.cc:172
#9  ... in main (argc=5, argv=...) at main.cc:1081
```

`main()` called `app_template::run()`, which runs the reactor's loop,
`seastar::reactor::do_run()`, until the program stops, and the loop,
having no tasks to run, waits for events in io_uring. Frame `#4` has no
address of its own because the compiler inlined `#3`,
`wait_and_process_events()`, into it, so they share one stack frame. The
backtrace of `reactor-1` is the same from `#0` to `#4`, but below it
comes `seastar::posix_thread::start_routine()`, which started the
shard's thread, instead of `main()`.

### Asynchronous code in gdb {index="gdb!coroutines"}

A breakpoint in a coroutine stops in it as in any function, but the
coroutine is several functions. A breakpoint on Shoal's
`pubsub::publish_here()` has three locations, among them the function
that the caller calls, which allocates the coroutine's frame and starts
it, and the coroutine's body, which GCC calls its [*actor*]{index="coroutine!actor (GCC)" .main}, and which
runs again on every resume. The first stop is in the first:

```
(gdb) break pubsub::publish_here
Breakpoint 1 at 0x4ba8e0: pubsub::publish_here. (3 locations)
(gdb) continue
Thread 1 "shoal" hit Breakpoint 1.2,
    pubsub::publish_here (this=..., channel=..., data=...)
    at pubsub.cc:231
```

and the next one in the body, whose only argument is the frame:

```
Thread 1 "shoal" hit Breakpoint 1.1,
    pubsub::publish_here (frame_ptr=...) at pubsub.cc:231
(gdb) info locals
_Coro_resume_fn = 0x4ba8e0 <pubsub::publish_here()>
_Coro_promise = {<seastar::task> = {_vptr.task = ... <vtable for
    seastar::internal::coroutine_traits_base<unsigned long>::
    promise_type+16>, ...
_Coro_resume_index = 2
...
message = {u = {external = {str = 0x2
    <error: Cannot access memory at address 0x2>, ...
cost = 0
subscribers = 511
```

The frame is a structure, which gdb shows as the body's local variables:
the function that resumes the coroutine, its promise, which is a
Seastar `task`, as [chapter](#ch:how-coroutines-work) explained, and
which suspension point it's at, and then the coroutine's own variables,
all of them, including those that the code hasn't reached yet, whose
values, such as `subscribers = 511`, are whatever the memory held. Once
the coroutine has suspended and resumed, its backtrace, with `bt`,
begins at the reactor, which resumed it as a task, and not at whoever
waits for its result: as with the backtraces above, that's in memory,
in the coroutine's promise, which points to the task waiting for it.

### Seastar's memory {index="gdb!memory"}

Every shard allocates from memory of its own, as [chapter](#ch:memory)
explained, and in a `release` or `dev` build, each shard's allocator
keeps its state in the thread-local variable `seastar::memory::cpu_mem`,
whose `memory` is where the shard's memory starts, and `nr_pages` how
many pages of 4 KB it has, and `nr_free_pages` how many of them are
free. Seastar places the shards' memory one after another, in one large
region, aligned so that a shard's number can be read from an address's
high bits: each shard's memory starts `1 << cpu_id_shift` bytes after
the previous one's, where Seastar computes `cpu_id_shift` from the
number of shards when it starts. In gdb, in Shoal on two shards:

```
(gdb) thread 1
(gdb) print 'seastar::memory::cpu_mem'.memory
$1 = 0x600000000000 ""
(gdb) print 'seastar::memory::cpu_id_shift'
$2 = 36
```

So an object's address tells which shard allocated it: shard
`(address - 0x600000000000) >> 36`, here, which is how Seastar itself
finds the shard that must free an object that another shard let go of.
That answers a common question when a program crashes on an object that
a shard used: is the object that shard's, or another's, which it
shouldn't have touched ([chapter](#ch:shared-nothing))?

## A gdb script of your own {index="gdb!scripts"}

gdb doesn't know Seastar's types, and shows them as they are laid out in
memory. An `sstring` is the clearest case: in the frame above, the
channel's name, "news", is somewhere in a union of two layouts, which
`print` shows both of:

```
channel = @0x...: {u = {external = {str = 0xa007377656e <error: Cannot
    access memory at address 0xa007377656e>, size = 0, pad = 0 '\000'},
    internal = {str = "news\000\n\000...", size = 4 '\004'}}}
```

gdb can be taught, with scripts in Python, to pretty-print a type, for
example to show an `sstring` as its text instead of its fields, and to
add commands. Seastar comes with none, but ScyllaDB
has a large one, `scylla-gdb.py`, in its source, with commands that
ScyllaDB's developers use every day to find their way in a core dump,
such as `scylla fiber`, which follows the chain of tasks that wait for
one another, and `scylla task_histogram`, which counts the objects in
memory by their type. Most of its commands are about ScyllaDB's own
data, some are about Seastar, and those depend on the version of
Seastar's internals that ScyllaDB uses; and it's under ScyllaDB's
license, not Seastar's. It's worth reading as an example of what such a
script can do, but a Seastar program is better served by a script of its
own, which can be small.

One useful example is a [*pretty printer*]{index="gdb!pretty printers" .main}, which gdb calls to print a
value of a type that it was registered for, here `sstring`:

```{.python include="examples/debugging-and-profiling/seastar.py" snippet="printer"}
```

With it, gdb prints `channel = "news"`.

Another useful example is adding a new command to gdb. A command is a
class derived from `gdb.Command`, whose `invoke()` gdb calls. This one
lists the task queues of every shard, one for each scheduling group
([chapter](#ch:scheduling-groups)), with how many tasks are ready to
run in each. Each shard's reactor is in the thread-local variable
`seastar::local_engine`, so the command switches to each thread in turn,
and reads that thread's:

```{.python include="examples/debugging-and-profiling/seastar.py" snippet="command"}
```

The names of the reactor's members, such as `_task_queues`, are
Seastar's internals, which a new version of Seastar
may change, so a script must be kept up to date with the Seastar that
the program uses.

gdb runs a script with the command `source seastar.py`, or, when it
starts, with `gdb -x seastar.py`, or from `~/.gdbinit`. It can also
load one by itself: when it opens a binary, such as `shoal`, it looks
next to it for a script named after it, `shoal-gdb.py`. But since a
script can do anything that the user can, gdb loads it only from a
directory that the user declared safe, with
`add-auto-load-safe-path DIR` in `~/.gdbinit`, and otherwise warns, and
ignores it. Attached to Shoal while `valkey-benchmark` keeps it busy:

```
(gdb) source seastar.py
(gdb) seastar-task-queues
shard 0 (gdb thread 1, "shoal"):
  "main": shares 1000, 23 tasks ready
  "atexit": shares 1000, 0 tasks ready
  "keys": shares 100, 0 tasks ready
  "rewrite": shares 100, 0 tasks ready
shard 1 (gdb thread 5, "reactor-1"):
  "main": shares 1000, 16 tasks ready
  "atexit": shares 1000, 0 tasks ready
  "keys": shares 100, 0 tasks ready
  "rewrite": shares 100, 0 tasks ready
```

The scheduling groups are Shoal's, `"keys"` and `"rewrite"`, of
[chapter](#ch:scheduling-groups), with Seastar's own `"main"` and
`"atexit"`; their names print as strings, thanks to the pretty printer.
The tasks that wait to run are all in `"main"`, where Shoal serves the
benchmark's requests: 23 on shard 0 and 16 on shard 1.

## Core dumps {index="core dump"}

A *core dump* is a process's memory, written to a file, which gdb can
read as if the process were still there, stopped. The kernel writes one
when a program crashes, if it's allowed to, and `gcore PID`, which comes
with gdb, writes one of a running process without stopping it for more
than the time it takes. On most distributions today, the kernel hands
the core dumps of crashed programs to [`systemd-coredump`]{index="core dump!`systemd-coredump`"}, which keeps
them, compressed, and `coredumpctl list` lists them, and
`coredumpctl gdb PID` starts gdb on one.

A Seastar program's core dump is as large as the memory that it was
given: Shoal, started with `-m1G`, made a core dump of 1.1 GB, though
only 27 MB of it was written to disk, since the memory that Shoal hadn't
touched yet was left out, as a hole in the file. A production server,
given most of a large machine's memory, makes a core dump of hundreds of
gigabytes, and `systemd-coredump` doesn't keep, by default, one larger
than 32 GB. So ScyllaDB's installation configures it: its
`scylla_coredump_setup` script raises the limits, `ProcessSizeMax` and
`ExternalSizeMax`, to 1024 GB, and the time that `systemd-coredump` may
take to write one.

Then gdb reads it with the program's binary, the same one:

```
$ gdb -x gdbinit build/shoal core.2479975
(gdb) source seastar.py
(gdb) seastar-task-queues
shard 0 (gdb thread 1):
  "main": shares 1000, 0 tasks ready
  ...
```

Everything above works in a core dump, except what needs the process to
run, such as breakpoints, and calling the program's functions; and a
core dump doesn't keep the threads' names, which is why the script
prints none here.

## Profiling with perf {index="perf"}

When a program is slow rather than wrong, the question is where its time
goes. Linux's `perf` answers it, by sampling: it interrupts the program,
hundreds of times a second, and records where each shard was, with the
calls that led there. A user can profile its own processes without
root, if the kernel's setting `kernel.perf_event_paranoid` allows it,
but then only what runs in user space, not the kernel's work for the
program, and `perf` must be told so, or it refuses to start:

```
$ perf record -e cycles:u --user-callchains -F 499 --call-graph dwarf,8192 \
      -p $(pidof shoal) -- sleep 5
```

`-F 499` takes 499 samples a second, and `--call-graph dwarf` records
each sample's stack, which `perf` turns into calls with the program's
debugging information. The other way, with frame pointers (`-g`), is
cheaper, but needs every function compiled to keep them, and Seastar
isn't, by default. It can be: add `-fno-omit-frame-pointer` to the
compiler's flags of Seastar (`configure.py --cflags`, or CMake's
`CMAKE_CXX_FLAGS`) and of the program; a stack then goes through the
system's libraries only if they were built with frame pointers too. We profiled Shoal 16 on two shards, while `valkey-benchmark` sent
it `SET`s and `GET`s of random keys, as in
[chapter](#ch:designing-a-sharded-application).

### Flame graphs {index="flame graph"}

A *flame graph*, Brendan Gregg's way of showing many stacks in one picture,
shows where the time goes at a glance. His scripts,
`stackcollapse-perf.pl` and [`flamegraph.pl`]{index="flame graph!`flamegraph.pl`"}, from
<https://github.com/brendangregg/FlameGraph>, turn `perf script`'s
output into a picture, in which each box is a function, as wide as its
share of the samples, above the function that called it:

```
$ perf script > perf.txt
$ stackcollapse-perf.pl perf.txt > folded.txt
$ flamegraph.pl folded.txt > shoal.svg
```

`folded.txt` has a line for each different stack, with its count. Drawn
as it is, a Seastar program's flame graph is hard to read. Each shard is
a thread, with a stack of its own, so the shards are drawn side by side,
though they do the same work. Most boxes are too narrow for their names,
which are long: a function of `sstring` is
`seastar::basic_sstring<char, unsigned int, 15u, true>::size`. And
between every two functions that matter are several that only pass the
call on, such as `std::__invoke_impl`, `futurize_invoke` and a lambda's
`operator()`. So we clean the stacks before drawing them, with a short
script, `examples/debugging-and-profiling/clean_stacks.py`:

```
$ clean_stacks.py < folded.txt > cleaned.txt
$ flamegraph.pl --colors aqua --bgcolors '#ffffff' cleaned.txt > shoal.svg
```

It merges the shards, by cutting every stack below the reactor's loop,
`seastar::reactor::do_run`, where each shard's thread runs its tasks,
and adding up the stacks that are then the same. It keeps of each name
only the function's own, without its class, template arguments,
parameters or namespace. And it drops the frames of C++'s plumbing, and
shows the reactor's loop, and the machinery that resumes coroutines, as
one frame each. [Figure](#fig:flame-shoal) is the result.

![A flame graph of Shoal 16 serving `SET`s and `GET`s, on two shards,
merged, and cleaned by `clean_stacks.py`: each box is a function, as
wide as its share of the samples, above the function that called it.
Above the reactor's loop, from the left, are the requests that the other
shard sent this one to execute (`send`, `invoke_on`), the connection's
loop (`serve`), and the parser of requests (`parse`). The connection's
loop executes requests (`execute_here`), with the key table's lookups
(`find`, `try_emplace`, `probe`), prefetches the keys of the requests
that follow (`prefetch_ahead`), and writes replies (`write`).](figures/flame-shoal.svg){#fig:flame-shoal sideways="true"}

About half of the time is the connection's loop, executing requests, a
sixth is parsing them, and a fifth is requests that one shard executes
for the other, with the messages between them: the cost of sharding
that [chapter](#ch:designing-a-sharded-application) measured. What
isn't there is as telling: the kernel's work, which a user's profile
can't see, and the waiting, since `perf` samples only the CPU's work. A
flame graph of a program that waits, for a disk or a lock, shows
little; for that, Seastar's metrics ([chapter](#ch:observability)) and
its tracing tell more.

### From a function to an instruction {index="perf!annotate"}

A flame graph shows the shape; `perf report` gives the numbers. With
`--no-children`, each function is charged only for its own work, not
its callees':

```
$ perf report --no-children --sort symbol -g none --stdio
    10.29%  [.] key_table<entry>::try_emplace(std::string_view)
     6.02%  [.] request_reader::parse(char const*, char const*)
     5.20%  [.] server::prefetch_ahead(...)
     5.11%  [.] std::_Hash_bytes(void const*, unsigned long, unsigned long)
     4.03%  [.] server::serve(...)
     3.86%  [.] operator new(unsigned long)
...
```

The busiest function is the table's `try_emplace()`, with a tenth of the
time, and `perf annotate` shows where in it, instruction by instruction:

```
$ perf annotate --stdio --no-source 'key_table<entry>::try_emplace(...)'
...
    1.18 :   4b237a:        cmpq    %r13, (%rax)
    0.78 :   4b237f:        movsbq  0x17(%r12), %rax
   71.99 :   4b2385:        movq    %r12, %rsi
    0.20 :   4b2388:        testb   %al, %al
...
```

Seven tenths of the function's time is on one instruction, a copy from
one register to another, which takes no time at all. The time is the
instruction before it, which the processor's sampling charges to the
next one: `movsbq 0x17(%r12)` reads the 24th byte of a key in the
table, the last byte of its `sstring`, which says whether the string is
kept inside the object. It's the first time that the lookup touches
this entry of the table, which, among a million keys, isn't in the
processor's cache: the miss that [chapter](#ch:testing)'s benchmark
measured, 74 ns for a lookup against 12 ns when the keys stay in the
cache. The busiest function of the server isn't slow code; it's one
memory access. That's the most common surprise of profiling a server
like this, and why Shoal prefetches the keys of the requests that come
next ([chapter](#ch:memory)).

## Exercises

1. Add to `seastar.py` a command, `seastar-memory`, that prints the free
   memory of every shard. Each shard's allocator keeps its state in the
   thread-local variable `seastar::memory::cpu_mem`, whose
   `nr_free_pages` counts its free pages, of 4 KB each. Try it on a
   running Shoal, and on a core dump.

2. Add a command, `seastar-shard-of`, that tells which shard allocated
   the object at a given address, as this chapter explained. Use it on
   the address of an `sstring` of a coroutine stopped at a breakpoint.

3. Profile Shoal with its log on (`--appendonly yes`), and draw a flame
   graph. Where does the time of the log go?
