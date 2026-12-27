# Patterns of sharded servers {#sol:patterns-of-sharded-servers}

## Exercise 1

A copy on every shard: each shard has its own credentials, which it
builds before it starts accepting. One version that all the shards
share wouldn't work, because credentials are Seastar objects, and
Seastar's objects belong to the shard that made them. `tls::listen()`
takes them in a `shared_ptr`, whose reference count isn't atomic, so
every connection on shard 3 that copied the pointer to shard 0's
credentials would change that count from the wrong shard. The
"immutable version" place is for plain data, such as a map, that
nothing changes once it's built, not for objects that do work of their
own.

The changes also follow the pattern of a control plane on one shard:
only shard 0 watches the certificate's files, decides that they've
changed, and rebuilds the other shards' credentials. The rules that keep
copies correct hold too. Every reader is correct with either version: a
new connection gets the old certificate or the new one, and both are
valid while the old one hasn't expired.

## Exercise 2

It could be kept correct, but admitting a connection would cost much
more. The count changes on every connection that opens or closes, about
as often as it's read, which is exactly the data that the chapter says
suits shard 0. With a copy on every shard, every new connection, and
every closed one, would have to tell every shard, which on a server with
a hundred shards is a hundred messages instead of one.

Worse, admission is a decision, not just a read: "is there room? then
take it" must happen as one step. Two shards that each read their copy,
saw one free place, and each admitted a client, would together go over
the limit, since neither knew of the other's client yet. To prevent that,
every admission would have to be ordered with all the others, by one
shard deciding them, and that's shard 0's count again, with copies to
keep up to date besides.

## Exercise 3

If reads moved to the new shard before the data was copied, a read
would find the tablet's data missing, or partly copied, and return
wrong results: a key that exists would look absent. Writes that arrived
after writes began to go to both shards would be there, but older data
wouldn't.

If writes stopped going to the old shard before reads moved to the new
one, a write would go only to the new shard, while reads still went to
the old one, which doesn't have it. A client could write a value, read
it back, and get the old value. Writing to both shards for the whole
time that either is read is what makes both orders safe: whichever
shard a read goes to has every write that finished before it.

Since each step is a new version of the tablet map, and requests that
started earlier hold older versions, there's one more condition: before
the next step, no request may still use the version before the previous
step. A read that started before reads moved could still be on the old
shard when writes stop going there, which is why ScyllaDB waits until
every request that uses an older version has ended.
