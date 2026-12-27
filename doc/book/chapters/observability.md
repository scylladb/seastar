# Observability {#ch:observability}

A server in production is a black box that someone must look into: to
see that it's healthy, to understand why it got slow last Tuesday, and
to plan how many machines it will need next year. It answers in three
ways. Its log tells of the events worth telling. Its *metrics* are
numbers that it keeps about itself, such as requests served, bytes
written or memory used, which a monitoring system collects every few
seconds and draws as graphs. And tracing is the record of what happened
to a single request, or to a single disk access. Earlier chapters used
Shoal's log since [chapter](#ch:getting-started), and mentioned some of
the metrics that Seastar keeps about itself: the I/O scheduler's, in
[chapter](#ch:io-scheduler), the scheduling groups', in
[chapter](#ch:scheduling-groups), the memory's, in
[chapter](#ch:memory), and the stall detector's, in
[chapter](#ch:stalls). This chapter shows how to collect them, and how a
program adds metrics of its own; Shoal's version 15[]{index="Shoal!version 15@version 15"} does, and serves
them all on its admin API. It also answers a question that every new
Seastar user asks, sooner or later: why does `top` say that a server
that's hardly busy uses all of its CPUs?

## Metrics {index="metrics"}

A metric is a number with a name, such as `shoal_store_keys`, the number
of keys in Shoal's store. It can also have [*labels*]{index="metrics!labels" .main}, each a pair of a
name and a value, which tell apart several instances of the same metric.
One label is always there, without the program asking for it: Seastar
labels every metric with the shard that it comes from, unless the
program sums the metric over the shards, as below. So Shoal on two
shards has two numbers named `shoal_store_keys`, one for each shard. In
the text format of Prometheus, below, they look like this, where
`shard` is the label's name, and `"0"` and `"1"` its values:

```
shoal_store_keys{shard="0"} 0.000000
shoal_store_keys{shard="1"} 4.000000
```

The number is one of a few kinds:

- A [*counter*]{index="metrics!counter" .main} only grows, such as the number of requests served. What
  matters is its rate, how much it grew in the last minute, which the
  monitoring system computes.
- A [*gauge*]{index="metrics!gauge" .main} goes up and down, such as the number of open connections.
- A [*histogram*]{index="metrics!histogram" .main} counts events in buckets, by a value of each event, such
  as requests by how long they took, from which the monitoring system
  estimates percentiles.

A metric holds no number of its own. The numbers are the program's
ordinary variables, usually one of each on every shard, which it updates
as it works, a counter with a plain `++`, as cheap as it can be. A
metric only exports such a variable, under a name, with a kind and
labels, so that a monitoring system can read it. Shoal's store already
keeps many such variables on each shard: `data`, its table of keys,
whose size is the number of keys; `used_memory` and `evicted_keys`, which
[chapter](#ch:memory) added for `--maxmemory`; and `connected_clients`,
`blocked_clients`, `net_input_bytes` and `net_output_bytes`, which Shoal
9's `INFO` reports ([chapter](#ch:networking)). Shoal 15 exports them, so
that its operators can watch them, and adds two more statistics for its
metrics to report.

A program registers its metrics in a
[`metrics::metric_groups`]{index="`seastar::metrics::metric_groups`" .main},
from `<seastar/core/metrics_registration.hh>`, an object whose
destruction unregisters them, so it's usually a member of the object
whose variables the metrics export. Shoal's is a member of each shard's
store, next to the two new statistics:

```{.cpp include="shoal/v15/commands.hh" snippet="store-metrics"}
```

`calls` counts each command's calls, as shown below, and `log_stats`,
from Shoal's `log.hh`, counts what the shard's log did: the bytes that
it wrote, and its flushes, how many and how long they took. These counts
can't be members of the log object, `append_only_log`, because a rewrite
replaces that object with a new one, whose counts would start again
from zero, while a counter metric must never go back. So the store keeps
the counts, and each log object, the old one and the new one, has a
pointer to them, and adds to them:

```{.cpp include="shoal/v15/log.hh" snippet="log-stats"}
```

Shoal's `shoal_main()`, after it has started the store on every shard,
registers each shard's metrics:

```{.cpp include="shoal/v15/main.cc" snippet="register-metrics-call"}
```

`register_metrics()` adds them to the store's `metric_groups`, with the
functions of `<seastar/core/metrics.hh>`:

```{.cpp include="shoal/v15/commands.cc" snippet="register-metrics"}
```

Each metric is made by a function of its kind:
[`make_gauge()`]{index="`seastar::metrics::make_gauge()`" .main},
[`make_counter()`]{index="`seastar::metrics::make_counter()`" .main} or
[`make_histogram()`]{index="`seastar::metrics::make_histogram()`" .main}.
A metric reads a variable,
which it is given by reference, such as the store's `evicted_keys`, or
calls a function, such as the lambda that returns the size of the
shard's table. Either way, the metric reads the number only when the
metrics are collected, on its shard: until someone asks, it costs
nothing.

A metric's full name is its group's name and its own, joined by `_`,
after a prefix that the program chooses when it serves the metrics, as
the section "Prometheus" will show: here, `shoal`. Its kind is in the
line before its values, `# TYPE`. With one client connected, which sent `MSET a 1 b 2 c 3 d 4` and `GET a`, the `clients`
group looks like this, in the text format of Prometheus, without the
descriptions:

```
# TYPE shoal_clients_blocked gauge
shoal_clients_blocked{shard="0"} 0.000000
shoal_clients_blocked{shard="1"} 0.000000
# TYPE shoal_clients_connected gauge
shoal_clients_connected{shard="0"} 1.000000
shoal_clients_connected{shard="1"} 0.000000
# TYPE shoal_clients_received counter
shoal_clients_received{shard="0"} 90
shoal_clients_received{shard="1"} 0
# TYPE shoal_clients_sent counter
shoal_clients_sent{shard="0"} 12
shoal_clients_sent{shard="1"} 0
```

The client's connection is on shard 0, which counted its bytes, though
its four keys are all on shard 1.

The calls of all the commands are a single counter, `commands_calls`,
whose label `command` is the command's name, rather than a counter of
its own for each command, such as `get_calls`. With one name, a query
can add up the calls of all the commands, or pick some of them, by the
label. In `register_metrics()`, the object `command_label`, of the
class [`metrics::label`]{index="`seastar::metrics::label`"}, stands for
the label's name, `command`, and calling it with a value, as
`command_label(sstring(name))` does, gives a metric the label with that
value. Every call of a command adds one to its shard's entry of the
store's `calls`:

```{.cpp include="shoal/v15/main.cc" snippet="count-calls"}
```

`set_skip_when_empty()` leaves out a counter that is still 0, so a
command that nobody called isn't reported at all, and `aggregate()`
sums the counters of all the shards into one, when they are collected,
since which shard received a call says little.

Labels have a cost, though: each value of a label is another number to
collect, on every shard, and to store in the monitoring system. Shoal's
commands are a few dozen, but a label whose values are a server's tables,
or its clients, can multiply the metrics without limit. ScyllaDB has
metrics for each table, labeled with its keyspace and table, and by
default reports only a few of them, each summed over the shards, so
that a table adds one number for each of them rather than one for each
shard; the full set must be enabled in its configuration.

Shoal has one histogram, `log_flush_latency`, of how long the log's
flushes took. Its `make_histogram()` takes a function that returns a
[`metrics::histogram`]{index="`seastar::metrics::histogram`"}, from
`<seastar/core/metrics_types.hh>`. That is a plain struct of the
histogram's current numbers: how many events there were, their sum,
and the buckets, each an upper bound and how many events were up to it.
It has no way to record an event: the program must keep a histogram of
its own, add each event to it, and convert it to a
`metrics::histogram` only when the metrics are collected.

Seastar has no public class for keeping a histogram, so programs write
their own. ScyllaDB's `approx_exponential_histogram` has finer
buckets: it divides the range between each power of two and the next
into a few buckets of equal width. Its histograms of latencies have
four in each range, so their buckets' upper bounds are 640, 768, 896,
1024, 1280, 1536 microseconds, and so on.
Seastar keeps a copy of ScyllaDB's class, which it uses for the
`reactor_stalls` histogram of [chapter](#ch:stalls), but in the
namespace `seastar::metrics::internal`, which a program shouldn't use.
Shoal's histogram, like Redpanda's `log_hist`, has buckets of powers of
two. It counts the flushes' latencies, in microseconds, with one
increment for each flush:

```{.cpp include="shoal/v15/latency.hh" snippet="latency-histogram"}
```

### Metrics that must agree {index="metrics!collector"}

Seastar reads each metric separately when it collects them, so two
metrics that describe the same thing may disagree, if the thing changes
between their reads. Shoal's replication has such metrics. In
[chapter](#ch:rpc), a replica keeps a copy of the keys of another
server, its primary, by fetching the changes that each of the primary's
shards keeps in its feed. On the primary, each shard reports how many
bytes of changes its feed has received, `replication_feed_bytes`, and
how many of those the replica hasn't fetched yet,
`replication_lag_bytes`. A change that arrives between the two reads
counts in one number but not in the other.

A [`collector`]{index="`seastar::metrics::collector`"} avoids this. It copies the state once, when the shard's metrics
are collected, before any of them is read, and every metric made from
it reads that copy. Shoal's collector copies three of the feed's
numbers, the third being how many times a replica asked for a copy of
all the shard's keys:

```{.cpp include="shoal/v15/replication.cc" snippet="replication-metrics"}
```

## Prometheus {index="Prometheus"}

Seastar exports the metrics for [Prometheus]{index="Prometheus"}, the
monitoring system that ScyllaDB and Redpanda both use. Monitoring with
it has three parts:

1. The program, such as Shoal, answers an HTTP request with the
   *current* values of all its metrics. It keeps no history of them.
2. Prometheus is a database of numbers over time. It sends that request
   to each server that it monitors, periodically, once a minute by
   default, and keeps the history of every metric.
3. Prometheus answers queries about that history, in its own query
   language, from its web page or over HTTP. Grafana, a separate
   program, draws such queries as graphs, on dashboards. ScyllaDB's
   monitoring stack comes with Prometheus, Grafana and dashboards for
   ScyllaDB's metrics.

Seastar doesn't serve the metrics by itself. The program must run an
HTTP server, and add the route `/metrics` to it with
[`prometheus::add_prometheus_routes()`]{index="`seastar::prometheus::add_prometheus_routes()`" .main},
from `<seastar/core/prometheus.hh>`. ScyllaDB runs an HTTP server just
for its metrics, on port 9180 by default. Shoal adds the route to the
admin API server that it already runs ([chapter](#ch:http)):

```{.cpp include="shoal/v15/main.cc" snippet="prometheus"}
```

The prefix goes before every metric's name, Seastar's own too, so that
all the metrics of a program are told apart from those of the others
that the same Prometheus collects: ScyllaDB's begin with `scylla_`, and
Shoal's with `shoal_`. A query returns the metrics of all the shards,
which the shard that serves it collects from the others. Without
parameters, it returns all of them, hundreds of lines even for Shoal on
two shards, mostly of Seastar's own metrics:

```
$ shoal -c2 --admin-port 8080 &
$ redis-cli MSET a 1 b 2 c 3 d 4
OK
$ redis-cli GET a
"1"
$ redis-cli GET b
"2"
$ curl localhost:8080/metrics
...
# HELP shoal_commands_calls Calls of the command
# TYPE shoal_commands_calls counter
shoal_commands_calls{command="mset"} 1
shoal_commands_calls{command="get"} 2
...
# HELP shoal_store_keys The keys on this shard
# TYPE shoal_store_keys gauge
shoal_store_keys{shard="0"} 0.000000
shoal_store_keys{shard="1"} 4.000000
...
```

The query can ask for less, as Seastar's `doc/prometheus.md` describes.
`__name__` selects metrics by name, or by the beginning of their name,
with a `*`, and may be given several times. A label's name selects by
that label's value, a regular expression. `__help__=false` leaves out
the descriptions, and `__aggregate__=false` shows each shard's own
values of the metrics that are summed:

```
$ curl 'localhost:8080/metrics?__name__=store*&__help__=false'
# TYPE shoal_store_evicted_keys counter
shoal_store_evicted_keys{shard="0"} 0
shoal_store_evicted_keys{shard="1"} 0
# TYPE shoal_store_keys gauge
shoal_store_keys{shard="0"} 0.000000
shoal_store_keys{shard="1"} 4.000000
# TYPE shoal_store_used_memory gauge
shoal_store_used_memory{shard="0"} 0.000000
shoal_store_used_memory{shard="1"} 400.000000
```

Prometheus itself asks for all of them, and adds a label of its own,
`instance`, the address that it collected them from, so that one
Prometheus can collect the metrics of many servers and tell them apart.
Its configuration can also give it the query's parameters:

```yaml
scrape_configs:
  - job_name: shoal
    static_configs:
      - targets: ['localhost:8080']
    params:
      __name__: ['commands*', 'reactor_utilization']
```

A program with many shards has many metrics: Seastar alone registers
109 for each shard of Shoal's, besides Shoal's own. Asking only for
those that a dashboard draws makes each collection cheaper, for the
program and for Prometheus.

Prometheus's query language, PromQL, filters, adds up and
differentiates the histories of the numbers:
`rate(shoal_commands_calls[1m])` is each command's calls per second, over
the last minute; `sum(shoal_store_keys)` is the keys of all the shards,
of all the servers; and `sum by (instance) (shoal_store_keys)` is the
keys of each server.

The program can also change its metrics while it runs, as Prometheus's
own [*relabeling*]{index="relabeling" .main} does:
[`metrics::set_relabel_configs()`]{index="`seastar::metrics::set_relabel_configs()`" .main},
from `<seastar/core/metrics_api.hh>`, takes a list of rules, each of
which matches metrics by their names and labels, with a regular
expression, and drops them, keeps them, changes a label's value, or
removes a label. ScyllaDB reads such rules from a file that its
configuration names, so that its operators can drop the metrics that
they don't collect. A label whose name begins with two underscores
isn't exported at all, but rules can still match it: ScyllaDB marks the
per-table metrics that it sums over the shards with `__per_table="node"`,
so that rules can pick them out.

### Grafana {index="Grafana"}

[Figure](#fig:grafana-calls) is a Grafana panel of Shoal's `GET` and
`SET` calls per second, over seven minutes in which `valkey-benchmark`
sent first 3,000 `SET`s a second, then 8,000 `GET`s and 1,000 `SET`s,
then nothing, and then 2,000 `GET`s and 4,000 `SET`s.

![Grafana's panel of the calls per second of Shoal's `GET` and `SET`
commands, as Prometheus collected them every 5 seconds, under a
changing load.](figures/grafana-calls.svg){#fig:grafana-calls}

We ran Shoal, Prometheus and Grafana on one machine, the last two in
Docker containers, as the script `figures/grafana/run.sh`, in the
book's sources, does. Prometheus collected Shoal's metrics every 5
seconds, with a configuration like the one above. Grafana is usually
configured from its web pages, but it can also read its data sources and
dashboards from files, its [*provisioning*]{index="Grafana!provisioning" .main}, when it starts. Its only
data source was that Prometheus, and `timeInterval` tells Grafana how
often Prometheus collects, so that its queries don't ask for points
closer together than that:

```{.yaml include="figures/grafana/provisioning/datasources/prometheus.yaml" snippet="datasource"}
```

A dashboard is a JSON document, which Grafana can also export from its
web pages. Ours has one panel, a time series, whose
query is the PromQL expression to draw, and whose `legendFormat` names
each of the lines that the query returns, by its `command` label. Its
`rate()` looks back only 15 seconds, three collections, so that the
lines follow a change of the load within seconds, rather than over a
minute:

```json
"targets": [
  {
    "refId": "A",
    "expr": "rate(shoal_commands_calls{command=~\"get|set\"}[15s])",
    "legendFormat": "{{command}}"
  }
]
```

The rest of the panel's JSON gives the lines colors, and draws `set`
dashed, so that the two can be told apart in gray too. Grafana
showed the panel with a warning, from Prometheus: the name of a
counter should end with `_total`, so `rate()` can't tell that
`shoal_commands_calls` is a counter. Seastar doesn't add `_total` to
the names of counters, so most of them, Seastar's own too, get this
warning, but their rates are right all the same. We cropped the warning
out of the figure, and darkened Grafana's faint grid lines, for print.

## How much CPU is Seastar using? {index="CPU usage"}

As [chapter](#ch:how-seastar-runs-your-code) explained, a shard that runs
out of work doesn't sleep immediately: it polls for new work for a while
first, 200 microseconds by default, because waking a sleeping thread
takes longer than that. A shard that gets a little work every 100
microseconds therefore never sleeps, and to the operating system, and to
`top`, it uses its whole core, however little work it does. Seastar's
own metrics tell the two apart:

- [`reactor_utilization`]{index="metrics!`reactor_utilization`"}, a
  gauge: the share of the last five seconds in which the shard had
  work. A shard counts as idle from the moment that a poll finds no
  work, so polling while idle doesn't count.
- `reactor_cpu_busy_ms`, a counter of the same: the milliseconds in
  which the shard had work.
- `reactor_cpu_used_time_ms`, a counter of the CPU time of the shard's
  thread, as the operating system counts it, polling and all: what
  `top` shows.
- `reactor_sleep_time_ms_total` and `reactor_awake_time_ms_total`, the
  wall-clock time asleep and awake, and `reactor_cpu_steal_time_ms`,
  the time that the shard wanted to run while something else ran on its
  core, which on a virtual machine includes the hypervisor's other
  guests.

We ran Shoal with two shards, on two cores of their own, and a client on
another core, which sent `GET` requests for 1,000 keys, so that both
shards had work: the shard that holds the client's connection reads
every request, executes those of its own keys, and sends the others to
the other shard. Over ten seconds, `top`, as computed from the thread's
CPU time, and Shoal's metrics said, in the best of three runs, for
shard A, which has the client's connection, and shard B, the other:

| Clients | Idle polling | Requests/s | A: `top` | A: utilization | B: `top` | B: utilization |
|---:|---|---:|---:|---:|---:|---:|
| 0 | default | 0 | 0% | 0% | 0% | 0% |
| 1 | default | 98,580 | 87% | 48% | 100% | 5% |
| 1 | none | 62,624 | 45% | 31% | 13% | 6% |
| 8 | default | 258,148 | 85% | 65% | 85% | 65% |
| 8 | none | 252,040 | 70% | 62% | 70% | 62% |

An idle Shoal uses no CPU at all. With one client, shard B received a message every 20 microseconds or so, did 5% of real work,
and polled the rest of the time: `top` said 100%. With
`--idle-poll-time-us 0`, the shards sleep as soon as they run
out of work, `top` agrees with the metrics, give or take the cost of
going to sleep and waking up, and that cost shows elsewhere: the one
client got 36% fewer replies a second, since each of its requests
now waited for a shard to wake up. With eight clients, the shards had
work two thirds of the time, and polled through much of the rest: `top`
said 85%, and without idle polling 70%, for 2% fewer requests.

So to know how much CPU a Seastar server really needs, look at
`reactor_utilization`, not at `top`. The difference between them is
idle polling: CPU time that the server takes only because nothing else
wants that core, and that costs nothing on a machine dedicated to the
server. On a machine shared with other programs, idle polling takes
CPU time from them, which is what `--overprovisioned`, which sets the idle
polling to zero among other things, and `--idle-poll-time-us` are for.
`perf stat`, as [chapter](#ch:futures-and-promises) used it, counts what
the CPU really did, in instructions and cycles, which is the measure to
compare two versions of a server by, for a given load.

## Logging, again {index="logging"}

Shoal has logged since [chapter](#ch:getting-started), with a
`seastar::logger`, whose level `--logger-log-level` and
`--default-log-level` set. A few more things matter in production.

**Where the log goes.** By default to the standard error, with each
line's time and shard; `--logger-ostream-type stdout` sends it to the
standard output instead, `--log-to-syslog` to the system's log, and
`--logger-stdout-timestamps` chooses between real time, the time since
the machine booted, and none, for a log that a service manager such as
systemd stamps itself.

**A level that changes while the program runs.** A logger is one
object, which all the shards share, and its level is an atomic
variable, so changing it on any shard changes it on all of them, and
[`global_logger_registry()`]{index="`seastar::global_logger_registry()`"},
from `<seastar/util/log.hh>`, finds a logger by its name.
ScyllaDB's REST API has an operation that sets a logger's level, which
operators use to turn on `debug` for a while without restarting a node;
exercise 1 adds one to Shoal's admin API.

**A message that may come in floods.** A server that logs every failed
connection logs thousands of lines a second when the network fails, and
the log then hides more than it shows, and costs the CPU that the
server needs. A
[`logger::rate_limit`]{index="`seastar::logger::rate_limit`" .main}
lets one message through each interval, and counts the others, which it
reports with the next message that it lets through:

```{.cpp include="shoal/v15/main.cc" snippet="rate-limit"}
```

Each message needs a rate limit of its own: two messages that shared
one would share its interval, so a flood of one would hide the other,
and the count of dropped messages would mix them. A `static` variable
in the function gives this message its own rate limit, kept between
calls, and `thread_local` gives each shard its own, since a shard's
messages are its own business, and a `rate_limit` isn't safe to share
between threads.

A message whose level is off costs little: the logger checks the level
before it formats anything, so when `debug` is off, a `debug()` call
costs only a comparison. But C++ evaluates a function's arguments
before calling it, so an argument that takes work to compute, such as a
summary of all the keys, is computed even when the message isn't
logged. Such a call is better guarded with the logger's `is_enabled()`:

```cpp
if (shoal_log.is_enabled(log_level::debug)) {
    shoal_log.debug("keys: {}", summarize_keys());
}
```

## Tracing {index="tracing"}

Metrics count, and a log tells of events, but neither shows what
happened to one request. A *trace* records events as they happen, each
with its time, so that we can follow a single request, or see what
happened at the moment that something went wrong. Seastar does not
provide a mechanism for tracing an application's requests. ScyllaDB,
for example, traces a CQL request, when asked to, with tracing of its
own, which writes each step to tables that the user can read.

What Seastar does have is tracepoints of LTTng, Linux's tracer for
programs, in its I/O scheduler, which Seastar is built with by default.
They record every disk request at three moments: when the program
queued it, when Seastar's I/O scheduler dispatched it to the kernel,
and when it completed. The time between the first two is how long the
scheduler held the request back, behind the requests of other classes,
so as not to overload the disk; the time between the last two is how
long the disk took. Metrics such as `io_queue_delay`
([chapter](#ch:io-scheduler)) give only one number for each class, but
a trace shows every request, so it can tell why a particular write was
slow: because the disk was slow, or because Seastar made it wait.

`io_queue_queued` records the request's file descriptor, an identifier,
its direction (0 for a write), its class, which is the number of its
scheduling group, its offset and its length. `io_queue_dispatched`,
`io_queue_completed` and `io_queue_cancelled` record only the
identifier, which a later request may reuse once this one is done.
When nobody traces, a tracepoint is a load, a test and a branch that
isn't taken: we timed one in a loop, on the laptop, at less than a
nanosecond. While a session records it, it took about 60 nanoseconds,
and each event took about 40 bytes. A session records every disk
request of the programs that it traces, which a busy server can afford
for the seconds or minutes around a problem. For a problem that comes
rarely, LTTng's *snapshot* mode keeps only the latest events, in
memory, and writes them out when asked, such as right after a slow
request was noticed. LTTng's session daemon, `lttng-sessiond`, must run
before the program starts, and then a [*session*]{index="tracing!session" .main} records the
tracepoints of any program, which `babeltrace2` prints. With
`--appendfsync always`, each `SET` waits for a write to the disk; where
does its time go?

```
$ lttng-sessiond --daemonize
$ lttng create shoal-io --output=/tmp/trace
$ lttng enable-event -u 'seastar_io:*'
$ lttng add-context -u -t procname
$ lttng start
$ shoal -c2 --appendfsync always &
$ redis-cli SET a 1
$ redis-cli SET b 2
$ lttng stop
$ babeltrace2 /tmp/trace
[12:57:34.871359827] (+?.?????????) host seastar_io:io_queue_queued:
  { cpu_id = 0 }, { procname = "shoal" }, { fd = 43,
  req_id = 0x60000018BB80, direction = 0, pclass = 0, offset = 0,
  length = 4096 }
[12:57:34.871370556] (+0.000010729) host seastar_io:io_queue_dispatched: ...
[12:57:34.871491264] (+0.000120708) host seastar_io:io_queue_completed: ...
[12:57:35.440848310] (+0.569357046) host seastar_io:io_queue_queued:
  { cpu_id = 1 }, { procname = "reactor-1" }, { fd = 44,
  req_id = 0x601000155B80, direction = 0, pclass = 0, offset = 0,
  length = 4096 }
[12:57:35.440871770] (+0.000023460) host seastar_io:io_queue_dispatched: ...
[12:57:35.441506605] (+0.000634835) host seastar_io:io_queue_completed: ...
[12:57:35.453387412] (+0.011880807) host seastar_io:io_queue_queued:
  { cpu_id = 1 }, { procname = "reactor-1" }, { fd = 44,
  req_id = 0x601000155B80, direction = 0, pclass = 0, offset = 4096,
  length = 4096 }
[12:57:35.453394076] (+0.000006664) host seastar_io:io_queue_dispatched: ...
[12:57:35.453691311] (+0.000297235) host seastar_io:io_queue_completed: ...
```

Shard 0, whose thread keeps the program's name, wrote the file in which
Shoal records its number of shards, as it started. Then each `SET`, both
of keys on shard 1, wrote a block of shard 1's log, at offsets 0 and
4,096, since each commit pads its last block, as
[chapter](#ch:files-and-storage) explained. The first write waited 23
microseconds in Seastar's queue, and the disk took 635 microseconds; the
second waited 7, and the disk took 297. A `SET`'s time is the disk's:
Seastar's queue adds only microseconds.

A trace shows more when two kinds of work compete for the disk.
`BGREWRITEAOF` writes the whole store into a new log, as fast as it can,
in the scheduling group `rewrite` ([chapter](#ch:scheduling-groups)),
while clients' changes go on being written to the old log. We traced
Shoal on one shard, with about 50 MB of keys and `--appendfsync always`,
while a client sent 200 `SET`s a second, and `BGREWRITEAOF` ran. Our
disk is fast: the rewrite took 0.3 seconds, and Seastar's queue held no
request back, since Seastar, told nothing about the disk, sends it
every request immediately ([chapter](#ch:io-scheduler)). But the disk itself,
busy with the rewrite's writes of 128 KB, took twice as long for each
`SET`'s write, a median of 311 microseconds instead of 144.

Then we told Seastar, with `--io-properties`, that the disk writes only
20 MB a second, so that its scheduler had to choose, and the rewrite
took 3.1 seconds. Here are a few events from the middle of it:

```
[14:36:22.110778549] (+0.000025692) host seastar_io:io_queue_queued:
  { cpu_id = 0 }, { fd = 40, req_id = 0x6000001BDC00, direction = 0,
  pclass = 3, offset = 17170432, length = 65536 }
[14:36:22.110779354] (+0.000000805) host seastar_io:io_queue_queued:
  { cpu_id = 0 }, { fd = 40, req_id = 0x6000001BDB80, direction = 0,
  pclass = 3, offset = 17235968, length = 65536 }
[14:36:22.111112941] (+0.000333587) host seastar_io:io_queue_queued:
  { cpu_id = 0 }, { fd = 19, req_id = 0x6000001BDB00, direction = 0,
  pclass = 0, offset = 232853504, length = 4096 }
[14:36:22.111113930] (+0.000000989) host seastar_io:io_queue_dispatched:
  { cpu_id = 0 }, { req_id = 0x6000001BDB00 }
[14:36:22.111188655] (+0.000074725) host seastar_io:io_queue_completed:
  { cpu_id = 0 }, { req_id = 0x6000001BDB00 }
[14:36:22.114485079] (+0.003296424) host seastar_io:io_queue_dispatched:
  { cpu_id = 0 }, { req_id = 0x6000001BDC00 }
[14:36:22.114607380] (+0.000122301) host seastar_io:io_queue_completed:
  { cpu_id = 0 }, { req_id = 0x6000001BDC00 }
```

The rewrite queued two writes of 64 KB to the new log, file descriptor
40, in class 3, its scheduling group. A third of a millisecond later, a
`SET` queued a write of 4 KB to the old log, descriptor 19, in class 0,
the main group: the scheduler dispatched it within a microsecond, and
the disk wrote it in 75 microseconds. The rewrite's first write waited
3.7 milliseconds before the scheduler dispatched it. Over the whole
rewrite, its writes waited a median of 3.7 milliseconds, and up to 9;
the `SET`s' writes waited a median of 2 microseconds, and the disk took
a median of 162 microseconds for them, almost as little as with no
rewrite at all. The scheduler kept the rewrite from crowding out the
clients' writes, and the rewrite took longer instead. Seastar's
`doc/io-tracing.md` shows more, such as how `bpftrace` measures the same
times while the program runs, without recording a trace.

## Exercises

1. Add an operation to Shoal's admin API that sets a logger's level,
   such as `PUT /v1/loggers/shoal?level=debug`, and one that lists the
   loggers and their levels. What happens if the name is wrong?

2. Add a histogram of how long each command takes, from when its
   request is read until its reply is ready, for `GET` and `SET`. How
   much does keeping it cost, in instructions per request? Measure with
   `perf stat`.

3. One client sends `GET` requests for a single key, as fast as it
   can. Which of Shoal's metrics, and Seastar's, show which shard does
   the work? Why does `commands_calls`, even with
   `__aggregate__=false`, not show it?

4. Seastar's metric `reactor_utilization` is 100% minus the share of
   the last five seconds in which the shard was idle. What does a
   graph of it show, sampled every 15 seconds, when Shoal is busy one
   second in every ten? What would show it better?
