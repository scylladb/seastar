# Deploying and tuning {#ch:deploying-and-tuning}

A Seastar program assumes that it owns the machine: a core for each
shard, which nothing else uses, the memory, divided among the shards,
and the network card's interrupts handled on cores that run no shard.
Laptops, containers and cloud machines don't always give it that.
This chapter is about running a Seastar program well: choosing its
cores and its memory, tuning the machine around it, choosing a reactor
backend, building it for production, and the statistics with which the
reactor tells how it's doing.

## Cores {index="cores"}

Seastar runs a shard on every core it may use, unless `--smp` or `-c`
says how many, and `--cpuset` says which. Given only how many, it
spreads them over the machine as evenly as it can: over its processor
sockets first, then over the groups of cores that share a cache, then
over the cores, and only then over a core's hardware threads. So on a
machine with two sockets, `-c2` runs one shard on each. That gives each
shard a socket's memory and cache to itself, but every message between
the two shards then crosses from socket to socket. To choose specific
cores, use `--cpuset`, with the numbers that [`lscpu -e`]{index="`lscpu`" .main} lists: one line
for each hardware thread, with its NUMA node, socket, core, caches and
top speed, as shown below.

### Fast and slow cores {index="cores!fast and slow"}

[Chapter](#ch:case-for-seastar)'s first exercise asked whether all of a
computer's cores are the same, and on many they aren't: Intel's recent
processors, in laptops and in some servers, mix fast *performance*
cores with slower *efficiency* cores, and so do most phones' processors.
On the laptop, `lscpu -e` lists them:

```
CPU NODE SOCKET CORE L1d:L1i:L2:L3 ONLINE    MAXMHZ   MINMHZ
  0    0      0    0 0:0:0:0          yes 4700.0000 400.0000
  1    0      0    1 4:4:1:0          yes 4800.0000 400.0000
  2    0      0    2 8:8:2:0          yes 4700.0000 400.0000
  3    0      0    3 12:12:3:0        yes 4800.0000 400.0000
  4    0      0    4 64:64:8          yes 3700.0000 400.0000
  5    0      0    5 66:66:8          yes 3700.0000 400.0000
  6    0      0    6 68:68:8          yes 3700.0000 400.0000
  7    0      0    7 70:70:8          yes 3700.0000 400.0000
```

The first four run at up to 4.8 GHz, each with a level-2 cache of its
own; the last four at up to 3.7 GHz, and share one. Seastar doesn't know
the difference: [hwloc]{index="hwloc"}, the library from which Seastar learns the
machine's sockets, caches and cores, can tell the kinds of core apart,
but Seastar doesn't ask, and gives every shard the same share of the work, as its
design assumes. Since a request that one shard sends to another waits
for that shard, the whole program is as fast as its slowest shards, as
[chapter](#ch:shared-nothing) warned:

Shoal 16, measured as in [chapter](#ch:designing-a-sharded-application),
with `valkey-benchmark`, in thousands of requests a second, the best of
three runs of 100 million requests, with the client on other cores, the
same ones in each half of the table:

| Shards on | `SET` | `GET` |
|---|---:|---:|
| One fast core (0) | 3,005 | 3,299 |
| One slow core (4) | 1,509 | 1,544 |
| Two fast cores (0, 1) | 4,161 | 4,439 |
| A fast and a slow core (0, 4) | 3,097 | 3,302 |
| Two slow cores (4, 5) | 2,647 | 2,813 |

A slow core does half of a fast one's work. Two shards on a fast and a
slow core do a quarter less than on two fast cores, and hardly more
than one shard on a fast core alone, 3% more `SET`s and as many `GET`s: each shard gets an equal share of
the connections and the keys, so the fast shard waits for the slow one,
and the slow core adds almost nothing.

Seastar's even spreading makes the same mistake: with `-c2` alone, it
ran its shards on cores 0 and 4, since the fast cores and the slow ones
are two groups of equal size, and it gave one shard to each.

So on such a machine, a Seastar program should run on the fast cores
only, with `--cpuset 0-3` here, which is how this book's measurements
ran, and leave the slow ones to everything else, such as the clients of
a benchmark.

### Hardware threads {index="hardware threads"}

Many x86 processors run two [*hardware threads*]{index="hardware threads" .main} on each core, which
Intel calls hyper-threading[]{index="hyper-threading|see{hardware threads}"}[]{index="SMT|see{hardware threads}"}. AMD's processors do, and Intel's did for
two decades, until Intel dropped hyper-threading from its laptop and
desktop processors in 2024; its current server processors still have
it. `lscpu -e` lists each hardware thread as a CPU of its own: two
lines with the same number under CORE.

In the cloud, whether a virtual CPU, a [*vCPU*]{index="vCPUs" .main}, is a
hardware thread or a whole core depends on the machine. On Google's
x86 machines and on Amazon's machines with Intel processors, a vCPU is
usually a hardware thread, so a machine of 8 vCPUs has 4 cores.
Amazon's recent machines with AMD processors turn the second thread
off, and machines with ARM processors, such as Amazon's Graviton and
Google's Axion, have no hardware threads, so on those a vCPU is a
whole core.

Seastar treats a hardware thread as a core: it runs a shard on each
one, and given fewer shards than threads, it puts them on separate
cores first. But the two threads of a core share its execution units
and its first caches, so a shard runs slower while the other thread is
busy, which matters in two ways. First, the second thread of a core
adds less than a second core would; how much less depends on the
program, so measure it before counting on it, and don't expect a
machine of 8 vCPUs that are hardware threads to do the work of 8
cores. Second, the other thread of a shard's core should run another
shard of the program or nothing: a benchmark's client, or any other
busy process, on it slows the shard. So when choosing cores with
`--cpuset`, give the program whole cores, both of their threads, and
give everything else the other cores. `perftune.py`, below, does the
same with the network card's interrupts, on a machine of more than 4
cores.

### Sharing the cores {index="cores!shared"}

A shard also loses time when something else runs on its core: another
process, on a developer's laptop; the hypervisor's other machines, on
a cloud machine that gets only part of its cores' time, such as
Amazon's T machines, Google's shared-core E2 machines and Azure's B
machines, which clouds sell cheaply for light loads; or the kernel,
which stops a container that used up its share of CPU time, as the next
section shows. The reactor counts the time in which the shard was
ready to run but something else ran as
[*steal time*]{index="steal time" .main}, among its statistics, below.

Steal time doesn't show the other way in which a cloud machine is
shared. Unless it is the whole physical server, it shares the
processor's last cache and the memory's bandwidth with other
customers' machines, the [*noisy neighbors*]{index="noisy neighbors" .main},
even when its cores are its own. Their load comes and goes, and makes
the shards run slower, not less often, so no statistic counts it: it
shows only as results that vary from run to run, so a benchmark on
such a machine needs more runs.

When the cores aren't the program's alone, as on a developer's laptop,
or in tests, `--overprovisioned`, which
[chapter](#ch:how-seastar-runs-your-code) explained, makes the shards
sleep rather than poll when they're idle, and doesn't pin them to their
cores; and `--poll-mode`, at the other extreme, makes them never sleep,
for the lowest latency on cores that nothing else uses.

### Containers {index="containers"}

A container's limits are set by its control group, [*cgroup*]{index="cgroup" .main}, and
Seastar reads two of them: it runs shards only on the cores of the
cgroup's `cpuset`, and takes the cgroup's memory limit as the machine's
memory.
But a cgroup can also limit how much CPU time its processes get,
without saying on which cores: Docker's `--cpus 2`, or Kubernetes' CPU
limits, which set the cgroup's [`cpu.max`]{index="cgroup!CPU quota"}. Seastar doesn't read that. It
sees all the machine's cores, starts a shard on each, and then the
kernel stops them all, for part of every period of 100 milliseconds,
when they used up the cgroup's share:

Shoal 16 with `--cpuset 0-3`, so four shards, in a cgroup with a quota
of two cores' worth of time (made with `systemd-run --user --scope -p
CPUQuota=200%`), against two shards on two cores without a quota, the
same amount of CPU; in thousands of requests a second, the best of
three runs of 100 million requests, with the latency of `GET`s without
pipelining, in milliseconds:

| | `SET` | `GET` | Median | 99th percentile | Worst |
|---|---:|---:|---:|---:|---:|
| Four shards, a quota of two cores | 1,552 | 1,589 | 0.15 | 0.23 | 47 |
| Two shards, no quota | 4,442 | 4,705 | 0.047 | 0.063 | 0.32 |

With the same CPU, the throttled shards serve a third as many requests,
and a request that arrives when they're stopped waits for the next
period, up to 47 milliseconds, against a third of a millisecond. The
stall detector says nothing, since a shard that the kernel stopped isn't
running too long; it isn't running at all. The reactor counts that
time as steal time, which is how such throttling shows (exercise 2).

So in a container, give a Seastar program whole cores, with a `cpuset`
(Docker's `--cpuset-cpus`, or Kubernetes' static CPU manager), rather
than a share of the CPU time, or tell it, with `--smp`, how many shards
the share is worth.

## Memory {index="memory!in production"}

Seastar divides the machine's memory among the shards, keeping some for
the operating system: by default, the larger of 1.5 GB and 7% of it,
which `--reserve-memory` changes, while `-m` gives the program an exact
amount instead. Other processes on the machine, and the kernel's page
cache, which a Seastar program doesn't use for its own files
([chapter](#ch:files-and-storage)), must fit in what's left.

Each shard's memory comes from the processor socket that its core is
on, on a machine with several, a [*NUMA*]{index="NUMA"} machine: Seastar asks the
kernel, with `mbind()`, to allocate it there, unless `--mbind 0` says
not to. Two options matter on large production machines.
`--lock-memory` locks the program's memory, so that it's never swapped
out, which a server that owns the machine wants. And `--hugepages`
takes the memory from [*huge pages*]{index="huge pages"}, of 2 MB instead of 4 KB. With them,
the processor's cache of address translations, the [TLB]{index="TLB"}, covers more
memory, which speeds up a program that touches much of its memory.
`--hugepages` takes the path of a mounted [`hugetlbfs`]{index="`hugetlbfs`"}, and the memory
comes from the kernel's pool of huge pages, which must be reserved in
advance. Without it, Seastar asks the kernel for [*transparent* huge
pages]{index="huge pages!transparent"}, which the kernel gives when it can, unless the program runs
with `--overprovisioned`.

## Operating-system limits {index="resource limits"}

Every connection, and every open file, takes a file descriptor, and
Linux limits how many of them a process may have, with the limit
`RLIMIT_NOFILE`. A process has two such limits: a *soft* one, which
is enforced, and a *hard* one, up to which the process may raise the
soft one itself. A service that systemd starts gets, by default, a soft
limit of 1024 and a hard limit of 524,288. Seastar doesn't raise the
soft limit, so a Seastar server started that way holds at most about a
thousand connections, on all its shards together, whatever its own
limit says: Shoal's `--maxclients`, 10,000 by default, can't be
reached. Beyond the limit, `accept()` fails with `EMFILE`, "Too many open
files", which Shoal's accept loop survives, as
[chapter](#ch:coroutines) showed, but more clients can't be served
until others leave. Valkey raises its own soft limit
at startup, to what its `maxclients` needs; when the hard limit doesn't
allow that, it lowers `maxclients` to fit, and says so in its log. A
Seastar server can raise its limit itself, with `setrlimit()`, or its
systemd unit file can set it, with `LimitNOFILE=`, as ScyllaDB's sets
it to `infinity`.

`--lock-memory` has a limit too, `RLIMIT_MEMLOCK`, which systemd sets to
8 MB by default, far less than a server's memory. Then Seastar's
`mlockall()` fails, and Seastar only prints a warning, "failed to
mlockall: Cannot allocate memory", and runs with its memory unlocked.
The unit file should set `LimitMEMLOCK=infinity`, as ScyllaDB's does.

## The network's interrupts {index="interrupts"}

A network card interrupts a core when packets arrive, and the kernel's
work for them, the packets' path through TCP, runs on whichever core
handles the interrupt. On a busy server, that's a lot of work, which
takes time from the shard on that core, unevenly, since cards don't
spread their interrupts evenly. Seastar's [`scripts/perftune.py`]{index="`perftune.py`" .main} tunes
the machine for a Seastar program: it stops
[`irqbalance`]{index="`irqbalance`"} from moving the card's interrupts,
and binds them to cores that it chooses. Then, with Linux's
[*receive packet steering*]{index="receive packet steering (RPS)" .main}[]{index="RPS|see{receive packet steering (RPS)}"},
RPS, and
[*receive flow steering*]{index="receive flow steering (RFS)" .main}[]{index="RFS|see{receive flow steering (RFS)}"},
RFS, it has the kernel move its further work on each connection's
packets to the core that reads the connection, the core of the shard
that owns it. The cores for interrupts then run no shard. How many it
takes depends on the cores that the program may use: with up to 4
hardware threads, none, and the interrupts go to all of them; with up
to 4 cores, one hardware thread; with up to 16 cores, one core; and
with more, one core for every 16, divided evenly among the NUMA nodes.
`--irq-core-auto-detection-ratio` changes the 16, and `--irq-cpu-mask`
names the cores for interrupts instead. It also tunes
disks, and some of `/proc/sys`, and `--dry-run` shows what it would do,
without doing it. `--get-cpu-mask` prints the cores that are then left
for the program. ScyllaDB's installation runs it, and writes that mask
to the file from which ScyllaDB's service takes its `--cpuset`.

## Choosing a reactor backend {index="reactor backend!choosing"}

[Chapter](#ch:how-seastar-runs-your-code) described the reactor's
backends, and measured them on Shoal: `epoll`, `linux-aio` and
`io_uring` were within 6% of one another. By default, Seastar takes
`io_uring`, if the kernel and Seastar's build support it. Otherwise it
takes `linux-aio`, if the system-wide
limit on asynchronous I/O requests, `/proc/sys/fs/aio-max-nr`, leaves
room for the requests that it reserves for every shard. Failing both, it
takes `epoll`. `linux-aio` reserves 10,000 requests per shard for the
network, by default (`--max-networking-io-control-blocks`), so a machine
with many cores may need `aio-max-nr` raised, or Seastar falls back to
`epoll`, as the first line that it logs shows.

A program can override this default, and ScyllaDB does: it makes
`linux-aio` its default, which its developers consider the more mature
backend, and uses `io_uring` only for its command-line tools.

Seastar has a fourth backend,
[`asymmetric_io_uring`]{index="reactor backend!`asymmetric_io_uring`"}, which is never the
default: a program runs with it only when told to, with
`--reactor-backend`, and with `--async-workers-cpuset`, which names
cores for it, its [*worker cores*]{index="worker cores" .main}. Like `io_uring`, it sends the shards'
I/O requests to the kernel through io_uring, but it has the kernel make
the system calls, and do the work behind them, on the worker cores, so
the shards only queue their requests and collect the results. Several
shards share each worker core. Unless `--smp` or `--cpuset` says
otherwise, the shards run on the other cores, and Seastar warns if
`--cpuset` gives the shards worker cores too.

`asymmetric_io_uring` exists for the cores that `perftune.py` takes for the
network card's interrupts: they run no shard, and the interrupts leave
them much of their time. This backend gives them more of the kernel's
work for the network, so that a shard never makes a system call, and
never switches into the kernel, which would also fill its core's caches
with the kernel's data. It was written by students of the University of
Warsaw, whose measurements, published on ScyllaDB's blog
(<https://www.scylladb.com/2026/07/22/asymmetric-io_uring-backend-seastar/>),
show when that pays. A server with one shard handled about 15% more than with
`linux-aio`. But with four shards sharing a worker core, it handled
less: the worker core spent 40% to 50% of its time copying data between
the kernel and the shards' buffers, which the shards' own cores had
done before, and it couldn't keep up. When each request also took the
shard 1 to 4 microseconds of computation, the asymmetric backend did
better than `linux-aio` again. In
[chapter](#ch:how-seastar-runs-your-code), on one shard, it did 8% to
11% more than `io_uring`, but with a worker core, which could instead
have run a second shard. So it suits shards that compute between their
I/O, a few of them for each worker core; shards that mostly move data
would wait for the worker cores. It's new, and neither ScyllaDB nor
Redpanda uses it.

## Building for production {index="optimization!production builds"}

[Chapter](#ch:futures-and-promises) showed that optimization matters
more for Seastar code than for most, because so much of it is small
templates that only inlining makes fast, and that inlining stops at the
edge of Seastar's compiled library. A production build can go further
than `RelWithDebInfo`'s `-O2`, in four ways, which ScyllaDB's release
build uses, all of them:

- **`-march`.** A compiler, by default, generates code that runs on
  every processor of the architecture, for x86 back to the first 64-bit
  ones, of 2003. `-march=x86-64-v3` lets it use the instructions of
  processors since about 2013, such as AVX2, at the price that the
  program won't run on older ones. ScyllaDB builds for `x86-64-v3` by
  default, and adds `-mpclmul`, an instruction for its CRC32 checksums,
  which that level doesn't include.
- **Inlining limits.** A compiler limits how much it inlines, to keep the
  code from growing too much, with limits tuned for ordinary code, where
  a function call costs little compared with the function's work. In
  Seastar code, with its stacks of tiny templates, the call is often the
  cost. ScyllaDB's release builds raise GCC's limit,
  `--param inline-unit-growth=300`, since 2018, when ScyllaDB found that
  GCC inlined too little in its large source files; and Clang's,
  `-mllvm -inline-threshold=2500`, since 2020, when
  ScyllaDB built with Clang ran 20% slower than with GCC, and with the
  new limit, 3%. The commit tells how the number was found, by binary
  search: at 5,000, one of ScyllaDB's files never finished compiling, and
  at 1,250, ScyllaDB lost 10% of its speed.
- **Link-time optimization (LTO).** As [chapter](#ch:futures-and-promises)
  explained, the compiler can't inline the code of Seastar's compiled
  library into the program, nor across the program's own source files;
  LTO optimizes them together, when the program is linked. With Clang's
  [*ThinLTO*]{index="link-time optimization!ThinLTO" .main}[]{index="ThinLTO|see{link-time optimization}"}, `-flto=thin`, every object file holds the compiler's
  intermediate code, and the linker optimizes it in parallel, in pieces,
  which keeps the link of a large program fast enough. Seastar must be
  compiled with it too, since its library is half of what's optimized
  together; `-ffat-lto-objects` makes its object files hold machine code
  as well, so that a program linked without LTO can still use the
  library. ScyllaDB does exactly that.
- **Profile-guided optimization (PGO).** The compiler guesses which
  branches are taken and which code is hot; a profile replaces the
  guesses with facts. The program is built once with instrumentation,
  `-fprofile-instr-generate`, run on a typical workload, which writes the
  counts, and built again with them, `-fprofile-instr-use`. ScyllaDB
  keeps its profiles in its source repository, which its CI refreshes.
  It uses them conservatively, turning off two things that Clang
  otherwise does with a profile, with
  `-mllvm -pgso=false -mllvm -enable-value-profiling=false`. The first
  compiles the code that the profile found cold for size instead of
  speed, which ScyllaDB's build script calls "a potential source of
  performance regressions". The second specializes code for the values
  of variables that the training run saw, and ScyllaDB's training
  workload is, in the words of the same script, "not realistic and
  exhaustive enough" for that.

We built Seastar and Shoal 16 with Clang each of these ways, with the
profile from a run of the benchmark below, and all four together. We
measured each on one shard, on core 0, with `valkey-benchmark` on
three other cores: 100 million `SET`s and then 100 million `GET`s, of
random keys out of ten million, in pipelines of 64 on 64 connections.
That's more than half a minute for each test, long enough that
`valkey-benchmark`'s quarter-second steps
([chapter](#ch:tutorial-introduction)) move a result by less than 1%.
In thousands of requests a second, the best of three runs:

| Build (Clang) | `SET` | `GET` |
|---|---:|---:|
| `-O2`, as `RelWithDebInfo` | 2,918 | 3,123 |
| With `-march=x86-64-v3` | 2,961 | 3,148 |
| With `-mllvm -inline-threshold=2500` | 3,095 | 3,360 |
| With ThinLTO | 2,979 | 3,219 |
| With PGO and ThinLTO | 3,052 | 3,332 |
| With all four | 3,123 | 3,332 |

Each helps, a little: the inlining limit 6% to 8%, the profile, with
ThinLTO, 5% to 7%, ThinLTO alone 2% to 3%, and `-march` 1% to 2%, too
little to be sure of. Together they did no better than the inlining
limit alone: their gains don't add up. One more trap is in the
inlining limit: `-mllvm` reaches only the compiler that it's given to,
and with LTO, the linker optimizes the program again, with the default
limit, unless the link is also given `-Wl,-mllvm,-inline-threshold=2500`.
Here, giving it to the link made no measurable difference. These are the gains of one small
server; ScyllaDB's 20%, from the inlining limit alone, came from a much
larger program, and a profile like
[chapter](#ch:debugging-and-profiling)'s, which found Shoal's busiest
function waiting for memory, shows what no compiler option can speed
up. Their cost is in the build: LTO makes the link slower, and PGO
needs a training run, a profile to keep in step with the code, and the
care that the training resembles the real work, since code that the
training never ran is compiled as cold. So they're for the build that
goes to production, not for the build of every day. Measure them on
your own program, as here, with runs long enough, and repeated: the
differences are small enough for noise to hide them.

## Reactor statistics {index="reactor!statistics"}

Once a program runs on the cores, memory and backend chosen for it, the
reactor's statistics show how well those choices work: whether the
shards are busy or idle, how much of their CPU time goes to polling
with nothing found, and how much time something else took from them.
Each shard's reactor counts what it does, and `engine()`, which
[chapter](#ch:stalls) introduced, gives the counts to the shard's code:

- `uptime()`: the time since the reactor started.
- `total_busy_time()`: the time it spent running tasks or polling with
  something found. `total_idle_time()` is the rest.
- `total_cpu_time()`: the CPU time that its thread used.
  `total_steal_time()` is the time that it was ready to run but
  something else ran: another process, the hypervisor, or the kernel
  enforcing a cgroup's CPU quota.
- `polls()`: how many times it polled.
- `get_sched_stats()` and `get_io_stats()`: its tasks and its I/O.
- `cxx_exceptions()`: how many C++ exceptions were thrown on the shard.
  Since exceptions are slow, they should be few.

The same numbers are among the metrics of
[chapter](#ch:observability), which is where a deployed server's
operators see them; the functions are for the program itself, to log
them, or act on them. ScyllaDB reads `get_io_stats()` and
`get_sched_stats()`, and Redpanda `total_busy_time()`.

If the shards are often idle, a program can use that time with
[`set_idle_cpu_handler()`]{index="`seastar::set_idle_cpu_handler()`" .main},
from `<seastar/core/idle_cpu_handler.hh>`, which installs a function
that the reactor calls when it has nothing else to do, before it
sleeps. The
function does a little of its low-priority work, calls the function
that it's given, to ask whether real work arrived, and returns
`idle_cpu_handler_result::interrupted_by_higher_priority_task` when it
did, or `no_more_work` when it's done, and the reactor may sleep.
ScyllaDB uses it for one thing, when its option
`defragment_memory_on_idle` is set: to compact the memory of its
[log-structured allocator]{index="log-structured allocator"}, LSA,
which [chapter](#ch:memory) described, work that otherwise competes
with requests.

## Exercises

1. Write a program with an idle CPU handler that counts primes, a
   little at a time, while a timer that should fire every millisecond
   notes how late it comes. Compare a handler that asks the reactor for
   work often, every hundred numbers, with one that asks every million.

2. Write a program that works half of the time, for a millisecond, and
   sleeps for a millisecond, for two seconds, and then prints what its
   shard's reactor says about itself: its busy, idle, awake, CPU and
   steal times, polls and tasks. Run it again under a quota of half a
   core, with `systemd-run --user --scope -p CPUQuota=50%`. What
   changes?

3. Under the quota of two cores above, start Shoal with `--smp 2`, and
   measure it again.
