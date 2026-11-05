# The I/O scheduler {#sol:io-scheduler}

## Exercise 1

With the disk's properties, 64 reads and 64 writes of a megabyte in
flight, and equal shares, the best of three runs for each goal:

| Latency goal | Reads a second | Slowest 1% | Writes |
|---|--:|--:|--:|
| 0.25 ms | 143,152 | 0.86 ms | 715 MB/s |
| 0.75 ms (the default) | 141,741 | 0.84 ms | 806 MB/s |
| 2 ms | 137,493 | 0.98 ms | 830 MB/s |
| 5 ms | 140,265 | 0.85 ms | 817 MB/s |

Only the lowest goal changed anything. The latency goal is the size of
the token bucket, and so also the largest request that the scheduler
sends whole: it splits a request whose cost wouldn't fit in a full
bucket. With `iotune`'s numbers, a write of a megabyte costs 672 µs,
which fits in a bucket of 0.75 ms or more. In a bucket of 0.25 ms, the
largest write that fits is 256 KB, at 187 µs (512 KB would cost 348
µs), so each write of a megabyte went to the disk as four. The metric
`io_queue_total_split_ops` confirms it: in an `io_tester` run of the
same workload, with a goal of 0.25 ms, all 545 writes of a megabyte were
split, into 2,180 requests, and with goals of 0.75 and 5 ms, none were.

That explains the writes. Four writes of 256 KB cost 4 × 187 = 748 µs of
the disk's time, rather than 672 µs for one of a megabyte, since each
pays for a request of its own. The writes still got half of the disk's
time, so they should have done 806 × 672 / 748 = 724 MB a second: they
did 715. The reads, which got the other half, did as many as before.
The slowest of them didn't wait less for the smaller writes: between
runs, the slowest 1% varied more than between the goals, from 0.78 to
1.07 ms.

A goal above the default changed nothing beyond that variation, since writes of a megabyte
were already sent whole, and the size of the bucket matters only when
tokens can pile up in it. Here they never did: both groups always had
requests waiting, so the scheduler spent the tokens as fast as they
came. A larger goal matters for a disk that has been idle, when the
full bucket lets a burst of requests through without waiting, as the chapter's cancelling
example showed, and for requests larger than a megabyte, which it lets
through whole.

So here, a goal lower than the default only cost the writes some of
their throughput, through the size of the requests that the disk got.

## Exercise 2

The best of three runs for each, with the disk's properties and the
reads' shares at 1000:

| Shares (reads:writes) | Reads a second | Slowest 1% | Writes |
|---|--:|--:|--:|
| 1000:300 | 207,255 | 0.68 ms | 461 MB/s |
| 1000:30 | 272,012 | 0.47 ms | 121 MB/s |

A read costs 3.42 µs of the disk's time, and a write of a megabyte
(1,048,576 bytes, while the program's MB is a million) costs 672 µs.
With shares of 300, the reads used 207,255 × 3.42 µs = 0.71 seconds of
each second, and the writes, 440 a second, 440 × 672 µs = 0.30 seconds:
71% and 29%, where the shares asked for 1000/1300 = 77% and 23%. With
shares of 30, the reads used 272,012 × 3.42 µs, 93%, and the writes, 115
a second, 7.8%, where the shares asked for 97% and 2.9%.

So the writes got more than their shares asked for, as with shares of
100 in the chapter, and for the same reason: a class asks only for what
its queue needs, up to its shares, and 64 reads in flight rarely left
enough of them waiting to ask for all of their 1,000, while the writes
always had megabytes waiting. What the reads didn't ask for went to
the writes, as the scheduler intends. The slowest reads improved as the
writes' share shrank, 0.68 ms and 0.47 ms against 0.84 ms with equal
shares, since fewer writes were in the disk ahead of them.

## Exercise 3

The edited properties keep the reads' numbers, and divide both write
numbers by four:

```
disks:
  - mountpoint: /home
    read_iops: 358333
    read_bandwidth: 6547300352
    write_iops: 9906
    write_bandwidth: 405297696
```

With the program's defaults, one read at a time, and 16 writes of
128 KB in flight, the best of three runs:

```
alone:
  reads: 20166 a second, 0.050 ms on average, 0.058 ms for the slowest 1%
with the writes:
  reads: 15150 a second, 0.066 ms on average, 0.164 ms for the slowest 1%
  writes: 292 MB a second
```

With the true properties, the writes did 1,130 MB a second. Now the
scheduler believes that a write of 128 KB costs 424 µs of the disk's
time (1/9,906 of a second, and 128 KB at 405 MB a second), so it sends
at most 2,357 of them a second, which is 309 MB. The reads, 15,150 a
second at 3.4 µs each, use 5.2% of the disk's time as the scheduler
counts it, which leaves 94.8% of 309 MB, 293 MB a second: the writes did
292. The reads were a little faster beside the writes than
with the true properties, 0.066 ms on average rather than 0.079, since
the disk had fewer writes in flight.

So properties that claim a slower disk are a way to keep background
work from using all of a disk, at the price of the throughput that it
gives up. ScyllaDB doesn't do it that way: its background work,
compaction, has a scheduling group of its own, whose shares limit it
only while something else wants the disk, as the chapter's table
showed, and let it use the whole disk otherwise. (ScyllaDB also adjusts
those shares as it runs, giving compaction more when it falls behind,
with the backlog controllers of
[chapter](#ch:scheduling-groups).)
