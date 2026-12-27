# Who uses Seastar, and why {#ch:who-uses-seastar}

We saw Seastar's history in a few pages in
[chapter](#ch:case-for-seastar), with the programs built on it. This
chapter has more: how Seastar began, and how it evolved; and
how its three largest users, ScyllaDB, Redpanda and Ceph's Crimson, use
it, and what each added to it, or around it. Then it surveys how a few
smaller projects use Seastar, and how Seastar is developed today.

## The first years {index="Seastar!history of"}

As we saw in [chapter](#ch:case-for-seastar), Seastar began in 2014, at
Cloudius Systems, whose operating system for the cloud, OSv, kept
meeting applications whose own design wasted the machine, such as the
[Cassandra]{.index} database, with its many threads, blocking calls and shared
data. No operating system could fix that, so Seastar was a different
answer: a framework for writing applications anew, to use every core.
Cassandra was the first it was meant for, and ScyllaDB, Cassandra
written anew on Seastar, came out in 2015. Seastar's first design
already had what this book is about: a thread per core, memory
divided among the cores, futures and promises with continuations, and an asynchronous interface to the network and
the disk. It also had a TCP/IP stack of its own, which ran in the
application, and reached the network card directly through DPDK,
bypassing the kernel; as we saw in [chapter](#ch:networking), it paid
off less than was hoped. The memcached-compatible
server of Seastar's first public demonstration, in February 2015, is
still among its applications, in `apps/memcached`, and its native
network stack is still there too, though most of its users,
ScyllaDB among them, use the kernel's.

Cloudius, which became ScyllaDB, also took part, from 2015 to 2017, in
MIKELANGELO, a research project of the European Union's Horizon 2020
program, about virtual machines for high-performance computing, to
which it contributed OSv and Seastar.[^mikelangelo]

[^mikelangelo]: ScyllaDB, "Project MIKELANGELO", March 8, 2016,
    <https://www.scylladb.com/2016/03/08/project-mikelangelo>.

## Seastar's evolution {index="Seastar!evolution"}

The biggest change in how Seastar code is written came from C++ itself.
For its first five years, Seastar code was written as chains of
continuations, which C++ then had no better way to write. In January
2019, Paweł Dziepak added support for C++ coroutines, before they were
even part of the standard, which they became in C++20. Today coroutines
are how most Seastar code is written: in ScyllaDB's source, there are
about nine `co_await`s for every `.then()`, and Redpanda's has a similar
proportion. The continuations that remain are in older code, and in
code whose speed matters enough to avoid a coroutine's frame
([chapter](#ch:continuations)). Seastar keeps up with C++'s standards
in general: today it prefers C++26, and accepts C++23.

Seastar has never had regular releases. Its repository has six tags, the
last from 2025, and its users don't use them: each takes a commit of
Seastar's main branch that it tested, as a Git submodule, as ScyllaDB
does, or in a fork of its own, as Redpanda and Ceph do, and moves to a
newer commit every few weeks or months.

## ScyllaDB {index="ScyllaDB"}

ScyllaDB is the program that Seastar was first written for. It's a
distributed database, compatible with Apache Cassandra and Amazon
DynamoDB, and its architecture follows Seastar's at every level:

- **Shards own data.** Each node's data is divided among its shards, not
  only among the nodes: every partition of every table belongs to one
  shard of the node that holds it, which keeps its memtable, its
  part of the cache and its files, and serves its requests. A request
  that arrives at another shard is forwarded, with `smp`'s messages
  ([chapter](#ch:talking-between-shards)). Since 2023, ScyllaDB has also
  divided tables into [*tablets*]{index="tablet" .main}, ranges of partitions that it moves
  between nodes, and between the shards of a node, to balance them.
- **Clients go to the right shard.** ScyllaDB's drivers are
  [*shard-aware*]{index="shard-aware driver" .main} ([chapter](#ch:designing-a-sharded-application)): they
  learn which shard owns which data, and open a connection to each
  shard. All these connections go to the same server port, 19042, where
  Seastar gives each connection to the shard whose number is the
  client's own port number modulo the number of shards
  ([chapter](#ch:networking)). So a driver chooses each connection's
  shard by choosing its own port, and most requests arrive where their
  data is.
- **The cache is its own allocator.** ScyllaDB keeps its cache, and its
  memtables, in memory managed by its log-structured allocator, LSA,
  built on Seastar's ([chapter](#ch:memory)), which can move objects to
  compact memory, and evict the cache's least recently used data when
  the shard needs memory for something else; it defragments in the
  idle time of a shard ([chapter](#ch:deploying-and-tuning)).
- **Work is divided into scheduling groups.** ScyllaDB creates more than
  a dozen ([chapter](#ch:scheduling-groups)): for statements, compaction,
  streaming, memtable flushes, the commit log, gossip, and maintenance
  work such as backups, with different shares, and the maintenance
  groups in a supergroup of their own, so that background work doesn't
  starve requests, nor requests starve compaction forever.
- **Users have priorities.** ScyllaDB's [*workload prioritization*]{index="workload prioritization" .main} gives
  each [*service level*]{index="service level" .main}, a class of users that the database's
  administrator defines, a scheduling group of its own, whose shares
  decide how the CPU is divided between, say, an online application and
  an analytics job.
- **Everything else is Seastar too:** the communication between nodes is
  Seastar's RPC ([chapter](#ch:rpc)), the REST API for administration is
  Seastar's HTTP server, with code generated by `seastar-json2code.py`
  from a description of the API ([chapter](#ch:http)), and the
  metrics are Seastar's ([chapter](#ch:observability)).

ScyllaDB and Seastar are developed together, by many of the same people:
a change that ScyllaDB needs is often made in Seastar first, and
ScyllaDB updates its copy of Seastar, a Git submodule, every week or
two.

## Redpanda {index="Redpanda"}

Redpanda is a streaming platform compatible with Apache Kafka's
interface, whose clients and tools work with it unchanged. Its founder,
Alexander Gallego, had written an RPC framework on Seastar, `smf`, in
2016, before he founded Vectorized, later Redpanda Data, in 2019.
Redpanda's server is written entirely on Seastar. Its code is divided
into about fifty components, among them the Kafka protocol, the storage,
the clustering, and [*tiered storage*]{index="tiered storage" .main},
which moves old data to object stores such as Amazon's S3.

Like ScyllaDB, Redpanda divides its data among shards: each [*partition*]{index="partition (Kafka)" .main}
of a Kafka topic belongs to one shard of each node that keeps a copy,
and each partition is replicated by its own instance of the Raft
consensus protocol, so that a node runs thousands of small Raft groups,
each on its shard, rather than one large one. A request for a partition
that arrives at another shard is forwarded to the partition's.

Redpanda builds Seastar from a fork of its own, `redpanda-data/seastar`,
which it updates from upstream from time to time: the commit that
Redpanda used in December 2026 was 83 commits ahead of Seastar's
main branch, with patches of its own, such as a CPU profiler, and 227
behind.[^redpanda-fork] Much of what it needed went upstream too: Redpanda's engineers
have contributed about 475 changes to Seastar since 2019, and one of
them, Travis Downs, is a [*maintainer*]{index="Seastar!maintainers" .main},
with permission to merge changes into Seastar; he is the only one
outside ScyllaDB. What Redpanda needed and didn't move upstream is in
its own library of Seastar utilities, `ssx`, which
[chapter](#ch:lessons-from-large-code-bases) compares with ScyllaDB's.

[^redpanda-fork]: Commit a6ac2ff61 of
    <https://github.com/redpanda-data/seastar>, which Redpanda's
    `bazel/repositories.bzl` names, compared on GitHub with Seastar's
    main branch on December 3, 2026.

## Ceph's Crimson {index="Crimson"}

Ceph is an open-source distributed storage system, whose servers store
objects, blocks and files on clusters of thousands of disks.
[*Crimson*]{index="Crimson"} is a new implementation, on Seastar, of the server that
manages each disk, the [OSD]{index="OSD (Ceph)"}, whose classic implementation is a program
with many threads and locks. Work on Crimson began at Red Hat in 2017,
and its first code entered Ceph in 2018. Its developers contributed to
Seastar what it needed: Kefu Chai, then at Red Hat, added
`alien::submit_to()` and `alien::run_on()`, through which threads that
aren't Seastar's send work to shards ([chapter](#ch:outside-world)),
and Yingxin Cheng of Intel, who wrote much of Crimson's network layer,
added a policy that accepts every connection on one chosen shard.

Crimson's code is unlike ScyllaDB's and Redpanda's in two ways. It
needed the possible errors of an operation to be part of a future's
type, checked at compile time, and told apart without rethrowing
exceptions, so it built [*errorators*]{index="errorator" .main}, futures whose
type lists the errors that they may hold. And it needed a client's
operation to stop when the set of OSDs that serve its data changes, or
when the OSD shuts down, so it built
[*interruptible futures*]{index="interruptible future" .main}, whose
continuations check a condition before they run. Both are built on
Seastar's futures, but don't fit all of Seastar's interface: Crimson
builds Seastar from a fork of its own, and one of the fork's few
patches reverts a change in Seastar that errorators can't compile with.
Crimson's code has about as many continuations as coroutines.

The parts of Ceph that Crimson didn't rewrite run unchanged, in
ordinary threads beside the shards. The main one is [BlueStore]{.index}, the
classic OSD's storage engine, and still Crimson's default; [SeaStore]{.index}, a
new storage engine written on Seastar, is an option. Crimson first
appeared in a Ceph release, as a technology preview, in 2024. Ceph's
release of October 2026 includes it by default, and can deploy it, but
its documentation still calls it a technology preview, not suitable for
production. It's under active development: in the year before this
writing, about 40 people made about a thousand changes to it.

## Smaller users {index="Seastar!users"}

Beyond these three, the public Seastar world is small: research
prototypes, projects of one person, and a few projects of large
companies, many of them no longer maintained. The more instructive
ones, with the year of each one's last change:[^smaller-users]

[^smaller-users]: <https://github.com/ragedb/ragedb>,
    <https://github.com/alibaba/hiactor>,
    <https://github.com/futurewei-cloud/chogori-platform>,
    <https://github.com/smfrpc/smf> and
    <https://github.com/DeepRec-AI/DeepRec>.

| Project | What it is | Last change |
|---|---|---|
| RageDB | A graph database, shard per core, with Lua for queries | 2026 |
| Hiactor (Alibaba) | An actor framework, used by GraphScope Flex's interactive queries | 2024 |
| Chogori (Futurewei) | An in-memory transactional database, on a fork of Seastar with RDMA | 2023, archived |
| smf | An RPC framework with code generation, by Redpanda's founder | 2021 |
| DeepRec (Alibaba) | TensorFlow's fork for recommendation, with a Seastar transport between servers | 2025 |

All of them keep the shard-per-core design. Three of them also run
some of their work in ordinary threads beside the shards: RageDB runs
its long queries in a thread, with `std::async`, and returns their
results to the shard with `alien::run_on()`; Hiactor offers a pool of
threads for blocking work; and DeepRec runs Seastar inside TensorFlow,
whose threads send their messages to the shards with
`alien::submit_to()`. smf runs everything on the shards, and so does
Chogori, except for one thread that reads a clock.

Companies that don't publish their code are harder to count, and are
known from their talks at conferences, and from the changes that their
engineers contribute to Seastar. Lightbits Labs, for example, sells an
NVMe/TCP storage system, [LightOS]{.index}. In a talk in 2021, it
described LightOS's data path as a Seastar program, sharded, with cores
of its own, and its management, written in Go, as running on other
cores, and talking to the shards through queues in shared memory.[^lightbits] Its
engineers have fixed bugs in Seastar's reactor as recently as 2024.

[^lightbits]: Abel Gordon, "Vanquishing Latency Outliers in the
    Lightbits LightOS Software Defined Storage System", 2021,
    <https://www.youtube.com/watch?v=kWfhVaeY2BE>.

## What users find hard {index="Seastar!difficulties"}

The difficulties that these projects describe, in their documents,
issues and talks, are mostly those that this book's chapters met:

- **One Seastar per process.** A program can start Seastar only once,
  and can't restart it, which makes tests awkward, and embedding Seastar
  in a larger program harder: Crimson starts a child process to run a
  second Seastar, briefly, at startup. Seastar's developers began to
  lift the limit in 2026: the number of shards became a property of each
  instance of Seastar rather than of the process, a first step towards
  running several instances in one process.
- **Blocking calls.** A call that blocks, in the program or in a library
  that it uses, stalls a shard, and finding them takes the tools of
  [chapter](#ch:stalls).
- **Lifetimes.** References that outlive their objects, in coroutines
  and continuations ([chapter](#ch:object-lifetime)).
- **Shutdown.** Objects that must be stopped before they're destroyed,
  and abort the program when a failed test forgets
  ([chapter](#ch:clean-shutdown)).
- **The pace of change.** Seastar's interface moves, and a program that
  pins an old commit, as the smaller projects do, falls behind, until
  updating is a project of its own ([chapter](#ch:upgrading-seastar)).
- **What's missing.** Utilities that every large program needs, and
  Seastar doesn't have: [chapter](#ch:lessons-from-large-code-bases)
  looks at them.

We found no project that abandoned Seastar because of a technical
shortcoming: those that stopped gave no reason, or one about their own
people and time.

## How Seastar is developed {index="Seastar!development"}

Seastar is developed on GitHub, at <https://github.com/scylladb/seastar>,
by pull requests, which its [maintainers]{index="Seastar!maintainers"} review and merge. Avi Kivity
leads the project, and in the year before this writing merged about half
of the changes, and Pavel Emelyanov, also of ScyllaDB, a quarter; the
rest were merged by a few others, among them Redpanda's Travis Downs.
Each pull request is built and tested on several compilers, versions of
the C++ standard, build modes and reactor backends, on x86 and ARM, and
its tests run in the `debug` and `sanitize` modes as well as in
`release` ([chapter](#ch:testing)). Changes to the public interface must
keep programs that use it compiling, or be guarded by a new API level.

Seastar is under the [Apache License, version 2.0]{index="license"},
whose terms, including its patent grant, we saw in
[chapter](#ch:case-for-seastar). The license covers contributions
too: a change contributed to Seastar is licensed under it.

Most changes come from the companies that build on Seastar, which is
also why it has what they need, and lacks what nobody among them needed
yet. For a program of your own, that's the deal: you can rely on
Seastar for what ScyllaDB and Redpanda rely on, and what you need beyond
that, you may have to write, and, if you like, contribute.

## Exercises

1. Pick one of the smaller users in this chapter's table, find its source
   on GitHub, and find which of this book's tools it uses: does it use
   coroutines or continuations? `sharded<>`? Scheduling groups? Which
   reactor backend does it choose, if any?

2. In Seastar's Git history, find the changes that Redpanda's engineers
   contributed (their e-mail addresses end with `@redpanda.com`, or with
   `@vectorized.io`, from before the company was renamed). Which parts of
   Seastar did they change most?
