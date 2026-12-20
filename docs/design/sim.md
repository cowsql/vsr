# Simulation

Covers: `include/vsr-sim.h`, `src/sim/sim.h`, `src/sim/world.c`, `src/sim/net.c`, `src/sim/disk.c`, `src/sim/exec.c`
Contract: `include/vsr-sim.h` (executor and registrar accessor); `include/vsr-io.h` (records and registrar)
Tests: `tests/unit/sim_world.c`, `tests/integration/executor_conformance.c`, `tests/integration/header.c`

## Purpose

The simulation provides a virtual clock, network, disk per node, seeded
generator and faults. Each node offers an executor and a registrar through
[include/vsr-sim.h](../../include/vsr-sim.h). A simulation driver uses the
same records as Linux, so the engine and application logic can run unchanged
([decisions/executor-is-the-seam](decisions/executor-is-the-seam.md),
[decisions/sans-io-application-mode](decisions/sans-io-application-mode.md)).

Applications can use the simulation from `libvsr.a` in their tests without
exposing its API to users of `vsr-io.h` alone
([decisions/separate-sim-header](decisions/separate-sim-header.md)). The
world allocates on the heap and may call a trace hook. The harness, not
the world, composes the cluster and decides what to run, when nodes
crash and which invariants hold ([harnesses.md](harnesses.md)).

## Invariants

1. **One generator.** Every random value comes from one PCG-XSH-RR 64/32
   stream seeded from `options.seed`. That covers fault draws, network
   delays, disk latencies, clock offsets and jitter, the executors'
   `random`, and the harness's `vsr_sim_random` and
   `vsr_sim_random_below`. A draw of probability 0 or 1000000 ppm, over a
   range of one value, or below a bound of 0, takes nothing from the
   stream.
2. **Replay.** Given the same seed, options and sequence of harness calls,
   every completion, delivery, fault and clock value repeats exactly. Timed
   work is one event queue ordered by (due time, sequence), where the
   sequence is one counter for the whole world. Every table is an array
   scanned in index order, never a hash table keyed by addresses. A freed
   element's index is reused lowest first
   ([decisions/single-thread-sim](decisions/single-thread-sim.md)).
3. **Nothing blocks.** The world is single-threaded. `submit_and_wait`
   starts the batch, records the node's wait and returns. Time moves only
   in `vsr_sim_advance`.
4. **Advance.** `vsr_sim_advance` delivers every event due at the current
   clock, in (due, sequence) order, before the clock moves. It moves the
   clock only to a live event or to the wake time of a node that is not
   ready and is alive. A cancelled or superseded timer, a held segment, a
   freed connection, a record on a hung disk and the events of a crashed
   node neither count nor move the clock. With nothing else left, it returns -1
   ([decisions/sim-errors-and-advance](decisions/sim-errors-and-advance.md)).
5. **Clock.** A node's executor clock is the world clock plus an offset
   that is fixed for the node's incarnation, so it is monotonic while the
   node lives. A `TIMEOUT` record fires late by a drawn jitter, never
   early.
6. **Ordered streams.** The bytes of one direction of a connection arrive
   in the order they were sent, and none is duplicated. Faults and delay
   apply only between different nodes. A node's connections to itself are
   immediate and fault-free.
7. **Durability.** A crash takes a block back at most to its durable copy:
   the content that the last completed `FSYNC` captured, that an `O_DSYNC`
   or `O_SYNC` write wrote, or that an earlier crash kept. No `FSYNC` makes
   durable what a failed one lost
   ([decisions/failed-flush-loses-data](decisions/failed-flush-loses-data.md)).
   A crash takes back a create, a rename or a removal only while no
   `FSYNC` of the directory that started after the change has completed
   ([decisions/sim-crash-loses-names](decisions/sim-crash-loses-names.md)).
   Truncation and file sizes take effect when their record completes, and
   every crash keeps them.
8. **Ownership.** The bytes a `WRITE`, `WRITEV` or `SEND` record reads do
   not change from submission until it completes, or until its `NOTIF` for
   a zero-copy send. The bytes of a provided buffer that the kernel owns do
   not change while the buffer is in its ring. A buffer handed to a ring
   overlaps no buffer a ring holds and no source of a record in flight.
   The world checks all three and aborts on a violation.
9. **Lifetimes.** A pending record holds a reference on the socket, file
   or directory it works on. `CLOSE` drops only the descriptor's
   reference, so it never completes pending records. The object, and a
   socket's `FIN`, go away at its last reference
   ([decisions/executor-close-and-unregister](decisions/executor-close-and-unregister.md)).
10. **Stale handles abort.** Executor and registrar handles both carry the
    incarnation of their node. Any operation through a handle whose node
    has crashed since it was obtained aborts the process.
11. **Completion counts.** A zero-copy send that the executor accepts
    completes twice: its result with `MORE`, then its `NOTIF`. A record
    rejected at validation completes once, with `MORE` clear
    ([decisions/zero-copy-completion-count](decisions/zero-copy-completion-count.md)).

## How it works

### Sources

- `world.c`: allocation, the generator, the trace hook, the event queue,
  the clock, scheduling and `vsr_sim_advance`, partitions, addresses,
  creation, crash and restart.
- `exec.c`: the executor and registrar operations tables. It holds
  submission, record starts, completions, chains, cancellation, timers,
  descriptors, registered files, buffer regions and rings, and the
  ownership checks.
- `net.c`: sockets, listeners, connections, segments, network faults,
  partitions and resets.
- `disk.c`: directories, files as block arrays, the crash model and the
  inspection functions.
- `src/sim/sim.h`: the internal types and the calls between these files.

### The world and its nodes

`vsr_sim_create` refuses a null `options` or `out` with `-EINVAL`, and
checks the options:

- 1 to 65536 nodes;
- a block size of 0 (meaning 4096) or a power of two of at least 512;
- file and region tables of at most 65536 entries;
- probabilities of at most 1000000 ppm;
- network delay, disk latency and fsync ranges whose minimum does not
  exceed their maximum.

The clock faults, `stall_reset_ns`, `connect_timeout_ns` and
`capacity_bytes` take any value. It seeds the generator, then boots the
nodes in index order, each drawing its clock offset. The world option
`delayed_ack_ns` sets the TCP delayed-ACK interval; zero selects 40 ms,
the Linux minimum. It is not a fault and takes no random draw.

It allocates the world, the node table, the partition matrix and each
node's root directory, and reports a failure of these as `-ENOMEM`. Every
later allocation aborts with a diagnostic on exhaustion.

Each node has its disk, its clock offset and an incarnation counter. It
also has the executor state of its incarnation: descriptors, registered
slots, buffer regions, buffer rings, an operation table and a completion
queue. A handle is a small allocation naming the node and the incarnation
it was made for; every handle lives until `vsr_sim_destroy`.
`vsr_sim_executor` and `vsr_sim_registrar` return the node's latest handle
with distinct operation tables. `update_buffer` and `buffer_ring` access
the same node tables through either interface. Bad indexes give NULL ops
and context; for crashed nodes the stale handle aborts on use. A restart
requires a fresh registrar; older handles remain stale.

`vsr_sim_set_faults` replaces the fault model. Each later draw reads the
new model; a delay, latency or stall already scheduled keeps its time, and
a node's clock offset changes only at its next restart. It checks
nothing: a probability over 1000000 ppm acts as 1000000, and a range whose
minimum exceeds its maximum yields its minimum.

A node's disk meets the world's disk faults, or its own copy when
`vsr_sim_set_node_disk` gave it one. That copy is replaced whole, unchecked,
and neither `vsr_sim_set_faults` nor a crash touches it.

### Scheduling

`submit_and_wait` refuses a whole batch that holds `user_data`
`UINT64_MAX` with `-EINVAL`, before anything runs, because the ring
reserves that value for its wake poll
([decisions/executor-conformance-cases](decisions/executor-conformance-cases.md)).
A null array with a nonzero count is `-EFAULT`. Neither records a wait,
and `*taken` is 0. Otherwise it takes the whole batch, `*taken` is
`count`, and it:

1. applies the batch's `PROVIDE` records;
2. allocates one operation for each other record, with the next world
   sequence, links each record that follows a `LINK` record to its
   predecessor (never a `GETDENTS`, nor a record to one), emits a submit
   trace event and copies what the record points at (a `LINK` on the
   batch's last record links nothing);
3. starts every record that is not waiting for a predecessor, in batch
   order;
4. records `want`, `min_wait_ns`, `deadline_ns`, and the node clock as the
   start of the wait.

A live node is ready when any of these holds (a crashed node never is):

- it never waited, which is also the state after a restart;
- it was woken;
- at least `want` completions are queued;
- its deadline has passed on its clock;
- `min_wait_ns` has elapsed since the wait started, and at least one
  completion is queued.

`reap` takes completions in the order they were posted, and clears the
wake. A node's wake time is the world time at which its deadline ends, or
its `min_wait_ns` ends while a completion is queued. The deadline gets no
jitter.

`vsr_sim_advance` pops and dispatches every event due at the current
clock, including those that dispatching schedules at that clock, and
returns how many of them did something (at most `INT_MAX`). A segment
event does something when a segment arrives. If none did, it drops
dead events from the top of the queue. It then takes the earliest of the
first live event and the wake times of the live nodes that are not ready,
moves the clock there and returns 0. When there is neither, it returns -1.
The harness runs every ready node's iteration, then advances. A ready
node is therefore run before the clock moves.

### Clock

The world clock starts at 0. A node's clock is the world clock plus its
offset, drawn from `[0, offset_max_ns]` at creation and again at each
restart. A `TIMEOUT` record's deadline is absolute or relative on the node
clock. The world converts it to world time, raises a time already past to
the current clock, and adds a jitter drawn from `[0, jitter_max_ns]`.
Additions saturate at `UINT64_MAX`, and an event due at `UINT64_MAX` is
never scheduled.

### Records

Every record starts inside `submit_and_wait`, except a chain member, which
starts when its predecessor completes. A record whose effect needs
no time completes at once, and its completion can be reaped before the
next advance. These are `NOP`, `CLOSE`, `SOCKET`, `BIND`, `LISTEN`,
`SHUTDOWN`, the socket options, `CANCEL`, `TIMEOUT_UPDATE`,
`FILES_UPDATE`, every refusal found when the record is copied or started,
and a `CONNECT` refused because nothing listens. The others wait:

- disk records wait for a latency event;
- `ACCEPT`, `RECV` and `SEND` park on their socket and are served whenever
  its state changes, which for a `SEND` with room is at once;
- `CONNECT` waits for the network delay or the connect timeout;
- `TIMEOUT` waits for its deadline.

What a record points at, other than data buffers, is copied when it is
submitted, as the kernel does at prep. That covers vectors (at most 1024,
else `-EINVAL`), paths (at most 4095 bytes, else `-ENAMETOOLONG`), socket
addresses (at most a `sockaddr_storage`, else `-EINVAL`), the first 16
bytes of an option value, the descriptors of `FILES_UPDATE` (1 to 65536,
else `-EINVAL`) and the target of `TIMEOUT_UPDATE`. A null pointer among them is `-EFAULT`.
Such a failure is kept and ends the record when it starts. A record that
carries an unknown flag, `SKIP_SUCCESS` on a multishot or zero-copy
record, or `LINK` on a multishot record is refused with `-EINVAL`. An
unknown opcode is `-EINVAL`.

Completion follows these rules:

- A terminal completion verifies the record's ownership checksum
  (invariant 8). It posts the result unless `SKIP_SUCCESS` hides a
  success, drops the record's reference on its object, and frees the
  record. A zero-copy send instead posts its result with `MORE` and stays
  until its `NOTIF`.
- A multishot `ACCEPT` or `RECV` posts each result with `MORE`, and stays
  until a terminal completion.
- In a chain, a record succeeds when its result is not negative and, for
  a record with a requested length, equals that length. The requested
  length is the bytes of a `READ`, `WRITE`, their vectored forms or a
  `SEND`; the buffer of a plain `RECV`; or the room of the provided buffer
  for a single-shot buffer-select `RECV`. The next record starts when its
  predecessor succeeds. Otherwise it and the rest of its chain complete
  `-ECANCELED`. A zero-copy send's successor starts at its result, not
  its `NOTIF`.
- `CANCEL` matches waiting records by `user_data` (the cancel record's
  `offset`), or with `BY_FD` by the object that the descriptor names now
  (`-EBADF` when it names none). A record still waiting for its chain
  predecessor, or a zero-copy send waiting for its `NOTIF`, is not
  matched. Another flag is `-EINVAL`.
  It takes them in submission order: all of them with `ALL`, the earliest
  otherwise. A disk record waiting for its latency is never cancelled; if
  the `CANCEL` cancelled nothing because of that, it completes `-EALREADY`.
  Its result is the count with `ALL`, 0 without, and `-ENOENT` when nothing
  matched. A cancelled `CONNECT` puts its socket back to unconnected.
- `TIMEOUT` completes `-ETIME`. `TIMEOUT_UPDATE` re-arms the earliest
  waiting timeout with the target `user_data` to its own deadline, with a
  fresh jitter; the old event goes stale, and it completes 0. When there is no such timeout, it completes `-ENOENT`.

### Descriptors and registration

Descriptors start at 3, and the lowest free one is taken. `VSR_SIM_ROOT`
(-100, the value of `AT_FDCWD`) names the node's root directory. A record
with `DIRECT` installs into a registered slot instead: the slot it names,
or the lowest free one with `VSR_IO_SLOT_ALLOC`. Without a table, or with
no free slot, it fails `-ENFILE`; a slot past the table is `-EINVAL`. An
occupied slot it names is replaced, and the slot's old reference dropped.

- `register_files` and `register_buffers` create their table once; a
  second call is `-EBUSY`. A size of 0, over 65536, or over the option's
  limit when that is set, is `-EINVAL`.
- `update_file` with a descriptor moves that descriptor's reference into
  the slot, which closes the descriptor; with a negative one it empties
  the slot. A slot past the table, or no table, is `-EINVAL`, and a bad
  descriptor `-EBADF`. `FILES_UPDATE` gives each slot from `offset` its
  own reference and leaves the descriptors open; -1 empties a slot. Its
  result is the count updated before the first failure, or that failure.
  A range past the table, or a `FIXED_FILE`, `FIXED_BUFFER`,
  `BUFFER_SELECT` or `DIRECT` flag, is `-EINVAL`.
- `update_buffer` of a region that a record in flight uses is `-EBUSY`
  (open/sim-kernel-divergence). A null region empties the slot; a null
  base or a size of 0 is `-EINVAL`, as is an index past the table. A
  `FIXED_BUFFER` record must lie inside its region, else `-EFAULT`.
- `buffer_ring` takes a power of two up to 32768 entries, only the
  `INCREMENTAL` flag, and ring memory aligned to 4096 bytes that holds 16
  bytes per entry. The world keeps its own copy of the provided buffers and
  never reads that memory. A second ring for one group is `-EEXIST`.
  Unregistering (0 entries) verifies the buffers the ring still holds and
  frees the ring; an unknown group is `-ENOENT`. Receives parked on the group stay, and terminate `-ENOBUFS` at
  their next delivery.
- `provide` appends buffers to the ring, all of them or none. It returns
  `-ENOENT` for an unknown group, `-EFAULT` for a null array, `-ENOSPC`
  past the ring's entries and `-EINVAL` for a buffer with a null base or
  no bytes. A `PROVIDE` record does the same before the rest of its
  batch starts, and completes only when it fails. One that carries a flag,
  or follows a `LINK` record, is `-EINVAL`.

### Network

Every node owns the `AF_INET` address `10.0.0.1 + node`.

- **Binding.** Binding to the node's address, to the unspecified address
  or to `127.0.0.0/8` binds the node itself. An `AF_INET` name is its port
  alone, so these addresses share one port space per node. Another
  address is `-EADDRNOTAVAIL`, a name in use is `-EADDRINUSE`, and a
  socket already bound or past `BIND` is `-EINVAL`. Port 0, or a `LISTEN`
  on an unbound `AF_INET` socket, takes the next port the node has not
  bound, counting from 40000 up to 65535 and around again; a restart
  starts the count over (open/sim-ephemeral-port-exhaustion). A `LISTEN`
  on an unbound `AF_UNIX` socket is `-EINVAL`. A dialing socket is never
  bound.
- **Dialing.** `10.0.0.1 + n` reaches node `n`. The unspecified address
  and `127.0.0.0/8` reach the dialing node itself. Any other address has
  no route.
- **Addresses.** An `AF_INET` socket refuses an address shorter than a
  `sockaddr_in` with `-EINVAL` and another family with `-EAFNOSUPPORT`.
  An `AF_UNIX` socket refuses another family, or no name, with `-EINVAL`.
- **`AF_UNIX`.** Names, pathname (up to its NUL) or abstract (a leading
  NUL, then every byte), are keyed by their bytes, at most 108, in a
  namespace private to each node.
- **Sockets.** Only `SOCK_STREAM` sockets of the two families exist.
  `SOCK_NONBLOCK` and `SOCK_CLOEXEC` are accepted and ignored. Another
  family is `-EAFNOSUPPORT`, another type `-ESOCKTNOSUPPORT`, an unknown
  type flag `-EINVAL`, and a protocol other than 0 (or `IPPROTO_TCP` on
  `AF_INET`) `-EPROTONOSUPPORT`. A socket record on a descriptor that is
  not a socket is `-ENOTSOCK`.

A connection has two ends, dialed and accepted. Each end has a queue of
the segments arriving at it.

- **Connect.** If there is no route to the peer, the peer is down, or the
  two are partitioned, `CONNECT` completes `-EHOSTUNREACH` after
  `connect_timeout_ns`. If nothing listens on the peer, it completes
  `-ECONNREFUSED` at once. Otherwise it arrives after a drawn network
  delay (none to itself) and checks the route and the listener again: a
  lost route completes `-EHOSTUNREACH` `connect_timeout_ns` after the
  start, a missing listener `-ECONNREFUSED`. It completes 0 once the new
  connection is queued on the listener. Bytes sent before the `ACCEPT`
  wait in the accepted end's queue. A failed or cancelled `CONNECT` leaves
  its socket unconnected. A `CONNECT` on a connected socket is `-EISCONN`,
  on a connecting one `-EALREADY`, on a listening one `-EINVAL`.
- **Accept.** `ACCEPT` takes queued connections first in, first out. It
  needs a listening socket, no flag but `MULTISHOT`, and on a multishot
  `DIRECT` accept `VSR_IO_SLOT_ALLOC`; else it is `-EINVAL`.
  When `DIRECT` finds no slot, the connection is closed, so its peer sees
  a reset, and the error ends the record; later connections stay queued.
  `LISTEN` records its backlog and never enforces it.
- **Send.** One direction holds at most 256 KiB in flight and unread
  (`VSR_SIM_SOCKET_BUFFER`); held segments count. A parked `SEND` takes
  what fits, as one segment, and completes with that length, so a result
  may be short. With no room, it waits for a receive to free some. Parked
  sends of one socket are served in submission order. A send of 0 bytes
  completes 0. An unknown flag or `BUFFER_SELECT` is `-EINVAL`, more than
  `INT32_MAX` bytes `-EINVAL`, an unconnected socket `-ENOTCONN`, and a
  send after `SHUT_WR` `-EPIPE`. On TCP, a positive zero-copy result
  with `MORE` reports acceptance. Its `NOTIF` is due `delayed_ack_ns` after
  the last accepted byte arrives, or earlier on arrival at the sender of a
  reverse segment sent on this connection after the peer received the bytes.
  This needs no `RECV` and applies on same-node TCP too. A superseded timer
  neither posts nor advances time. Held bytes start no timer; discarding
  data on teardown releases the surviving sender's borrow. Results with
  no accepted bytes need no ACK. A zero-copy
  send on `AF_UNIX` completes `-EOPNOTSUPP` and still posts its `NOTIF`
  ([decisions/send-flag-rule](decisions/send-flag-rule.md)).
- **Receive.** A `RECV` copies arrived bytes up to its buffer, and stops
  at a split boundary. With `BUFFER_SELECT` it fills the head buffer of
  its group, from the unconsumed part on an `INCREMENTAL` ring, up to its
  length when that is not 0. On an `INCREMENTAL` ring it reports
  `BUFFER_MORE` while that buffer keeps room. An empty or missing ring ends
  the receive with `-ENOBUFS`. `PEEK` copies without consuming the bytes.
  A receive completes 0 at the peer's `FIN` or after `SHUT_RD`, and
  `-ECONNRESET` after a reset; these end a multishot receive too. A
  multishot receive needs `BUFFER_SELECT` and refuses `PEEK`;
  `BUFFER_SELECT` refuses `FIXED_BUFFER`; these and an unknown flag are
  `-EINVAL`, and an unconnected socket is `-ENOTCONN`.
- **Shutdown.** `SHUT_WR` sends the `FIN` once, `SHUT_RD` ends the
  receives, and both serve the socket's parked records at once. Another
  `how` is `-EINVAL`, and an unconnected socket `-ENOTCONN`.
- **Close and crash.** When the last reference to a connected socket goes
  away, its end sends a `FIN`, discards its unread bytes and closes. Data
  that later reaches a closed end resets the connection. The last
  reference to a listening socket resets its queued connections. A crash resets every connection of the node
  and drops its listeners, whose queued connections are reset too.
- **Socket options.** `SO_KEEPALIVE`, and `TCP_NODELAY` on `AF_INET`, are
  stored as an `int` flag and change nothing; `TCP_NODELAY` on `AF_UNIX`
  is `-EOPNOTSUPP`. Another option is `-ENOPROTOOPT`. A `GETSOCKOPT` at a
  level other than `SOL_SOCKET` is `-EOPNOTSUPP`
  ([decisions/executor-conformance-cases](decisions/executor-conformance-cases.md));
  it writes 0 or 1 and returns 4. A value shorter than an `int` is
  `-EINVAL`, and a null `GETSOCKOPT` buffer `-EFAULT`.

Each segment between two different nodes meets the faults in a fixed
order, so the draws replay
([decisions/sim-splits-segments](decisions/sim-splits-segments.md)):

1. **Held.** If the connection is stalled or the two nodes are
   partitioned, the segment is queued as never due, which blocks its
   direction.
2. **Drop.** With `drop_ppm`, the segment is held the same way.
3. **Reset.** With `reset_ppm`, the segment is discarded and the `SEND`
   still completes with its length. Then the connection resets.
4. **Corrupt.** With `corrupt_ppm`, a segment of at least one byte takes
   one to three single-bit flips at drawn byte and bit positions. Two
   flips of one bit cancel (open/sim-corrupt-flips-cancel).
5. **Delay.** The arrival time is drawn from `[delay_min_ns,
   delay_max_ns]`. It is raised to the last arrival time on that end, which
   keeps the direction in order.
6. **Split.** With `split_ppm`, the segment becomes two to four pieces cut
   at drawn boundaries. One receive never crosses a piece boundary.

A held segment stalls its connection. A stall event resets the connection
`stall_reset_ns` later, as a real stack gives up, and every segment sent
meanwhile is held too. Healing the partition does not unstall it.

- `vsr_sim_partition` holds every segment in flight between the two nodes
  and stalls their connections, when it cuts a pair not already cut;
  bytes that already arrived stay readable. It ignores a node paired
  with itself. `vsr_sim_isolate` partitions a node from every other node.
- `vsr_sim_reset` resets every open connection between two nodes at once.
- A reset frees both queues, and completes the parked records of both ends
  with `-ECONNRESET`. Later records on either end get it too. A reset
  connection not yet accepted leaves its listener's queue.
- A `FIN` meets no drop, reset, corruption or split, but takes the drawn
  delay, and a stall or a partition holds it.

### Disk

Each node's disk is a tree of directories and files under one root. A
file is an inode, which outlives its last name while a descriptor holds it
or a crash may still bring the name back, and an array of blocks of
`block_bytes`. A block records:

- its current bytes;
- its durable copy, which is what a crash keeps;
- the version of its last write, and the version its durable copy holds;
- whether it was written since its last covering sync, and the last version
  that a failed `FSYNC` lost.

A block never written reads as zeros, as does a hole. The disk's used
bytes count the allocated blocks of the files that have a name or an open
descriptor. A removal that a crash undoes counts its blocks again, past
`capacity_bytes` if need be.

The disk also keeps the name changes that a crash may still undo, oldest
first. `OPENAT`, `MKDIRAT`, `RENAMEAT` and `UNLINKAT` each add one when they
create, move or remove a name.

Paths resolve from the node root, or for a relative path from an open
directory descriptor. They allow `.` and `..`; `..` of the root is the
root. A component over 255 bytes is `-ENAMETOOLONG`, an empty path or a
missing directory on the way `-ENOENT`, and a file on the way
`-ENOTDIR`. A start descriptor that is not a directory is `-ENOTDIR`, a
removed one `-ENOENT`, and `FIXED_FILE` on a path record `-EINVAL`.

- `OPENAT` honours `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_DIRECTORY` and the
  access mode, and keeps the other flags for the data records. A new file
  takes the mode in the record's `length` (masked to `07777`). It opens a
  directory read-only (else `-EISDIR`), and `O_TRUNC` truncates only with
  write access. `O_CREAT` with `O_DIRECTORY` of a missing name is
  `-EINVAL`.
- `MKDIRAT` creates an empty directory with the mode in `length`; an
  existing name is `-EEXIST`.
- `RENAMEAT` takes no flags. It replaces a target of the same kind (a
  directory only when it is empty, else `-ENOTEMPTY`), and refuses to
  move a directory into its own subtree (`-EINVAL`). The root, `.` or
  `..` on either side is `-EBUSY`, and renaming a name onto itself does
  nothing.
- `UNLINKAT` removes a file, or an empty directory with `AT_REMOVEDIR`;
  the wrong kind is `-EISDIR` or `-ENOTDIR`, and another flag `-EINVAL`. A
  removed directory that is still open stays until its last descriptor
  closes.
- `STATX` reports the type, mode, size (0 for a directory) and
  `stx_blksize`, which is the block size. With `AT_EMPTY_PATH` and an
  empty path it reports the descriptor itself. A null result buffer is
  `-EFAULT`.
- `GETDENTS` lists a directory's names as they are when its latency
  elapses, without `.` and `..`
  ([decisions/directory-listing](decisions/directory-listing.md)). A null
  buffer is `-EFAULT`.

A data record applies its effect when its latency elapses. The latency is
drawn from `[latency_min_ns, latency_max_ns]`, or from the fsync range for
`FSYNC`, so two records on one file may complete in either order. Path
records wait the same latency, and of the faults meet only `error_ppm`.

- **Checks at start.** A read on a write-only description, or a write on a
  read-only one, is `-EBADF`. A data record on a directory is `-EISDIR`
  and on a socket `-EINVAL`. A null buffer, or a `FIXED_BUFFER` one
  outside its region, is `-EFAULT`; more than `INT32_MAX` bytes is
  `-EINVAL`. With `O_DIRECT`, the offset and every length must be
  multiples of the block size, else `-EINVAL`. The address is not
  checked, as the kernel bounces it
  ([decisions/executor-conformance-cases](decisions/executor-conformance-cases.md)).
  `FSYNC` takes only `DATASYNC`, and is `-EINVAL` on a socket.
  `FALLOCATE` of 0 bytes or with a mode is `-EINVAL`.
- **Errors.** With `error_ppm`, drawn when the record completes, one of a
  kind in `error_ops` completes `-EIO`, and changes nothing unless it is the
  `FSYNC` of a file. 0 there stands for every kind but the path records. A
  kind left out draws nothing.
- **Hangs.** While `vsr_sim_disk_hang` holds a node's disk, the latency event
  of each record waits on the node once it reaches the top of the queue. The
  end of the hang puts them back with their due times and sequences, so those
  already due complete at the current clock, in their order. Starts, and so
  refusals, go on. `vsr_sim_disk_hang_ops` hangs only the kinds in its set,
  as `error_ops` names them; `vsr_sim_disk_hang` is it with every kind or
  none. A new set puts back the waiting events whose kind left it, as the end
  of a hang does, and keeps the others waiting.
- **Reads.** A read returns the bytes at completion time, short at the end
  of the file. With `bitrot_ppm`, per block read, one byte of the returned
  copy changes, and the result reports no error.
- **Writes.** A write or `FALLOCATE` that needs new blocks past
  `capacity_bytes`, or that `enospc_ppm` picks, is `-ENOSPC` and changes
  nothing. A write marks its blocks written; with `O_DSYNC` or `O_SYNC`
  they become durable at once. `FALLOCATE` allocates zeroed blocks, which
  are not marked written, and extends the size.
- **Sync.** `FSYNC`, with or without `DATASYNC`, copies the file's
  unsynced blocks when it starts. It makes each copy durable when it
  completes, unless the block's durable copy is already newer or the file
  was truncated since. A write that completes after the `FSYNC` started is
  not covered, even one submitted before it: only a `LINK` orders them.
  `FSYNC` of a directory makes durable, when it completes, the name
  changes in it that had completed when it started.
- **Failed sync.** An `FSYNC` of a file that fails loses the versions it
  copied, but for those durable by then: reads still return them, and no
  `FSYNC` makes them durable. A later write gives the block a new version,
  which is not lost. One of a directory that fails changes nothing.
- **Crash, names.** Each name change at risk, oldest first, is kept with
  `unsynced_keep_ppm` and becomes durable, or is undone. One that builds on
  an undone change is undone without a draw
  ([decisions/sim-crash-loses-names](decisions/sim-crash-loses-names.md)
  says which do).
- **Crash, blocks.** Then each block written since its last covering sync
  survives with `unsynced_keep_ppm`, and becomes durable; otherwise, and
  always without a draw when its last version is lost, it reverts to its
  durable copy, or to zeros. The size is not rolled back, so
  a torn append leaves zeros inside the file. A record whose latency had
  not elapsed never reached the disk, and is lost whole. Inodes and
  directories with no name left are freed.

### Crash and restart

`vsr_sim_crash` does these steps in order:

1. emits the crash trace event, marks the node down and bumps its
   incarnation;
2. resets the node's connections and drops its listeners, completing the
   peers' parked records;
3. verifies the source checksum of every record in flight and every
   provided buffer of its rings;
4. drops its operations, completions, descriptors, slots, regions and
   rings, without posting anything;
5. applies the crash model to its disk, and ends its hang.

The memory of the node's records and provided buffers must therefore
still be valid when the harness crashes it. The harness tears the engine
down afterwards, as a process would. Crashing a crashed node is a no-op.

`vsr_sim_restart` draws a new clock offset, clears the recorded wait,
restarts the port count at 40000 and returns a fresh handle over the same
disk. For a live node or a bad index it returns NULL ops and
changes nothing. `vsr_sim_alive` reports whether a node is up.

### Ownership checks

When a `WRITE`, `WRITEV` or `SEND` record is submitted, the world takes a
checksum of the bytes it will read. It skips this when a `FIXED_BUFFER`
address lies outside its region, or a source is null, since the record
then fails at start.
The checksum is verified at the record's terminal completion, at the
`NOTIF` of a zero-copy send, and at a crash. Destinations, such as those
of `READ` and `RECV`, are not checked.

A provided buffer's checksum covers the bytes the kernel still owns: the
whole buffer, or on an `INCREMENTAL` ring what has not been delivered yet.
It is taken when the buffer is provided and after each partial delivery.
It is verified before each delivery into the buffer (the ring's head),
when its ring is unregistered, and at a crash.

`provide` aborts when a buffer overlaps another buffer of the same call,
the owned part of a buffer that any ring holds, or the source of a record
in flight. These checks are always on. They cost a pass over the bytes
when a record is submitted and another when it completes.

### Inspection and trace

The inspection functions read a node's disk by path from its root, with no
faults and no time, whether the node is up or crashed:

- `vsr_sim_file_read` returns what a read would return now, unsynced
  writes included.
- `vsr_sim_file_read_durable` returns each block's durable copy, and zeros
  where there is none, up to the current size. It says nothing of whether
  the file's name is durable.
- `vsr_sim_file_corrupt` inverts bytes in place, up to the file's size; a
  range past it changes nothing. In a clean block the change is durable;
  in a written block it is subject to the crash model, like the write. A
  hole it touches gets a block, which counts as used bytes without the
  capacity check.
- Directory listings are in `strcmp` order of the names. An entry reports
  a file's size, and 0 for a directory.

They draw nothing from the generator.

The trace hook receives a borrowed event for each submission, completion,
delivery, drop, corruption, reset, bit rot, torn block at a crash, crash,
restart and clock move. Every posted completion is traced, a `NOTIF` and
a failed `PROVIDE` included, with its CQE flags in `bytes`. A delivery or
corruption is reported per piece at arrival, a corruption on the first
piece; a drop when a segment is held, at its send or at a partition; a
reset once per live end. The hook is called synchronously and must not
call back into the world.

## Edges

- **Records and drivers.** The world implements `vsr-sim.h`'s executor
  interface. The engine uses only the registrar for lifecycle registration
  ([io/engine.md](io/engine.md)). One suite checks both the simulation
  and the Linux test driver ([io/uring.md](io/uring.md))
  ([decisions/executor-contract-conformance](decisions/executor-contract-conformance.md)).
- **Engine seed.** The harness supplies `vsr_io_options.seed` at init.
  `io_world` draws it through the executor's `random` at open or restart,
  so the world seed replays those draws with the same harness calls
  ([decisions/engine-entropy](decisions/engine-entropy.md)).
- **Wake.** `wake` only sets a flag that makes the node ready, since there
  is no other thread to wake.
- **Harnesses.** `tests/lib/io_world`, the fault-injecting wrapper
  executor, the seeded clusters of real engines and the conformance suite
  are built on this world. [harnesses.md](harnesses.md) describes the
  harnesses and their oracles, and [testing.md](testing.md) the conformance
  suite and what each test layer proves.
- **Build.** The sources are part of `libvsr.a`
  ([decisions/one-library-archive](decisions/one-library-archive.md)). The
  world calls neither the core nor the I/O layer. It uses only library
  types and constants, libc and Linux socket, file and `statx` constants.

## Failure handling

- The world's status-returning functions return 0 or a negative errno,
  never a `VSR_*` code
  ([decisions/sim-errors-and-advance](decisions/sim-errors-and-advance.md)):
  `-EINVAL` for a bad node or argument; `-ENOENT`, `-ENOTDIR`, `-EISDIR`
  and `-ENAMETOOLONG` for paths; and `-ENOMEM` from `vsr_sim_create`.
- `vsr_sim_ready` and `vsr_sim_alive` return 0 or 1, and `vsr_sim_advance`
  returns a count, 0 or -1. With a bad node index, `vsr_sim_ready`,
  `vsr_sim_alive` and `vsr_sim_inflight` return 0, `vsr_sim_address`
  returns a zeroed address, and the calls that return nothing do nothing.
  For a crashed node `vsr_sim_ready` and `vsr_sim_inflight` return 0.
- `vsr_sim_inflight` counts the records the node's executor still holds:
  a multishot record until its last completion, a zero-copy send until
  its `NOTIF`.
- The inspection functions refuse a null world, path or output with
  `-EINVAL`, and a name buffer too small for the entry's name with
  `-EINVAL`; an entry index past the last is `-ENOENT`. The other
  functions take the world and their pointers as given.
- Executor operations return negative errnos, and records complete with
  them, as the executor contract says. A fault is one of those results,
  never an abort.
- A misuse aborts the process with a `vsr-sim: node N: ...` line naming
  the node and a value: the record's `user_data` for a changed source or
  one a provided buffer overlaps, the buffer id for a changed provided
  buffer or two that overlap, 0 for a call through a stale or null handle
  (a null handle names no node). An internal inconsistency, such as an
  object reference count going below zero, aborts the same way.
- Memory exhaustion or a size overflow after creation aborts with a
  `vsr-sim: out of memory` or `allocation overflow` line, naming no node.

## Tests

- `tests/unit/sim_world.c` checks:
  - the error vocabulary;
  - the clock offset, timer jitter, waits and wake;
  - advance order, counts and the -1 return;
  - partitions;
  - the lifetime rules of `CLOSE` and of ring unregistration;
  - the crash model for blocks with `unsynced_keep_ppm` 0, 1000000 and
    between;
  - the crash model for names: what comes back and what goes when nothing
    unsynced is kept, which `FSYNC` covers a change, the used bytes, and
    with a rate between, each rule of what builds on what, the order and
    the number of the draws, and replay;
  - the disk faults of one node, the kinds `error_ops` names and the draws
    they take, hangs, and what a failed `FSYNC` loses;
  - directory operations and inspection;
  - replay of a fault-heavy scenario across two worlds with one seed;
  - the single completion of a rejected zero-copy send, and other contract
    details;
  - the registrar's shared tables, bad node index and fresh handle after
    restart;
  - in forked children, the aborts for ownership violations, stale
    executor handles and registrar handles used after a crash or restart.
- `tests/integration/executor_conformance.c` runs one set of scenarios
  over the simulation and over io_uring, each in a forked child, and
  prints some answers the contract leaves open (a short send's length,
  which record a `BY_FD` cancel takes, the cancel of a completing write).
- `tests/integration/header.c` includes `include/vsr-sim.h` and
  `src/sim/sim.h`, after the other public headers, under the strict
  compile flags; it checks no simulation layout.
- The engine, stream, snapshot and seeded-cluster tests run on the world,
  through [harnesses](harnesses.md). `test_sim_registrar` in `tests/unit/engine.c`
  drives a replica lifecycle with the direct registrar and simulated records.

## Known limits

- In a few cases the contract leaves open, the simulation answers
  differently from Linux (open/sim-kernel-divergence):
  - it never cancels disk work;
  - `BY_FD` cancels the earliest match;
  - `update_buffer` under a pending record is `-EBUSY`;
  - misaligned `O_DIRECT` requests are refused;
  - short sends follow its 256 KiB buffer.
- `LISTEN` never enforces its backlog, and the parked sends of one socket
  complete in submission order. A caller may rely on neither.
- Duplication and reordering within a connection are not modelled, since
  sockets are ordered byte streams. Reordering between connections comes
  from their independent delays. A node's traffic with itself meets no
  faults.
- Nothing bounds `offset_max_ns`, so a node clock can reach
  `VSR_NO_DEADLINE`, which `now` must stay below
  (open/sim-clock-offset-unbounded).
- A node that has bound every port from 40000 to 65535 makes the next
  ephemeral bind loop forever (open/sim-ephemeral-port-exhaustion).
- A corruption fault can leave a segment's bytes intact while the trace
  reports it (open/sim-corrupt-flips-cancel).
- `SOCKET` refuses `AF_INET6`, which the real host accepts
  (open/sim-inet6-socket).
- `vsr_sim_set_faults` and `vsr_sim_set_node_disk` check nothing, so a model
  `vsr_sim_create` would refuse takes effect as described under "The world
  and its nodes".
