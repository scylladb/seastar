# Patterns of sharded servers {#ch:patterns-of-sharded-servers}

[Chapter](#ch:designing-a-sharded-application) designed one sharded
server, Shoal, step by step. This chapter steps back, to the patterns
that its design used, which sharded servers use in general, and to a
few that Shoal didn't need, but that larger servers, such as ScyllaDB
and Redpanda, depend on.

## The patterns so far {index="patterns of sharded servers" .main}

[Chapter](#ch:talking-between-shards) and
[chapter](#ch:designing-a-sharded-application) met most of the patterns that a
sharded server uses, some of them under other names. Here they are
together. The sections named are
[chapter](#ch:designing-a-sharded-application)'s, unless another chapter is
named, and "below" means this chapter:

| Pattern | The problem it solves | Where |
|:----------------|:---------------------------|:----------------|
| Partitioning | Each piece of data has one owner, which keeps it and serves it | "Dividing the data" |
| Connections on every shard | Every shard shares the work of reading requests and writing replies | "Connections on every shard" |
| Forwarding | A request arrives at one shard, for data that another owns | "Forwarding a request" |
| Batching | One message between shards carries many requests | "Many requests in flight"; [chapter](#ch:talking-between-shards), "One word at a time, or in batches" |
| Ordering across shards | A client's requests go to several shards, but are executed and answered in order | "Many requests in flight" |
| Fan-out | A request on many shards' data, whose results are combined | "Commands on many keys" |
| Broadcast | Every shard must do something, or know something | "Commands on many keys"; "Pub/Sub on every shard" |
| Data that every shard reads | Data that is read on every request, and rarely changes | "Pub/Sub on every shard"; below |
| Control plane on one shard | Decisions about the whole server or cluster | Below |
| Only on shard 0 | A limit or count for the whole server | "Limits and stopping"; [chapter](#ch:talking-between-shards), "A service with one instance" |
| Waiting on several shards | One wait for an event on any of several shards | "Waiting on several shards" |
| Limiting calls between shards | One shard floods another with calls | [chapter](#ch:talking-between-shards), "Limiting the calls a shard receives" |
| Hot spots | Load that dividing the data doesn't divide | "Hot spots" |
| Moving data | A division of the data that must change while the server runs | Below |

Within each shard, a server uses patterns of another kind, which
earlier chapters showed: limiting the work in progress with semaphores
([chapter](#ch:coordination)), running background work under a gate,
and stopping it ([chapter](#ch:clean-shutdown)), and isolating kinds of
work from each other with scheduling groups
([chapter](#ch:scheduling-groups)).

The rest of this chapter looks closer at the three patterns that
[chapter](#ch:designing-a-sharded-application) used only in a small
way, or not at all, and that larger servers depend on.

## Data that every shard reads {index="replicated data" .main}

Shoal's Pub/Sub channel sets
([chapter](#ch:designing-a-sharded-application)) are one example of
data that most sharded servers have: data that every shard reads, often
on every request, and that changes much less often than it's read.
Shoal has a little of it: besides the channel sets, its TLS
credentials, which [chapter](#ch:networking) reloads on every shard
when the certificate changes. ScyllaDB has much more: the schemas of
its tables, and which nodes of the cluster hold which data. There are three
places to keep such data, and each suits a different kind of it:

| Where | Reading it | Changing it | Memory |
|:---------------|:-----------------|:-----------------|:---------------|
| Only on shard 0 | A hop to shard 0, except on shard 0 | One write, on shard 0 | One copy |
| A copy on every shard | Free: the shard's own copy | Every shard must be told | A copy per shard |
| One shared immutable version | Free: any shard reads it | A new version, handed to every shard | One copy |

Only on shard 0, the design of Shoal's `--maxclients`, suits data that
changes about as often as it's read, or is read rarely. A copy on every
shard suits small data that is read often. Its memory is multiplied by
the number of shards, which a server with a hundred shards notices.

Pub/Sub's channel sets could have been kept only on shard 0. But then a
`PUBLISH` on any other shard would first make a hop to shard 0, to ask
for the set, before the hops to the subscribers' shards. With a copy on
every shard, `PUBLISH` makes no such hop, and the price is paid when a
set changes, since every copy must change. A set changes only when a
shard gets its first subscriber to a channel, or loses its last, which
in the usual uses of Pub/Sub, such as chat rooms and notifications, is
rare: subscribers stay for a long time, and receive many messages.
Shoal is built for these uses. (Exercise 2 of
[chapter](#ch:designing-a-sharded-application) asks when shard 0's
copy would be better.)

Copies stay correct under three rules, which Pub/Sub followed. Each
change is decided by one shard, which tells all the others. While a
change is on its way, some shards know it and others don't, so every
reader must be correct with either version, or the shard that made the
change must wait until every shard knows it before it acts on the
change, as `SUBSCRIBE` waits before it confirms. And one shard's changes
must reach every shard in the order in which they were made, which
Pub/Sub ensures by telling one change at a time.

Pub/Sub changes its copies in place, which is enough for it: a `PUBLISH`
reads its shard's copy once, and doesn't wait in between. But code that
reads such data, waits, and reads it again, may need to find the same
version, and then the data shouldn't change in place at all. Each
version of it is an immutable object, held by an
[`lw_shared_ptr<const T>`]{index="immutable versions" .main}
([chapter](#ch:object-lifetime)). A reader copies the pointer when it
starts, and keeps it until it's done, so it sees one version
throughout, however long it waits. A change builds a new version, often
by copying the current one and changing the copy, and then replaces the
pointer that new readers copy. Readers that started earlier keep the
old version, which is destroyed when the last of them lets go of it.

That's also the third place to keep the data. A version that never
changes can be read by any number of shards simultaneously, so it
doesn't need a copy on every shard. The shard that builds a version
hands each shard a `foreign_ptr` to it, made with `foreign_ptr::copy()`
([chapter](#ch:shared-nothing)), which makes sure that it's destroyed on
the shard that allocated it. This saves memory, at the price of reading
memory that another shard allocated, which on a large server may be on
another NUMA node, and slower to reach.

ScyllaDB and Redpanda use all of these, on data much larger than
Shoal's, as the next sections show.

## A control plane on one shard

Where do the changes to such data come from? In Shoal's Pub/Sub, any
shard makes them, for its own subscribers. But data that describes the
whole server, or the whole cluster, is usually changed in one place:
one shard, usually shard 0, decides every change, and the other
shards only receive the results. This splits the server into a
[*control plane*]{index="control plane" .main}, which decides how the
server is set up, and a [*data plane*]{index="data plane" .main},
which serves the requests, on every shard. ScyllaDB's group 0, the Raft
group through which a cluster's nodes agree on its schemas and its
topology, runs on shard 0 of each node, and so does Redpanda's
controller, which manages its topics. Changes are rare, and need care,
such as agreement with the other nodes, so it's simpler to make them in
one place, while the requests, which are many, are served on every
shard, from its own copy.

## Data that every shard reads, in large servers {index="replicated data!in ScyllaDB and Redpanda"}

ScyllaDB and Redpanda have much more data that every shard reads than
Shoal has; their live configuration
([chapter](#ch:lessons-from-large-code-bases)) is only one example. In
ScyllaDB, the largest are the schemas of the tables, and the *token
metadata*, which says which nodes of the cluster hold which data. In
Redpanda, they're the cluster's topics, its members, and the leaders of
its partitions. Every request reads
some of it, on whatever shard the request runs. Both projects keep it
the way Shoal does: only one shard, the control plane's, decides on a
change, and every shard reads its own copy. But they need three things
that Shoal's channel sets don't.

The first is that a request must see one version of the data, from its
start to its end. A write that reads the token metadata once to choose
its replicas, waits, and reads it again to count their replies, must
not see a different version the second time. So ScyllaDB uses the
immutable versions above, and never changes a version in place. A
version is held by a `token_metadata_ptr`, an
`lw_shared_ptr<const token_metadata>`, and a request keeps the pointer
for as long as it runs. A change makes a new version, and points the
shard to it, while the old version lives until the last request that
holds it ends. ScyllaDB can then wait for that: before it goes on to the
next step of a change to the cluster, it waits, on every shard of every
node, until no request uses an older version.

The second is that every shard must switch to the new version, or none.
Making a shard's copy allocates memory, and may fail; if one shard
failed after the others had switched, the shards would disagree. So
ScyllaDB's `replicate_to_all_cores()` works in two steps. First, every
shard makes its copy of the new version, and switches to nothing yet;
this step may fail. Then every shard switches, which only replaces a
pointer, and can't fail. Schemas change shard by shard too, and a
schema that a request carries to another shard, in a
`global_schema_ptr`, waits there until that shard has the schema
itself.

The third is memory. A copy on every shard multiplies the data's memory
by the number of shards, which on a large server is over a hundred.
ScyllaDB's [*tablet map*]{index="tablets"}, which says where each piece
of each table is, grows with the number of tables, so since 2023,
ScyllaDB keeps one copy of it, which all the shards share. Each shard's
token metadata holds a `foreign_ptr<lw_shared_ptr<const tablet_map>>`
to it. Sharing is safe because the map never changes: a change makes a
new map, copied from the old one, and replaces the pointer. And the
`foreign_ptr` frees the map on the shard that allocated it
([chapter](#ch:shared-nothing)). The price is reading memory that
another shard allocated, which may be on another NUMA node, and slower
to reach. A comment in ScyllaDB's code, about another structure that it
copies to every shard, suggests the middle way: one copy for each NUMA
node.

Redpanda keeps its copies the same in another way: it copies the
changes, not the data. Its controller, on shard 0, is a Raft state
machine. Every command that it applies, such as creating a topic, it
applies on every shard, to that shard's copy of the topic table, and
then it checks that every shard got the same result. The copies stay
the same as long as applying a command is deterministic, without the
cost of copying data between shards, at the cost of doing the same work
on every shard.

## Data that moves between shards {index="data, moved between shards"}

Shoal's hash never changes, so a key stays on its shard for as long as
the server runs. That's simple: every shard computes any key's owner by
itself, and a request always finds its key where it was. But a fixed
division can't adapt: a shard that happens to hold more data, or more
popular data, than the others, stays busier than they are.

ScyllaDB and Redpanda divide their data into larger pieces, and keep a
map of which shard holds each piece: ScyllaDB's
[*tablets*]{index="tablets"}, each a range of a table's rows, and
Redpanda's partitions. The map is data that every shard reads, and
because it's a map, and not a fixed function, they can change it, and
move a piece from one shard to another while the server runs. ScyllaDB
has moved tablets between the shards of a node, to balance their load,
since 2024, and Redpanda moves partitions between cores, continuously
if its `core_balancing_continuous` setting asks for it.

Moving a piece without stopping its requests takes a careful sequence
of steps. ScyllaDB's, for a tablet, are these. First, writes go to both
the old shard and the new one, while reads still go to the old one.
Then the tablet's data is copied to the new shard. Then reads go to the
new shard, and only then do writes stop going to the old one, which
drops its copy. Each step is a new version of the tablet map, and
before the next step, ScyllaDB waits until no request still uses an
older version, so that no request misses a write, or reads from a shard
that doesn't have the data yet. Moving data doesn't help with one hot
key, though: as [chapter](#ch:designing-a-sharded-application)'s "Hot
spots" said, no division of the data can divide the requests of one
key.

## Exercises

1. Shoal's TLS credentials ([chapter](#ch:networking)) are data that
   every shard reads, and that changes rarely, when the certificate is
   renewed. Which of the three places of "Data that every shard reads"
   does Shoal keep them in? Why not in one immutable version that all
   the shards share?

2. Shoal's `--maxclients` count is kept only on shard 0
   ([chapter](#ch:designing-a-sharded-application), "Limits and
   stopping"). Could it be kept in a copy on every shard instead, under
   the three rules that keep copies correct? What would admitting a
   connection cost then, and what could go wrong?

3. In the steps that move a tablet from one shard to another, in "Data
   that moves between shards", what would go wrong if reads moved to
   the new shard before the data was copied? And if writes stopped
   going to the old shard before reads moved to the new one?
