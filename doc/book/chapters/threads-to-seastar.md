# From threads to Seastar {#app:threads-to-seastar}

A programmer who knows threads already knows what most of Seastar's
tools are for. This appendix lists the familiar tools of multithreaded
C++ and of Linux, what a Seastar program uses instead, the chapter that
explains it, and the difference that most often surprises someone who
knows the original.

| If you know | In Seastar | The difference |
|---|---|---|
| A thread for each request[]{index="thread!and fibers"} | A fiber ([chapter](#ch:concurrency-within-a-shard)) | It has no stack of its own, only the frames of its coroutines |
| A blocking call | `co_await` ([chapter](#ch:coroutines)) | Only the coroutine waits; its shard runs other fibers meanwhile |
| Preemption by the kernel | Preemption points, such as `co_await` and `maybe_yield()` ([chapter](#ch:how-seastar-runs-your-code)) | Code that doesn't reach one stalls its whole shard |
| `std::future`, `std::promise` | `seastar::future`, `seastar::promise` ([chapter](#ch:futures-and-promises)) | No `get()` that blocks; one shard only, so no locks |
| `std::thread`[]{index="`std::thread`"} for code that needs a stack | `seastar::thread` ([chapter](#ch:seastar-threads)) | It runs on its shard, between other tasks, and must yield too |
| A pool of threads that takes work from any thread[]{index="thread pool"} | `smp::submit_to()` ([chapter](#ch:talking-between-shards)) | The work goes to the shard that owns its data, not to a thread that is free |
| A thread for a library that blocks | A thread outside the reactor, reached with `alien::run_on()` and `alien::submit_to()` ([chapter](#ch:outside-world)) | The thread must not touch any shard's data |
| `std::mutex` | Usually nothing; across a `co_await`, a semaphore of one unit ([chapter](#ch:coordination)) | Between two `co_await`s, no other code of the shard runs |
| `std::atomic`[]{index="`std::atomic`"} | A plain variable ([chapter](#ch:shared-nothing)) | Only one thread ever touches it |
| `std::counting_semaphore`[]{index="`std::counting_semaphore`"} | `seastar::semaphore` ([chapter](#ch:coordination)) | A wait suspends only the fiber, and waiters get their units in the order they asked |
| `std::condition_variable` | `seastar::condition_variable` ([chapter](#ch:coordination)) | No mutex, and a signal doesn't run the waiter |
| A count of work in progress, waited for at shutdown | `gate` ([chapter](#ch:coordination)) | `close()` refuses new work, then waits for the work inside |
| A blocking queue of fixed size | `seastar::queue` ([chapter](#ch:coordination)) | `push_eventually()` and `pop_eventually()` suspend a fiber |
| `std::this_thread::sleep_for()` | `seastar::sleep()` ([chapter](#ch:time)) | Only the fiber sleeps |
| `std::stop_source`, `std::stop_callback` | `abort_source` ([chapter](#ch:time)) | `subscribe()` after an abort doesn't call the function |
| `std::shared_ptr`[]{index="`std::shared_ptr`"} | `lw_shared_ptr`, `seastar::shared_ptr` ([chapter](#ch:object-lifetime)) | The count isn't atomic, so all the pointers to an object must stay on one shard |
| A `std::unique_ptr` handed to another thread | `foreign_ptr` ([chapter](#ch:shared-nothing)) | The object is destroyed on the shard that made it |
| `thread_local` | `thread_local`, or `sharded<T>` for a service ([chapter](#ch:talking-between-shards)) | A shard is a thread, so `thread_local` already has a copy for each shard; `sharded<T>` adds starting and stopping |
| `std::generator` | `coroutine::experimental::generator` ([chapter](#ch:how-coroutines-work)) | Its body can `co_await` |
| `malloc()`, jemalloc, tcmalloc | Seastar's allocator ([chapter](#ch:memory)) | Each shard has memory of its own, and memory that another shard frees goes back to it |
| The page cache[]{index="page cache"} | Files read and written with `O_DIRECT` ([chapter](#ch:files-and-storage)) | Nothing is cached unless the program caches it |
| `nice`[]{index="`nice`"}, a cgroup's `cpu.weight` | A scheduling group's shares ([chapter](#ch:scheduling-groups)) | They divide one process's work, whose tasks are never preempted |
| `ionice`[]{index="`ionice`"}, a cgroup's `io.weight` | The same shares, in the I/O scheduler ([chapter](#ch:io-scheduler)) | Seastar keeps its own queue in front of the disk |
| `main()` | `app_template::run()` ([chapter](#ch:getting-started)) | It starts the shards, and runs your function on shard 0 |
