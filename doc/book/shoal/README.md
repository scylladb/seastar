# Shoal

Shoal is the book's running example: a key-value server that speaks the
Redis protocol, so that Redis's tools and client libraries work with it.
It grows from chapter to chapter, and each stage is a complete version
that builds, runs and passes its tests.

## The versions

| Version | Chapter | What it adds |
|---|---|---|
| v0 | Getting started | a skeleton: `app_template`, options, logging |
| v1 | Coroutines | a server on one shard: `PING`, `ECHO`, `GET`, `SET`, `DEL`, `EXISTS` |
| v2 | How Seastar runs your code | a `KEYS` that stalls, then one that yields; `FLUSHALL` that doesn't stall |
| v3 | Futures and promises | a request reader with fast paths that aren't coroutines |
| v4 | Concurrency within a shard | Pub/Sub (`SUBSCRIBE`, `UNSUBSCRIBE`, `PUBLISH`); `FLUSHALL ASYNC` |
| v5 | Time | keys that expire: `EXPIRE`, `TTL`, `PERSIST`, `SET … EX` |
| v6 | Coordination | lists and `BLPOP`; a limit on connections |
| v7 | Clean shutdown | a shutdown that lets requests in progress finish |
| v8 | Designing a sharded application | shards: keys spread over all cores, requests forwarded to their key's shard, pipelined requests, multi-key commands, `SCAN`, `DBSIZE`, Pub/Sub across shards |
| v9 | Networking in depth | a parser that doesn't copy its input; TLS |
| v10 | Files and storage | a log on disk of every write, replayed at startup |
| v11 | Scheduling groups | the log's rewrite in the background, isolated from the requests' CPU and I/O |
| v12 | Memory | its own hash table, with prefetching; `--maxmemory`, with eviction |
| v13 | HTTP | an HTTP admin API |
| v14 | Seastar RPC | replication from a primary to a replica |
| v15 | Observability | metrics |
| v16 | Testing | unit tests, benchmarks and a fuzzer; heap profiles through the admin API |

## Getting the versions

Only the latest version, `v16`, is kept in the repository as files. Each
earlier version is kept as a delta, `vN.delta`, the changes that turn
version N+1 into version N. To make the directories of all the versions,
`v0` to `v15`, run

    ../tools/shoal_versions.py get

The book's build (`tools/build.py`) and its example checker
(`tools/check_examples.py`) make them too, when they're missing.

To compare two versions, for example to see what version 8 added,
compare their directories:

    diff -ru v7 v8

## Building a version

Each version is a CMake project, built like any program that uses
Seastar (the book's "Getting started" chapter explains the steps). For
example, for version 7, with Seastar installed in `$HOME/seastar-install`
and its source in `$SEASTAR_SRC`:

    cd v7
    cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=g++ \
        -DCMAKE_PREFIX_PATH="$HOME/seastar-install;$SEASTAR_SRC/build/release/_cooking/installed"
    cmake --build build
    build/shoal -c2 -m1G

and talk to it with `valkey-cli` (or `redis-cli`), on Redis's port, 6379.
Version 16 also builds its unit tests (`build/shoal_unit_tests`) and
its benchmarks (`build/shoal_perf_tests`). Its fuzzer needs a build of
its own, with Clang, against a Seastar built in its `fuzz` mode; the
"Testing" chapter explains how.

## Testing a version

`test/` has the tests, with pytest and redis-py: `test_vN.py` tests what
version N added. To test a version that's built in its `build`
directory, with its own tests and those of all the earlier versions:

    test/run 7

`test/run 7 --valkey` runs the same tests against `valkey-server`
instead, to check the tests themselves.

## Changing a version

Edit the files in the version's directory, as in any other directory, and
then store the change:

    ../tools/shoal_versions.py put

`put` rewrites the deltas that the change affects; never edit a delta by
hand. A change to version 16 rewrites only `v15.delta`, and a change to
version 7 rewrites `v7.delta` and `v6.delta`. Until you run `put`, the
book's build uses the edited directory, and warns that it holds edits not
yet stored. `../tools/shoal_versions.py check` checks that the deltas
hold every edit.
