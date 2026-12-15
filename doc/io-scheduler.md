The I/O scheduler uses a rate limiter to throttle the amount of data it dispatches to the disk.

# Basic math

The scheduler's main equation that models the disk behavior is

$$ \frac {bandwidth_r} {bandwidth_{r_{max}}} +
   \frac {bandwidth_w} {bandwidth_{w_{max}}} +
   \frac {iops_r} {iops_{r_{max}}} +
   \frac {iops_w} {iops_{w_{max}}} \le 1.0 $$

Let's say that

$$ m_b = \frac {bandwidth_{r_{max}}} {bandwidth_{w_{max}}} \ \ m_o = \frac {iops_{r_{max}}} {iops_{w_{max}}} $$

Since

$$ bandwidth_x = \frac {d}{dt} bytes_x \ \ iops_x = \frac {d}{dt} ios_x $$

The main equation turns into

$$ \frac {d}{dt} \( \frac {bytes_r + m_b \times bytes_w} {bandwidth_{r_{max}}} + \frac {ios_r + m_o \times ios_w} {iops_{r_{max}}} \) \le 1.0 $$

Requests are assigned a two-dimensional value called a "ticket": _{1, bytes}_ for reads and _{m<sub>o</sub>, m<sub>b</sub> * bytes}_ for writes.

The "normalization" operation is defined as

$$ N(ticket) = \frac {ticket_0}{iops_{r_{max}}} + \frac {ticket_1}{bandwidth_{r_{max}}} $$

With that the main equation turns into

$$ \frac {d}{dt} \sum_{ticket} N(ticket) \le 1.0 $$

The time-derivative limitation is then implemented with the token bucket algorithm

# Token bucket

The algorithm creates a token bucket with a refill rate of _1.0_. Each request carries the fractional token value _tokens = N(ticket)_, with _ticket_ defined above.

The bucket also requires the _limit_ parameter, which is the maximum number of tokens it may hold. This value is calculated using the _io_latency_goal_ parameter and is the number of tokens accumulated during the _io_latency_goal_ duration.

# Slowing down the flow

Let's assume we need to reduce the rate at which requests run. This means that we want to

$$ \frac {d}{dt} \( \frac {bytes_r + m_b \times bytes_w} {bandwidth_{r_{max}} \times \alpha} + \frac {ios_r + m_o \times ios_w} {iops_{r_{max}} \times \beta} \) \le 1.0 \ \  \alpha \le 1.0 \ \beta \le 1.0 $$

There are many ways of selecting which of IOPS or bandwidth to reduce, the "general" slowing down may assume that

$$ \alpha = \beta = \frac {1}{\gamma} , \ \ \ \gamma \ge 1.0 $$

The main equation then turns into

$$ \frac {d}{dt} \sum_{ticket} \gamma \times N(ticket) \le 1.0 $$

This means that we can multiply the request cost (in tokens) by a number greater than 1.0.

# Detecting the slowdown

Let's say that

_d<sub>i</sub>_ -- the number of requests dispatched at tick _i_
_p<sub>i</sub>_ -- the number of requests processed by the disk at tick _i_
_c<sub>i</sub>_ -- the number of requests completed by the reactor loop at tick _i_

We can observe _d<sub>i</sub>_ and _c<sub>i</sub>_ in the dispatcher, but _not_ the _p<sub>i</sub>_, because we don't have direct access to disks' queues

After _n_ ticks we have

_D<sub>n</sub>_ -- total number of requests dispatched,
_P<sub>n</sub>_ -- total number of requests processed,
_C<sub>n</sub>_ -- total number of requests completed,

$$ D_n = \sum_{i=0}^n d_i $$

$$ P_n = \sum_{i=0}^n p_i $$

$$ C_n = \sum_{i=0}^n c_i $$

* Disk cannot process more than it was dispatched, but it can process less "accumulating" a queue

$$ d_i \ge p_i   \Rightarrow  D_n \ge P_n$$

* Reactor cannot complete more than it was processed by disk either

$$ p_i \ge c_i \Rightarrow P_n \ge C_n $$


Note that _D<sub>n</sub> > P<sub>n</sub>_  means that disk is falling behind. Our goal is to make sure the disk doesn't do it and doesn't accumulate the queue, i.e. _D<sub>n</sub> = P<sub>n</sub>_, but we cannot observe _P<sub>n</sub>_ directly, only _C<sub>n</sub>_.

Next

$$ D_n - P_n = Qd_n \ge 0 $$

$$ P_n - C_n = Qc_n \ge 0 $$

$$ D_n - C_N = Qd_n + Qc_n \ge 0 $$

_Qd<sub>n</sub>_ is the queue accumulated in disk. We try to avoid it. _Qc<sub>n</sub>_ is the accumulated delta between processed (by disk) and completed (by reactor) requests. We cannot reliably say that it goes to zero over time, because there's always some unknown amount of processed but not yet completed requests. So the above formula contains two unknowns and we cannot solve it. Let's try the other way

$$ \frac {D_n} {P_n} = Rd_n \ge 1 $$

$$ \frac {P_n} {C_n} = Rc_n \ge 1 $$

$$ \frac {D_n} {C_n} = Rd_n \times Rc_n \ge 1 $$

_Rd<sub>n</sub>_ is the ratio of dispatched to processed requests. If it's 1, we're OK, if it's greater, disk is accumulating the queue, we try to avoid it. _Rc<sub>n</sub>_ is the ratio between processed (by disk) and completed (by reactor) requests. It has a not immediately apparent, but very pretty property

$$ \lim_{n\to\infty} Rc_n = \lim_{n\to\infty} \frac {P_n} {C_n} = \lim_{n\to\infty} \frac {C_n + Qc_n} { C_n} = \lim_{n\to\infty} \(1 +  \frac {Qc_n} {C_n} \) = 1 + \lim_{n\to\infty} \frac {Qc_n} {C_n}$$

_Qc<sub>n</sub>_ does not grow over time. It is nonzero but bounded above by some value. Therefore,

$$ \lim_{n\to\infty} Rc_n = 1 $$

$$ \lim_{n\to\infty} \frac {D_n} {C_n} = \lim_{n\to\infty} \( Rd_n \times Rc_n \) =  \lim_{n\to\infty} Rd_n  $$

In other words, we can determine whether the disk is accumulating a queue by observing the dispatched-to-completed ratio (using _completed_, not _processed_) for long enough.

# Shard-aware dispatch

The global token bucket described above limits the total disk throughput across
all shards.  The dispatch algorithm distributes those tokens to individual
priority classes on each shard so that:

1. Each class gets a portion of the total capacity proportional to its demand:
   what it needs for the requests it has queued, capped by its configured
   shares (see below).
2. A busy shard cannot starve a quiet one — tokens accumulate independently per
   consumer, proportionally to its demand, from a shared clock counter.  The
   demand a shard publishes is the sum of demand of its active classes.
3. Scheduling supergroups (groups of classes) form an intermediate level: the
   group receives tokens as a single entity and redistributes among its member
   classes.

## Object hierarchy

```
io_group (shared across all shards)
├── io_throttler[0..1]              (one per stream: read, write)
│   └── shard_aware_token_bucket    (THE global rate limiter)
└── priority_class_data[]           (per-class bandwidth token_bucket)

io_queue (one per shard)
├── stream[0..1]                    (reference to io_throttler + local_publisher)
├── dispatch_root                   (per-shard tree root, owns satb consumers)
│   ├── priority_class_group_data   (scheduling supergroup, interior node)
│   │   ├── priority_class_data     (leaf: holds request queue)
│   │   └── priority_class_data
│   ├── priority_class_data         (root-level class, no group)
│   └── ...
└── ...
```

## Token flow

On every `poll_io_queue()` call the scheduler executes two phases:

**Phase 1 — Token distribution (top-down tree walk):**

1. `replenish_capacity(now)` — advances the global token bucket clock,
   converting elapsed wall time into tokens at the configured rate.
2. `priority_class_data.update_demand()` — every active class works out what
   it asks for on each stream this poll, and the change, if any, travels up
   the tree to the root, which publishes the shard's sum to the global bucket
   (see "Demand" below).
3. `dispatch_root.refill()` — the root's consumer drains its accumulated
   tokens from the global bucket into the root's local pouch.  Each consumer
   accumulates tokens proportionally to its published demand out of
   `total_demand` across all active consumers on all shards.
4. `dispatch_root.redistribute()` — recursively distributes the root pouch
   to children (groups and root-level classes) proportionally to their demand.
   Groups in turn redistribute to their member classes the same way.

## Demand

Shares say how the disk is split when everybody wants more than they get.  A
class that has little queued shouldn't hold a portion of the disk it cannot
use, neither against its siblings nor against the other shards, so what the
tree actually splits by is demand, worked out per class and per stream on
every poll:

```
need   = queued capacity on the stream - tokens already in the pouch
price  = tokens the disk generates over the poll interval / total demand
demand = clamp(need / price, 1, shares)
```

The price of a unit of demand comes from the global bucket: what the disk
generates over the poll interval, divided by the demand everybody published
last.  So a class asks for as many units as buy its backlog this poll, never
less than one, so that it keeps a foothold, and never more than its shares.
With a backlog larger than its full share can serve, it asks for the shares,
and the split is the share-proportional one; with a small backlog it asks for
little and leaves the rest to others.  The tokens a class is given beyond what
it uses sit in its pouch and count against its need on the next poll, so an
over-served class winds down by itself.

A group asks for what its active children ask for, capped by its own shares.
The root publishes the shard's sum to the global bucket, where it becomes the
consumer's weight, skipping changes below 1/8 of what was published last so
that a steady workload keeps the shared counter quiet.

**Phase 2 — Dispatch (per-class request drain):**

For each priority class that has queued requests and is plugged (not
bandwidth-throttled):

```
for req in class.queue:
    if class.try_consume(req.cost):
        req.dispatch()
    else:
        break   // out of tokens, wait for next poll
```

A class runs out of tokens when its portion of the global capacity for this poll
interval is exhausted.  Remaining requests wait for the next poll, where fresh
tokens will have accumulated.

## Bandwidth throttling

Independent of the demand-based dispatch budget, each class may have an explicit
bandwidth cap configured via `io_group::priority_class_data::token_bucket`.
A `bandwidth_throttler` object monitors consumption against this per-class (and
optionally per-group) bucket.  When the class exceeds its bandwidth budget:

1. `grab(tokens)` detects a deficit and calls `unplug()` on the class (or group),
   removing it from dispatch.
2. A timer is armed for the duration needed to replenish the deficit.
3. When the timer fires, `try_to_replenish()` re-checks and calls `plug()` to
   re-enable dispatch.

The plug/unplug mechanism integrates with the token distribution: unplugged
entities do not receive tokens during redistribution and do not contribute
their demand to siblings' denominators.
