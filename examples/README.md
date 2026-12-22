# Examples

Real-world examples of the public API: programs to read before you write your
own, and to run. There is one, a replicated key-value service.

`make` and `make check` don't build the example, and neither does `ci.yml`.
Build it by name with `make examples/kv`. The separate [Jepsen
jobs](../docs/development.md#continuous-integration) build and test it:
`jepsen.yml` runs without faults on all but docs-only pull requests, and
`jepsen-faults.yml` runs with faults on pull requests that touch this directory,
`tests/jepsen/` or a Jepsen workflow. Both also run nightly and by hand.

## A key-value service

`kv` is a map from keys to lists of integers, kept by three servers. `kv serve`
and `kv recover` run a server, driving the engine in
[vsr-io.h](../include/vsr-io.h). `kv client` talks to the servers with
[vsr-client.h](../include/vsr-client.h). The group can tolerate one unavailable
member without losing an answered transaction. Two servers that have started
and finished any recovery can answer as long as they reach each other.

| File | Holds |
| --- | --- |
| `kv.c` | the commands and their arguments |
| `kv-app.c` | the replicated application: transactions, the map and its limits |
| `kv-server.c` | the node: the sizes, startup, one iteration of the loop, and shutdown |
| `kv-connections.c` | TCP listener setup and the server's client connections, on the application's ring |
| `kv-ring.c`, `kv-ring.h` | the Linux ring driver: setup, submission, waiting, reaping and teardown |
| `kv-client.c` | the client: lines from stdin, answers to stdout |
| `kv-wire.c` | the bytes between client and server, which are the application's own |
| `kv-loopback` | a script that tries all of it |

Start with `kv-app.c`, which knows nothing of replication, then read the loop in
`kv-server.c`. This is how to use vsr: the application owns the ring and decides
when to wait. At startup it passes the kit's registrar to the engine and
fills `vsr_io_options.seed` using `getrandom`, retrying interruptions and
checking that all seed bytes were read before initializing the engine.
The server opens only the client listener and passes its own peer address in
`vsr_io_options.listen`. The engine binds that address and accepts peers on the
ring. Both listeners set `SO_REUSEADDR` before binding so that connections in
`TIME_WAIT` don't prevent a restart.

One iteration takes the time and completions, delivers them to
their owners, and offers COMPLETE and STOP before client requests, even if a
previous poll left a request untaken. It keeps untaken loans separate from
loans already accepted by the engine, which come back through RELEASE. When a
whole engine batch fits and polling is done, it prepares the engine's records
followed by its own. It returns the records, deadline and diagnostic data
without making a system call.

The outer loop logs and closes retired descriptors. `kv-ring.c` translates
records in place with `vsr_io_ring_prep`, submits them, and translates
completions with `vsr_io_ring_cqe`. It retries unconsumed SQ entries in place;
a short enter that cuts a linked chain is fatal because retrying only the
suffix cannot restore the link. Only the driver needs the system's io_uring
header; it uses libc, not liburing.

On shutdown the server stops arming app records, drives the replica through
STOP, and detaches it. It keeps driving until the engine reports `closed`:
all operation slots, listeners and links are free, and no stream, accepted
descriptor awaiting CLOSE, or file-slot clear remains. Once the engine is
closed and the SQ consumed, the server cancels remaining app I/O and dispatches
its terminal completions, including any raced successful accept. It keeps
the registrar alive through engine deinit. If the driver fails and quiescence
cannot be proved, the process exits without freeing buffers the kernel could
still touch; asynchronous ring close alone would not make them safe.

### Build

It needs Linux 6.18 or later, with io_uring allowed, and the tools that
[development.md](../docs/development.md) lists.

```sh
./bootstrap
mkdir -p build/asan
cd build/asan
../../configure --enable-werror
make examples/kv
../../examples/kv-loopback
```

The last line first tries the default replicated group. It kills and recovers
one server at a time, first with a kept log and then without one. In a separate
durable group it records successful appends, kills and reaps all three servers
before restarting any, checks that each reports NORMAL on its kept store, and
reads back the appends. After a clean stop, it also checks that a replicated
start refuses a durable store. This tests process loss, not power loss. The
script exits 77 if all three initial ring setups return `ENOSYS` or `EPERM`.

`make tests/integration/kv_server` builds an opt-in test of the server loop
with scripted ring and engine events. It checks the peer address, start mode
and durability passed to the engine, store refusal diagnostics, `SO_REUSEADDR`
on the client listener, and closing a client accepted during shutdown. No ring
is required to run it.

### Run it by hand

In the build directory, in three terminals, one server in each:

```sh
mkdir -p /tmp/kv/1
./examples/kv serve 1 /tmp/kv/1 127.0.0.1:7100 127.0.0.1:7000 127.0.0.2:7000 127.0.0.3:7000
```

```sh
mkdir -p /tmp/kv/2
./examples/kv serve 2 /tmp/kv/2 127.0.0.2:7100 127.0.0.1:7000 127.0.0.2:7000 127.0.0.3:7000
```

```sh
mkdir -p /tmp/kv/3
./examples/kv serve 3 /tmp/kv/3 127.0.0.3:7100 127.0.0.1:7000 127.0.0.2:7000 127.0.0.3:7000
```

The arguments are the node's number, the directory of its log, the address where
it listens for clients, and the addresses where the nodes reach each other: the
same three, in the same order, on every node. For a new group, each directory
must exist and be empty. Use `serve` only for a new group; it refuses a store
a node has already used. For a durable group, put `--durable` immediately after
`serve` on all three nodes; without it, the group uses replicated mode. Choose
the mode when founding the group and keep it for every member and restart,
even when replacing a lost store. The flag is not a way to convert a store or
an existing group.

In a fourth terminal, a client. It takes the servers' client addresses in any
order:

```sh
./examples/kv client 127.0.0.1:7100 127.0.0.2:7100 127.0.0.3:7100
```

Type a transaction, and it answers with what happened:

```text
append x 1; get x; append y -7; get z
ok append x 1; get x 1; append y -7; get z
append x 2
ok append x 2
get x; get y
ok get x 1 2; get y -7
```

End the client with Ctrl-D, and a server with Ctrl-C. Stop one server, and the
other two go on: after a second or so without the primary they elect another, and
the client finds it.

### Recover a server

Run `kv recover` with the same arguments as the original `kv serve` command,
including a leading `--durable` if the group was founded with it. The directory
must exist. Keep its log if it survived; if the disk was lost, use an empty
directory in its place. Never use `kv serve` again for a member of an existing
group, even if its directory is empty. Recovering a store in the wrong mode
exits 1 and identifies both the stored and requested modes.

- **Replicated (default):** a restarted member needs both peers running and
  reachable to recover, even if it kept its log. Wait for the new process to
  log `normal, view ...` before taking another server down. A client reply
  isn't evidence of recovery: the other two can answer on their own. If a
  second server crashes before the first has recovered, there are too few
  peers to recover either of them, even with both logs intact.
- **Durable (`--durable`):** members wait for durable storage before relying on
  it for safety. Even if all three processes die, their intact stores can
  recover acknowledged transactions once the group is back. A member starting
  with an empty store still needs both peers for quorum recovery. Serving
  requests still needs a quorum.

See [Restart and persistence](../docs/protocol.md#restart-and-persistence)
for the storage and recovery contract. Before reusing a log, the old process
and its writes must be finished. After a SIGKILL, a reaped process or a delay
is not proof that its ring can no longer change the log (see
[open/reopen-after-process-exit](../docs/design/open/reopen-after-process-exit.md)).
If the new process exits at startup with the `RLIMIT_MEMLOCK` diagnostic, wait
and retry the same `kv recover` command.

### Transactions

A line is one to four operations, separated by `; `:

- `append KEY INTEGER` adds an integer to the end of the key's list.
- `get KEY` reads the list, oldest integer first. An absent key has none.

A key is 1 to 32 letters, digits, `-`, `_` or `.`. An integer is a signed 64-bit
decimal in its shortest form: no `+`, no leading zero, no `-0`. All separators
are exactly as shown.

A transaction executes whole, in order, with none of another in between; a `get`
sees the appends before it. It is refused whole if it would make more than 4096
keys or a list of more than 50 integers.

| Answer | Meaning |
| --- | --- |
| `ok` and the operations, reads filled in | executed, once |
| `fail syntax`, `fail limit`, `fail invalid` | not executed: no transaction, a limit passed, or refused by the group |
| `info timeout`, `info clients`, `info stale` | the client gives up, and exits with status 1 |

`info timeout` says that no answer came for 5 seconds. Whether the transaction
executed, or still will, is unknown. `info clients` says that 4096 clients came
before this one, which is as many as the group takes: it remembers each of them
for good, to execute a transaction only once however often it is sent.

### What it doesn't do

- **Snapshots.** Nothing ever empties the log. It is full after about 65,000
  transactions, reads included: 64,500 at the least. A server whose log is full
  ends with status 1. The others follow, except that the last one alone is no
  group and waits for one: stop it. A log takes up to 1.25 GiB of disk.
- **Membership changes.** The three nodes are the group, for good.
- **Read barriers.** Every transaction is an entry of the log, also one that only
  reads.
- **Authentication.** Servers and clients believe whatever reaches their ports,
  and nothing is encrypted.

A server takes 16 client connections at a time; others wait until one closes. It
locks 2.3 MiB of memory for the ring. That counts against `RLIMIT_MEMLOCK`
(`ulimit -l`), which is often 8 MiB for all processes of a user together: enough
for one group of three, and not for two.
