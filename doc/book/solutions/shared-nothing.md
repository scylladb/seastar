# Shared nothing {#sol:shared-nothing}

## Exercise 1

Here is the program. Shard 1 now returns the rows themselves, and shard 0
counts the frees that cross shards while it destroys them:

```{.cpp source="examples/solutions/shared-nothing-ex1.cc"}
// Chapter 13, exercise 1: shard 1 returns its rows by value, instead of a
// foreign_ptr to a table, and shard 0 frees the strings.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/memory.hh>
#include <seastar/core/smp.hh>
#include <seastar/core/sstring.hh>
#include <fmt/format.h>
#include <print>
#include <vector>

using namespace seastar;

// snippet: rows
future<std::vector<sstring>> build_rows_on(shard_id shard) {
    return smp::submit_to(shard, [] {
        std::vector<sstring> rows;
        for (int i = 0; i < 3; i++) {
            rows.push_back(fmt::format("row {}, made on shard {}", i,
                                       this_shard_id()));
        }
        return rows;
    });
}
// end snippet: rows

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        if (this_smp_shard_count() < 2) {
            throw std::runtime_error("run with at least two shards, -c2");
        }
        // snippet: free
        auto rows = co_await build_rows_on(1);
        std::println("shard {} got {} rows", this_shard_id(), rows.size());
        auto before = memory::stats().cross_cpu_frees();
        rows.clear();
        rows.shrink_to_fit();
        std::println("destroying them on shard 0 took {} cross-shard frees",
                     memory::stats().cross_cpu_frees() - before);
        // end snippet: free
    });
}
```

With two shards, it prints

```
shard 0 got 3 rows
destroying them on shard 0 took 4 cross-shard frees
```

The vector and its strings were moved to shard 0, which owns them from
then on, so shard 0 frees them. But their memory was allocated on shard 1:
the vector's array of three `sstring`s, and the characters of each
string, since each is longer than the fifteen characters that an `sstring`
keeps inside itself. That's four blocks of shard 1's memory, and four
frees on the wrong shard.

The program still works because Seastar's allocator expects this. A block
freed on the wrong shard isn't returned to shard 0's memory, which it
doesn't belong to: it goes onto a list that belongs to shard 1, which
shard 1 empties later, taking the blocks back, as [chapter](#ch:memory)
explains. Such a free
costs more than an ordinary one, and the memory comes back to shard 1
only later, but nothing breaks. That's why returning values by value from
another shard is fine, and common: a few cross-shard frees for each
result is a small price.

What can't cross shards this way is anything that belongs to shard 1's
other machinery, not just its memory. An `lw_shared_ptr` in the result
would be destroyed on shard 0, which would change its count there, while
copies of it may still exist on shard 1: the race that `wrong-shard.cc`
showed. A timer would be destroyed on shard 0 too, and a timer that is
armed removes itself, when it's destroyed, from the timers of the shard
that destroys it: shard 0 would remove it from its own timers, where it
isn't, and shard 1's would still point to it, after it was destroyed. For such objects, the answer is the
`foreign_ptr` that the chapter's `foreign.cc` used: the object stays on
its shard, and is destroyed there.

## Exercise 2

Shard 1 builds the table in an `lw_shared_ptr`, and gives shard 0 a
`foreign_ptr` to it; shard 0 copies that, and gives the copy to shard 2:

```{.cpp source="examples/solutions/shared-nothing-ex2.cc"}
// Chapter 13, exercise 2: a table in an lw_shared_ptr, which shards 0 and 2
// both hold, through two foreign_ptrs that copy() made.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/smp.hh>
#include <seastar/core/sstring.hh>
#include <chrono>
#include <print>
#include <vector>

using namespace seastar;
using namespace std::chrono_literals;

struct table {
    std::vector<sstring> rows;
    ~table() {
        std::println("the table is destroyed on shard {}", this_shard_id());
    }
};

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        if (this_smp_shard_count() < 3) {
            throw std::runtime_error("run with at least three shards, -c3");
        }
        // snippet: copy
        auto t = co_await smp::submit_to(1, [] {
            auto t = make_lw_shared<table>();
            t->rows = {"a", "b"};
            return make_foreign(std::move(t));
        });
        auto t2 = co_await t.copy();
        std::println("shard 0 has two pointers, owned by shards {} and {}",
                     t.get_owner_shard(), t2.get_owner_shard());
        co_await smp::submit_to(2, [t2 = std::move(t2)] () -> future<> {
            std::println("shard 2 reads {} rows, and waits",
                         t2->rows.size());
            co_await sleep(100ms);
        });
        std::println("shard 0 drops its pointer");
        co_await t.destroy();
        std::println("shard 0 is done");
        // end snippet: copy
    });
}
```

It prints

```
shard 0 has two pointers, owned by shards 1 and 1
shard 2 reads 2 rows, and waits
shard 0 drops its pointer
the table is destroyed on shard 1
shard 0 is done
```

`copy()` runs on shard 1, the owner: it sends a message there, copies the
`lw_shared_ptr` on shard 1, which increments the table's count, and wraps
the copy in a new `foreign_ptr`, whose owner is therefore shard 1 too,
as the first line shows. It must run there, because the count of an
`lw_shared_ptr` may change only on the shard that created it; copying the
wrapped pointer on shard 0 would be exactly the bug of `wrong-shard.cc`.
That's also why `copy()` returns a future: making the copy takes a
message to the owner, and its reply.

The table is destroyed once, on shard 1, and only after both pointers are
gone. When shard 2's lambda finishes, `submit_to()` destroys it, back on
shard 0 (as exercise 3 shows, that's where `submit_to()` destroys its
function), and with it `t2`, whose destructor sends shard 1 a message to
destroy its `lw_shared_ptr`. That brings the count down to one. Then shard 0's
`destroy()` sends the second message, the count reaches zero, and shard 1
destroys the table. Each `foreign_ptr` carries one reference, and every
change to the count happens on shard 1.

This is how several shards can share an object that one of them owns:
each holds a `foreign_ptr` that `copy()` made, and the owner destroys the
object when the last one is gone. It works, but every copy and every
destruction costs a message to the owner, so it suits objects that are
shared for a long time, such as a configuration, rather than ones that
are copied for every request.

## Exercise 3

Built against a `debug` Seastar, `wrong-shard.cc` stops on the first
shard other than shard 0 that copies the pointer. In our runs, that was
shard 1:

```
ERROR ... [shard 1:main] seastar - shared_ptr accessed on non-owner cpu ...
```

but any of the other shards could be first, since they all start at the
same moment. The message comes from the check that `debug` mode adds to
every `lw_shared_ptr` and `shared_ptr`: each remembers the thread that
created it, and checks it whenever its count changes.

The second part has two variants:

```{.cpp source="examples/solutions/shared-nothing-ex3.cc"}
// Chapter 13, exercise 3: shard 0 copies an lw_shared_ptr into the capture
// of a lambda that shard 1 runs. With --variant read, shard 1 only reads
// through it; with --variant copy, shard 1 also copies it.
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/core/smp.hh>
#include <print>
#include <string>
#include <vector>

using namespace seastar;
namespace bpo = boost::program_options;

int main(int argc, char** argv) {
    app_template app;
    app.add_options()
        ("variant", bpo::value<std::string>()->default_value("read"),
         "read or copy");
    return app.run(argc, argv, [&app] () -> future<> {
        if (this_smp_shard_count() < 2) {
            throw std::runtime_error("run with at least two shards, -c2");
        }
        auto variant = app.configuration()["variant"].as<std::string>();
        auto data = make_lw_shared<std::vector<int>>(1000);
        // snippet: capture
        size_t size;
        if (variant == "read") {
            // Shard 1 only reads the vector through the pointer.
            size = co_await smp::submit_to(1, [data] {
                return data->size();
            });
        } else {
            // Shard 1 copies the pointer, and destroys the copy.
            size = co_await smp::submit_to(1, [data] {
                auto copy = data;
                return copy->size();
            });
        }
        std::println("shard 1 saw {} elements; use count {}, should be 1",
                     size, data.use_count());
        // end snippet: capture
    });
}
```

In the first, only shard 0 copies the pointer, into the lambda's
capture, and shard 1 only reads the vector through it. That isn't a bug,
and a `debug` build doesn't object. `submit_to()`'s documentation explains
why: "This movement and the eventual destruction of func are both done
in the _calling_ core". The lambda is made on shard 0, moved on shard 0,
run on shard 1, and destroyed back on shard 0, so the count changes only
on shard 0. Reading the vector on shard 1 is safe too, because shard 0
doesn't change it while shard 1 reads, and the message that carried the
lambda to shard 1 made shard 0's writes visible there.

In the second, the lambda copies the pointer once more, on shard 1, and
destroys the copy there. That's a bug: the count changes on shard 1,
while shard 0 may use the same pointer. A `release` build doesn't notice,
and prints the right count, since only one change crosses shards, and
nothing else happens to touch the count at that moment. A `debug` build
stops immediately:

```
ERROR ... [shard 1:main] seastar - shared_ptr accessed on non-owner cpu ...
```

So the rule isn't "never send a Seastar pointer to another shard", but
"never change its count on another shard": copying it, destroying a copy,
or assigning it. A pointer that only travels inside a lambda given to
`submit_to()` is safe; one that the other shard copies, or keeps after the
lambda ends, isn't. Since it's easy to cross that line without
noticing, the `debug` build's check is worth having, and a test suite
that runs in `debug` mode, as [chapter](#ch:testing) recommends, finds such
bugs the first time they happen, rather than in the rare run where two
shards collide.

## Exercise 4

With four shards and 4 GB:

```{.cpp source="examples/solutions/shared-nothing-ex4.cc"}
// Chapter 13, exercise 4: how much of its memory can one shard allocate at
// once, and how much is free on each shard afterwards?
#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/memory.hh>
#include <seastar/core/smp.hh>
#include <print>
#include <vector>

using namespace seastar;

int main(int argc, char** argv) {
    app_template app;
    return app.run(argc, argv, [] () -> future<> {
        // snippet: allocate
        // Each attempt starts with all of shard 0's memory free.
        for (size_t mb : {512, 900, 2048}) {
            try {
                std::vector<char> v(mb << 20, 1);
                std::println("shard 0 allocated {} MB", mb);
            } catch (std::bad_alloc&) {
                std::println("shard 0 couldn't allocate {} MB", mb);
            }
        }
        // Keep 512 MB on shard 0, and see what's left on every shard.
        std::vector<char> kept(512 << 20, 1);
        co_await smp::invoke_on_all([] {
            std::println("shard {}: {} MB free", this_shard_id(),
                         memory::stats().free_memory() >> 20);
        });
        // end snippet: allocate
    });
}
```

prints (sorted)

```
shard 0 allocated 512 MB
shard 0 couldn't allocate 900 MB
shard 0 couldn't allocate 2048 MB
shard 0: 492 MB free
shard 1: 1005 MB free
shard 2: 1005 MB free
shard 3: 1005 MB free
```

The 2 GB fails for the reason that the chapter gave: shard 0 has only its
own 1 GB, and the 3 GB free on the other shards can't help it. The 900 MB
is the surprise, since shard 0 had more than 1,000 MB free. Seastar's
allocator serves a large allocation from a free block of pages whose size
is a power of two, rounding the request up, so 900 MB needs a free block
of 1 GB, and a shard of 1 GB that has allocated anything at all doesn't
have one. [Chapter](#ch:memory) explains why the allocator works this way.
In practice, a single allocation can't be much larger than half of a
shard's memory.

So a program whose data isn't divided evenly among its shards runs out of
memory when its fullest shard does, however much the others have free:
here, shard 0 kept 512 MB, and had less than half of its memory left,
while each of the others still had nearly all of its own. And a program
that allocates a few huge blocks, such as one large hash table, can fail
long before its shard is full. The cure for both is the same: divide the
data, so that each shard holds a share of it, in many smaller pieces.
[Chapter](#ch:designing-a-sharded-application) shows how.
