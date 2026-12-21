# Seeded I/O scheduler

Covers: `tests/fuzzy/iocluster.c`, `tests/fuzzy/iocluster.h`, `tests/fuzzy/iocluster_disks.c`, `tests/fuzzy/iocluster_harsh.c`, `tests/fuzzy/iocluster_network.c`, `tests/fuzzy/iocluster_damage.c`, `tests/fuzzy/iocluster_kernel.c`, `tests/fuzzy/iocluster_clients.c`
Contract: `tests/README.md` (how to run it); this doc holds its arguments, flags and oracles
Tests: the program checks itself; make check runs it with its defaults.

## Purpose

`tests/fuzzy/iocluster` explores schedules of faults over the whole I/O
stack. From one seed, a run draws a group of three to five members, a
durability mode, the sizes of its limits, logs and engines, and a sequence
of actions: requests, checkpoints, crashes and restarts, partitions and
network faults, disks that fill, fail or hang and recover, damaged files,
kernel shortages, and client programs that run the client library, read, and
crash. Each member is a real engine, core and store of
`tests/lib/io_world` ([harnesses.md](harnesses.md)) on its own node of one
simulated world ([sim.md](sim.md)), driven through `include/vsr-io.h`'s loop
as a caller would ("Nodes and replicas"). Safety is checked after every action. Once the faults
stop, the group must converge and answer requests, also with one member
down.

It is the I/O world's counterpart of the core's seeded scheduler
([testing.md](testing.md) "The layers"). Under flag `32` its group changes
its membership too: that family has a doc of its own,
[iocluster-members.md](iocluster-members.md), which also says what becomes
different here for a replica outside the group.

## Invariants

1. **One seed, one run.** A run is a function of its seed, step count and
   profile. Every choice the program makes comes from `tests/lib/random`,
   stream 55, seeded with the seed; the simulated world is seeded with it
   too. Nothing reads a wall clock, an address or the environment but the
   arguments, `IOW_TRACE` aside.
2. **A flag draws only when it is set.** A family of faults consumes
   choices, of the program's stream or of the world's, only when its flag is
   in the profile. Adding or changing a family leaves the schedules of the
   profiles without its flag as they were, so a recorded seed keeps
   replaying.
3. **Faults stay inside the failure model** ([model.md](model.md)
   "Assumptions", [testing.md](testing.md) invariant 5): the budget below
   holds at every moment, and every injected outcome is one the contract it
   stands for allows.
4. **Liveness only once faults stop.** Progress is demanded only in the end
   phase, after every fault has ended and every member has been started
   again.
5. **Every action is checked.** The oracles below run after every action;
   `io_world`'s W1 to W5 and W7 run as each operation arrives.

## How it works

### Arguments

`./tests/fuzzy/iocluster SEED COUNT STEPS [trace|quiet] [PROFILE] [SEEDS]`
reads as the core scheduler's (`tests/README.md` "Seeded cluster
scheduler"): `COUNT` runs from `SEED` on, each of `STEPS` actions, under
`PROFILE`, a sum of the flags below. `COUNT` is 1, `STEPS` 200 and `PROFILE`
0 when left out; the fourth argument is `trace` or `quiet`. `trace` prints
every action on one line with stable member and client indices after the
world's time in milliseconds. With `SEEDS` (`quiet` required) it runs seeds
`SEED..SEED+SEEDS-1`, prints `FAIL` and the header of each failing seed and
a summary, and exits 1 on any failure. Without arguments it runs what
`make check` runs: seeds 3, 11 and 12 under profiles 2, 260 (`4` and `256`),
1983 (`1`, `2`, `4`, `8`, `16`, `32`, `128`, `256`, `512` and `1024`), and 36
(`4` and `32`), then seed 3 under profile 2180 (`4`, `128` and `2048`), 200
actions each. Flag `64` and unknown flags are refused with exit status 2. Each
run prints its header before it acts: the seed, the profile, the members, `f`,
the mode, the clients and every drawn size, then the replay command
`./tests/fuzzy/iocluster SEED 1 STEPS trace PROFILE`; and after its end
phase a line with what it answered, its crashes and restarts, the highest
`checkpoint_op` and the world's time. Under flag `256` the header adds the
programs, lanes, keys, request timeout and the bound `IOC_OPEN_MAX`, and the
line adds the library's requests answered, the requests abandoned, the reads
answered of each kind, and the program restarts with and without saved state;
with flag `32` too, the `NEW_EPOCH` replies taken by lanes (those that moved one
on), by queries and by reads, and the calls of `vsr_client_learn`.
Trace lines name programs and lanes by their indices from 1.

### Nodes and replicas

Without flag `32` a run has as many nodes, `ioc.nodes`, as members in the group
it starts with, `ioc.members`, whose replica `i` is on node `i`; under it 7, some
of them with no replica. `ioc.member[i].replica` is the id of the replica that
node `i` holds, 0 for none; replica `r` is held by the node of index
`(r - 1) % ioc.nodes` (`ioc_index`); and a restart attaches the replica its
node holds, with the latest membership known to be committed, `ioc.known`, as its
seed. Crashes, damage, disk faults and kernel shortages are drawn among the nodes
that hold a replica, I7's victim among the members of `ioc.known`, and the base's
requests go only to those. Partitions and resets are drawn among all nodes.
"Member `i`", in the trace and in "Actions", is node `i`.

### Profile flags

| Flag | Adds |
| --- | --- |
| none | Always: requests from drawn clients at drawn members; checkpoints; crashes and restarts of one member at a time, while every other is available; both modes, drawn per seed; sizes drawn within ordinary ranges |
| `1` | Warm start: 16 committed requests and a published checkpoint on every member before the first action. If the requests left a member without one, each member gets a `CHECKPOINT` hint, and client 1 commits 64-byte requests, one at a time and 20 ms apart, until every member has published, within 60 s of world time. Such a request makes a PREPARE of one entry, so once `log_cache_entries` of them are committed the cache pins no batch of large commands, and a capture deferred for its payload bytes (decisions/capture-deferral-under-pressure) starts even at flag `2`'s least budget |
| `2` | Extremes: block sizes from 512 bytes to 4 KiB, slabs of 16 to 64 KiB, and commands from 64 bytes to the largest one slab carries; one seed in four takes the smallest log, write-behind and limits that attach (ranges below) |
| `4` | Partitions: cut or heal a pair of nodes, isolate a node, heal all |
| `8` | Harsh crashes: unsynced blocks and names lost at a crash, crashes in any state and of several members within the budget, under `VSR_DURABLE` outages of the whole group, and crashes soon after a store was created |
| `16` | Disks: one, several or every member's disk fills, fails or hangs, then recovers |
| `32` | Membership changes: learners that join, additions, removals, and the replacement of a member that died ([iocluster-members.md](iocluster-members.md)) |
| `128` | Network faults: drawn drop, corrupt, reset, split and delay rates, and resets of a pair's connections |
| `256` | Client programs: the client library's lanes, over requests of a key-value store, linearizable and causal reads, and program crashes with and without saved state ("Clients") |
| `512` | Damage: damaged or lost files of a member that is down, bit rot on the reads of one that is up, on at most `f` members |
| `1024` | Kernel shortages: link, listener and slot-clear records and engine submissions refused with errnos of the shortage and environment classes |
| `2048` | TCP partition retransmission: modifies flag `4` without adding actions or draws. Held TCP data waits for a retry on the same connection rather than causing a stall/reset. Without `4` this flag has no effect |

Flag `64`, the core scheduler's read
barriers, is not used: the client programs of `256` ask them, since a read's
barrier comes from the library and its value from the key-value state.

### A run

1. **Configuration.** In this order: the mode, one each in two; three to
   five members, `f` two with five and one otherwise; the clients, one to
   `IOC_CLIENTS`, 8; the core limits, the store options, the
   engine limits, the timeouts, a `checkpoint_interval` short enough for
   checkpoints to come often, and the world's latencies, in the ranges
   below; then flag 2's sizes, which replace some of those; then, in the
   family table's order, each set family's `configure`. The ranges are
   such that every drawn configuration attaches (`io_world` checks it): no
   draw is made again. Under flag 2 a slab that would carry no 64-byte
   command doubles until it does, with no draw.
2. **Start.** The world opens with `ioc.faults` and the run's block size
   (`iow_open_sim_sized`), each set family sets the world's fields it needs
   (its `open`), every node opens, the
   mesh is made, every member attaches with `VSR_START_NEW` and the group is
   `NORMAL` within 60 s of world time; the directory of the stores is
   synced (`iow_sync_root`).
3. **Steps.** Each of `STEPS` actions draws a family, among the set ones
   with something to do, by its weight, and takes one of its actions; the
   base's weight is 10, that of `4` and of `128` 2 each, that of `1024` 3,
   that of `32` the sum of what it can do, at most 6, and that of `256` the sum
   of what its programs can do, at most 10. The world
   then runs for a drawn span of 1 ms to three view timeouts, each set family's
   `tick` runs, and the oracles are checked. A set family with a `drive` hook,
   those of `32` and `256`, is driven between the world's rounds (`iow_run_until`);
   without one the span is a plain `iow_run_for`, so that those schedules are
   what they were before the hook (invariant 2).

| Draw | Range |
| --- | --- |
| Core limits | `input_leases` 16 to 24, `pending_requests` 4 to 16, `batch_entries` 2 to 16, `log_cache_entries` 32 to 64, `client_cache_entries` 8 to 32, `command_bytes` a multiple of 64 from 64 to 1024, `message_bytes` from `command_bytes` + 64 to 4096; the others `io_world`'s |
| Store | the log grows from the smallest to 8 slots, or one in two is fixed at the smallest plus 1 to 3, at most 8; `max_entries` 64 to 256; write-behind 4 to 32 blocks; 1 to 4 writes in flight; `FDATASYNC` or `DSYNC`; direct I/O or not; flush interval 5 to 50 ms; 512-byte blocks |
| Engine limits | `links` 2 × (nodes − 1) + `streams`, plus 0 to 4 (`io_world` closes no idle link, so both links of a simultaneous dial stay, two per peer, and each stream takes one more; with fewer, a member whose peers hold every link can fetch no checkpoint and never leaves its view change), `link_queue` 4 to 16, `streams` 4 to 6, `stream_window` 2 to 3, `events` 16 to 24, `ops` 16 to 64; `slabs` from what the pool's shares and the replica's lease regions take, plus 4, to 128; slabs of 16 KiB |
| Flag 2 | blocks of 512, 1024, 2048 or 4096 bytes; `slab_bytes` 16, 32 or 64 KiB, doubled while the slab carries no 64-byte command (16 KiB with 4 KiB blocks and `batch_entries` from 14); `command_bytes` the largest command one slab carries and `message_bytes` that command plus `manifest_bytes` (`iow_largest_command`), up to 64 KiB (`IOW_COMMAND_MAX`); `pinned_payload_bytes` the least `vsr_layout` takes, at least 64 KiB. One seed in four, the smallest the core and store take: `input_leases` `transfers` + 8, so 10; `pending_requests`, `batch_entries`, `log_cache_entries`, `client_cache_entries`, `max_entries` and writes in flight 1; `pinned_payload_bytes` the least; write-behind one byte (`io_world` takes 0 for its default, and one byte holds a STORE while any byte is unwritten, as 0 does); the log fixed at its fewest slots (`iow_smallest_segments`) |
| Timeouts | heartbeat 5 to 20 ms, view timeout 3 to 8 heartbeats, retry 2 to 10 ms, transfer timeout 50 to 200 ms, `checkpoint_interval` 4 to 32 |
| World | disk latency from 1 µs to 5 to 50 µs, fsync from 1 µs to 20 to 200 µs, network delay from 1 µs to 20 to 200 µs, `stall_reset_ns` and `connect_timeout_ns` 100 ms, no network fault; a crash keeps every unsynced block and name, but with flag `8` |
4. **End phase**, below.

### Clients

The base's clients, `iow_client(1)` to `iow_client(8)`, run in every profile,
and flag `256` adds programs beside them.

**The base's.** A client has at most one request outstanding. It sends its next
number to a drawn member, as a command of a drawn size from 64 bytes to the drawn
`command_bytes` (under flag 2, one command in eight is `command_bytes`
itself), and sends the same request again, the same number and the
same bytes, after `NOT_PRIMARY` or `BUSY` (once `retry_ns` has passed), after
a wait without a reply, and after the member it waits on crashes. It sends
to the primary the last reply named, if that member is up, else to a drawn
member that is up. The wait is drawn at one to four view timeouts with each
number, and doubles at each resend, up to 32 view timeouts, so that a
member holding requests unanswered doesn't take every lease of its caller.
An `EXECUTED` reply moves it to its next number. `OK`, `NOT_PRIMARY` and
`BUSY` are the replies `docs/vsr-api.md` allows such a client, and
`STALE_REQUEST` to a number below its current one: a member that held an
earlier send answers so once the newer request is known. Any other status
fails the run.

**Programs (flag `256`).** A run draws, in this order: the programs, `P`, 1 to
3; the lanes of each, `L`, 1 or 2; the keys, `K`, 2 to 6, named `k0` to `k5`;
the request timeout, 1 to 4 view timeouts. The backoff is `retry_ns`, up to 8
view timeouts. Every replica runs `tests/lib/kv_application.c`
(`iow.application`).

- *A program* is one `vsr-client.h` arena with room for five members, and its
  saved state: the last image it exported and the bodies of its pending requests.
  It saves after it opens its lanes, after every begin, before the attempt is
  sent, and after a DONE one time in two. One that starts with no saved state is
  seeded with `ioc.known`; one that has its state knows its image's membership
  alone, however old.
- *Following the group* (flag `32`) is the library's work, by the replies its
  lanes get. The program gives it `ioc.known` (`vsr_client_learn`) only when none
  of the members it holds is in `ioc.known` any more: then nobody it could ask is
  left, and a deployment's discovery would answer. A program idle while
  {1, 2, 3} becomes {1, 2, 4} and then {1, 4, 5} gets no help: it sends to 1 and
  follows its `NEW_EPOCH`. One idle until {4, 5, 6} is told. A run that stalls
  although a member is left shows a defect of the library.
- *An incarnation* is `iow_client(n)`, `n` from 9 to 24. Every lane opened takes
  a new one, never used again, and a run has at most `IOC_INCARNATIONS`, 16, of
  them. The store's `max_clients` is then 24, 25 with flag `32`. It bounds the
  clients admitted and sizes arenas, but no file, so the configurations that flag
  `2` draws attach with it as with 8.
- *A request* is a command on one drawn key: `set kN v<client>.<number>`, so
  that every value set is unique (4 in 8), `incr kN` (2), `del kN` (1) or
  `get kN` (1).
- *The transport.* An attempt, a query or a read goes to the replica the library
  names, which must be one of the membership it holds; if that replica is down, or
  its node no longer holds it, it is lost. One attempt in 16 is lost besides, one
  in 16 also goes to another replica that is up, a learner or a removed one among
  them, and one reply in 16 is lost. The library's deadlines bring the retries.
  The transport does not shed load based on the engine's queue depth. If the
  engine cannot accept an event, `io_world` keeps it for a later poll and
  offers CORE COMPLETE and STOP ahead of it. The reply hook queues each reply
  with its time, and the library gets it between two rounds of the world.
- *A read* is one at a time for each program, linearizable or causal: the
  library gives the barrier and the target, and a linearizable read with no
  known primary becomes causal. Its deadline is 1 to 8 view timeouts ahead. At
  READ_READY the program takes its key's value from the replica's state, and
  gives `fence.applied` to `vsr_client_observe`. It drops the read on a refusal,
  on a crash of the member or its own, and after 32 view timeouts. No read is
  sent to a down member or one that no longer holds the target replica.
- *The base's commands never change the map*, and the programs' model relies on
  it: kv reads one as text that ends at the first zero byte of its 8-byte
  number, while the shortest command that changes the map has five bytes, so it
  would take a number of 2^32. Neither do the administrator's: kv executes no
  control entry.

At most `IOC_OPEN_MAX`, 12, operations are open at once: a request per lane
(6), a read per program (3), and the requests that crashes without saved state
abandon (`IOC_ABANDONED`, 3 a run), which stay open to the end. It is checked at
each begin, and lies below the checker's window, `LIN_WINDOW`, 16.

### Failure budget

The budget is [model.md](model.md)'s: at most `f` members may have lost
unrecovered safety state. A member *owes a recovery* from its peers:

- from its crash, under `VSR_REPLICATED`;
- in both modes, from damage drawn on it, from its replica failing, and from
  a crash before its store was `READY` for the first time or while that holds
  nothing durable yet (`ioc_forgets`);

until a status after its next start reports it `NORMAL` as a member. `WARMING`
does not clear the debt ([iocluster-members.md](iocluster-members.md) "Failure
budget"). At most `f` members owe a recovery at once, and successive restarts
don't reset it. Under
flag `32` that holds in each configuration in force
([iocluster-members.md](iocluster-members.md) "Failure budget"). So
under `VSR_REPLICATED` at most `f` members are down or recovering at once,
while under `VSR_DURABLE` any number of members whose disks hold their
state may be down, the whole group included: there a member that is down
counts only if it owes a recovery, and one whose store holds something durable
owes none by its crash. A fault the budget forbids is not drawn.

Partitions, network faults, disk faults and kernel shortages don't count:
they take no state away.

### Actions

- **Base.** By weight: submit requests (8), each idle client beginning one
  with three chances in four and each client that is due sending its own
  again; let the world run for two to ten view timeouts (1); crash a
  member while every member is available, up, `NORMAL`, not failed and
  owing nothing, and the budget allows it (2); restart a member that is
  down, or whose replica failed (crashed first), with `VSR_START_RECOVER`
  (3). Each restarted member fetches checkpoints over a caller stream or
  not, as drawn. A failed member whose disk flag `16` has failing
  (`ioc_disk_fails`) is only crashed, and a member down on such a disk is
  not drawn: an open must not meet that fault, and a later restart finds the
  member out of it.
- **`4`.** By weight: cut a pair of members that isn't cut (3), isolate a
  member that another still reaches (1), heal a pair that is cut (3), heal
  everything (1) (`vsr_sim_partition`, `vsr_sim_isolate`). A cut lasts
  until a heal or the end phase. With `2048` also set, the world opens with
  `partition_retransmit` enabled, as noted in the run header: held TCP data
  resumes at the next unblocked retry, not at heal ([sim.md](sim.md)
  "Network"). Without `2048`, partitions use the default stall/reset mode.
- **`8`.** At open, the world's `unsynced_keep_ppm` is drawn from 0 to
  999999, printed in the header, and kept to the end. By weight: crash a
  member that is up, in any state, while others are down or recovering, if
  the budget allows it (2); start a member that is down again and crash it
  once more (1). Of the crashes, one in four, when there is one, is aimed
  at a member whose store became `READY` with a log made since its last
  start (a `VSR_START_NEW`, or a recovery that found an empty log with no
  checkpoint) and whose core has published no checkpoint since: the window
  in which only the log's own creation covers its name, until a
  checkpoint's clients file flushes the directory again. Else, under
  `VSR_DURABLE`, one in eight takes every member that is up at once, if no
  more than `f` would then owe a recovery and no member's disk is full or
  failing under flag `16` (whose victims leave the fault only at its next
  `tick`, before they can be started again), and starts every member that can
  be recovered again together; else a drawn member that may be crashed goes. A
  member started again is crashed after a drawn span of 1 µs to 2 ms, as likely within
  each power of two and run in slices of 20 µs, or as soon as it is
  `RECOVERING` or fetches a checkpoint, or else as soon as it fetches one,
  within a view timeout, each one time in three; if the budget forbids it
  by then, it stays up. Each crash's trace line names the member's state,
  whether it was fetching, whether it was aimed and how many members were
  down.
- **`16`.** One fault at a time, on one member's disk, several (two to all
  but one) or every one, through `ioc_node_disk`: it fills (a capacity of
  what it holds plus 1 to 100 % of a segment, or no free byte), fails
  (`EIO` on a drawn set of `READ`, `WRITE`, `FALLOCATE` and `FSYNC`, one in
  five or always), or hangs (a drawn set of every kind, `PATH` included,
  `vsr_sim_disk_hang_ops`). A disk fails only under a store that is
  `READY`, since an open fails on an `EIO` but of a read
  ([store-open.md](io/store-open.md) "Shortages and errors"), and a member
  that crashes leaves the fault at the next `tick`, before it can be
  started again; a crash ends a hang too. Three faults in four end after 1
  to 20 view timeouts, at the first `tick` past it; the others at a heal,
  an action of the family. Its weights: a fault 3 when none is in force, a
  heal 3 when one waits for it, and 12 for a crash: a member whose `FSYNC`
  could fail is crashed once the fault has ended and its store, waiting for
  nothing, has a `durable` up to the `readable` it had at the end, when it
  is available and the budget allows. Its `stop` sets its fields of every
  member's disk back to the world's and ends every hang.
- **`128`.** By weight: the world's network faults are drawn anew (2), set
  back to the world's at open (1, while drawn ones hold), or a pair of
  members has its connections reset (2, `vsr_sim_reset`). Each draw sets
  `drop_ppm` 1 to 20,000, `corrupt_ppm` 1 to 10,000, `reset_ppm` 1 to 5,000
  and `split_ppm` 1 to 1,000,000, each none with one chance in two, and the
  delay from 1 to 100 µs to that plus 20 µs to 5 ms; `stall_reset_ns`,
  `connect_timeout_ns` and `partition_retransmit` stay the world's at open.
  Explicit resets and random drops still work with flag `2048` set. Only
  `network` changes (`vsr_sim_set_faults` with `ioc.faults`' disk and clock
  faults), so the disk and clock faults other families drew stay.
- **`256`.** By weight: begin a request on an idle lane (6), begin a read in a
  program that has none open (2), crash a program and start it again with its
  saved state (1), or without (1), while the budgets of abandoned requests and
  of incarnations allow it. A crash takes the arena, the replies queued and
  those still to come to what the process sent. With saved state, a new arena
  imports the image; each lane that comes back DETACHED is resumed with its
  saved body three times in four, else queried, and resumed when the query
  settles nothing or goes unanswered for a request timeout. Without it, the
  program opens new incarnations, and the old ones' requests are abandoned.
  Replies, deadlines, resumes and queries move in the `drive` hook.
- **`512`.** Weight 3 while a member that is down may have damage drawn,
  else 1 while one that is up may. On a member that is down, one of the
  kinds its files allow: a byte flipped (`vsr_sim_file_corrupt`) in one or
  both of its log's superblocks, in the header of the start segment the
  newer superblock names, in that segment's first record, or in a clients
  file; every image its application holds on media lost or damaged
  (`iow_image_fault`, `NOT_FOUND` or `CORRUPT`), the one its log names
  among them; or its log or a clients file removed (`iow_unlink`) at its
  next start, between the node's restart and the attach (`ioc.restarting`);
  not while flag `16` hangs its path records, which the removal would wait
  on for ever: the file stays and the member keeps the damage it was marked
  with. On a member that is up: its reads rot (`bitrot_ppm`, from 1000000
  down to 1000000 >> 6, through `ioc_node_disk`) for one to eight view
  timeouts of world time, after which it is crashed and started again, by
  the base's restart instead while flag `16` has its disk failing; the rot ends
  sooner if something else started it again. Damage is drawn only where the
  budget allows its owing a recovery, after `ioc_mark_damage`. A start over
  damage sets the log aside and recovers from the peers
  ([io/store-open.md](io/store-open.md)); a damaged record above the
  durable floor is a torn tail instead, and a superblock whose twin is whole
  no damage. Rot an open reads is damage like the rest; a read of a
  running replica that it spoils, a LOAD or a checkpoint's STORE of cold
  client records, fails the replica with `CORRUPT`, which I4 allows.
- **`1024`.** On a drawn member that is up and has no span, for a span of
  one to 16 view timeouts: in two cases of three, its node's link, listener
  and slot-clear records fail with one errno, of the shortage or the
  environment class of decisions/errno-classes one in two, in the kernel
  before they run or once they ran as Linux would have them
  (`iow_fail_kinds`: the teardown's records and an `ACCEPT`'s
  `ECONNABORTED` once they ran, and no RECV with `ENOBUFS`); else its engine
  submissions are refused with a shortage errno after a prefix of zero to
  four records is taken, rounded up to a chain's end (`iow_fail_submit`).
  The node's connections to its peers are reset as the span begins and,
  one step in two, while it lasts, so that its peers dial it and its
  listener accepts. A span ends at the first step's end past its time, or
  once its node was started again, which gives it a new hook. No
  programming errno is drawn: no engine may stop (I5).

### Oracles

After every action:

- **I1 Exactly once.** Every reply to one request carries the same op and
  result (W3), no request is executed at two ops of the history (each
  client's numbers rise along it), and each answer names the op that holds
  its request. It covers every incarnation, the base's and the programs', so a
  request executes at most once across retries, redirects and the restarts of a
  program that kept its state.
- **I2 One history.** Every replica applies in order (W1) and reaches the
  same digest at every op (W2), and each member that is up holds the
  history's digest at the op it applied.
- **I3 What was flushed survives.** A member started again with no damage
  drawn since its crash recovers its log whole: its store becomes `READY`
  under `VSR_START_RECOVER` with nothing set aside by that start (its
  store status's `damaged` is `NOT_DAMAGED`; `aside_files` counts the
  files earlier starts set aside too), and recovers at least the highest `durable` its
  store status reported at any crash since its last damage. `durable` is
  the last transaction on media in both modes (`include/vsr-io.h`). A
  member whose store was never `READY` may find no log: I3 doesn't check
  it.
- **I4 Only damage fails a replica.** A replica's status reports a failure
  only on a member with damage drawn, and only with status `CORRUPT`. A
  start never fails, and no store reports a fatal errno.
- **I5 Engines run.** No open node's engine has stopped:
  `vsr_io_get_stats` reports no `failure`.

As the programs of flag `256` run:

- **I8 Lanes never fail.** No outcome of the library is FAILED, and every
  status that answers a lane, a query or a read, its reply lost or not, is one
  `docs/vsr-api.md` allows such a client. With room for every incarnation, that
  rules out `INVALID` and `LIMIT` for requests, `STALE_REQUEST` but for an earlier
  number, and, without flag `32`, `NEW_EPOCH`. I11 checks the membership that a
  `NEW_EPOCH` carries, as every reply's. A DONE's op holds the lane's
  request in the history. A second DONE of a request, from a resume after a DONE
  that wasn't saved, carries the same op, code and result.
- **I9 Reads see the history.** Each READ_READY, that of a dropped read too, is
  at or past its barrier's `min_op`, and the key's value at the replica is the
  history's at that op: what kv's own `apply` leaves on a map that holds only
  the key, over the history's library requests up to that op, each with the body
  its program began.

Of every membership, under flag `32` and without:

- **I11 One membership per epoch** ([iocluster-members.md](iocluster-members.md)
  "Oracles", which also says what I6 and I7 demand of a group that has changed).

At the end:

- **I6 Convergence.** Within 60 s of world time after the faults stop and
  every member is started again, every member is `NORMAL` in one view and
  epoch, a request of every client is answered (its open one, or a new
  one), every member has applied every answered request with the
  history's digest (W8), and no replica, store or engine reports anything
  it waits for. The core's report-only RECOVERIES warning is not a wait.
  Under flag `256`, each lane's open request is answered too, and one more
  of each lane.
- **I7 One member down.** A drawn member crashes, and requests well over
  `batch_entries`, twice it plus two, are each answered within 60 s of
  world time. The member is started again and I6 holds once more.
- **I10 Linearizable keys**, once after the last I6. The history of every key
  is linearizable under kv's semantics (`lin_check`,
  [harnesses.md](harnesses.md)), from what the programs observed alone: each
  request from its begin to the arrival of its first answer, the abandoned ones
  left open, and each linearizable read answered, as a `get`. A request that a
  query settled without a result has an unknown one. A read never answered
  constrains nothing, and causal reads, which aren't linearizable, are I9's
  alone. On a failure it prints the key's operations.

### End phase

Each set family undoes its faults: partitions heal, the network's faults
return to the world's at open, every disk works with no capacity bound, no
hang and no rot, a member whose reads still rotted is crashed (it owes a
recovery until a later start), a removal drawn for a member's next start is
dropped, and the hook's rules and refusals are cleared. No program crashes,
nothing more of theirs is lost or doubled, and every DETACHED lane is resumed.
Flag `8`'s
`unsynced_keep_ppm` stays: I7's crash may lose what was never flushed too.
Every member that is down, or whose replica failed, is started again, but a
replica outside the group that nobody can recover
([iocluster-members.md](iocluster-members.md) "End phase"). I6,
then I7, then I6 are checked, then I10. A failed wait checks I1 to I5 first, so
that one of them names a cause; else it prints every client, every member's
status, every program and every node (`iow_dump_node`), and aborts.

### What it finds

Each family is shown to bite by a bug its fixed area once had, put back:

| Put back | Found by |
| --- | --- |
| A primary that applies nothing until every member was sent the commitment (decisions/boundary-final-commit) | Nothing: a SEND to a crashed member ends with RETRY within `connect_timeout_ns` or `stall_reset_ns`, and the COMMIT sent next lets the primary go on, so I7 sees delay only (open/test-iocluster-dead-member-send) |
| A log made without the directory's flush before `READY` (decisions/log-created-aside) | I3, flag `8` without flag `1`: a crash before the first checkpoint, whose clients file flushes the directory, loses the log's name; with flag `1` the warm start's checkpoint comes before any crash, and no log is made again |
| A failed flush whose bytes are not written again (decisions/failed-flush-writes-again) | I3, flag `16` |
| A shortage on an `ACCEPT` that stops the engine (decisions/errno-classes) | I5, flag `1024` |
| A route compared with an older log entry of its client, which answers `INVALID` to a matching retry ([core/requests.md](core/requests.md) "Client routes") | Nothing, with flags `4`, `8` and `256`; I8 would name it. It needs a request's load held across a view change, and the request's own entry dropped from the log cache for want of payload while the one before it stays: these runs pin at most 1 KiB a command in a budget of 64 KiB. `tests/regression/matching_retry_after_eviction` scripts it |
| A member that enters `NORMAL` while a later epoch waits for its fence ([core/epochs.md](core/epochs.md) invariant 3) | Nothing, with flag `32`: it needs a round that ends between two STOREs, and from epoch 0 the member recovers by itself. In none of 200 seeds did a member get there. `tests/regression/fence_before_normal` scripts it |

The first seed and profile that find each, or the seeds that find none,
are in `tests/README.md`.

Who is told the membership ("Clients") is shown without a world, by the example
given there (`ioc_clients_examples`), before the runs that `make check` does.

## Edges

- **I/O world** ([harnesses.md](harnesses.md)). The program uses
  `io_world`'s public header: its groups, crashes and restarts, its hook's
  rules and refusals, its application's history and reply table, and its
  checks. What it learns of a replica comes from STATUS ops and
  `vsr_io_replica_status`, and whether its store is `READY` from the
  store's state; of an engine, from `vsr_io_get_stats`. The client programs also read how many requests an
  engine's queue holds (`events_count`).
- **Client library** ([client.md](client.md)). Only the programs of flag `256`
  use it, through `include/vsr-client.h`, over `tests/lib/kv_application.c`
  as the group's application.
- **Simulation** ([sim.md](sim.md)). Faults come from the world's network,
  disk and crash model: per-node disks (`vsr_sim_set_node_disk`), hangs,
  partitions, resets, file damage (`vsr_sim_file_corrupt`).
- **The core's scheduler** shares only `tests/lib/random`; its stream is 54.

## Failure handling

- A failed check prints what failed and aborts. The header, printed first,
  names the seed and profile; a failed wait of the end phase dumps every
  node first.
- In campaign mode a `SIGABRT` handler resumes at the next seed after
  printing `FAIL` and the failing seed's header, whose last line is the
  replay command; the abandoned world leaks, and a campaign with a failure
  exits 1 without the leak checker.
- A seed that fails on a product bug gets an open record naming the
  mechanism, the effect and the replay command
  ([README.md](README.md) "Open problems").

## Known limits

- A `NEW_EPOCH` reaches lanes alone in the runs of `make check`. The core answers
  no query with one, and a read only if the epoch changes while it waits.
- Nor does a program of those runs lose every member it knows, so only
  `ioc_clients_examples` calls `vsr_client_learn` there.
- A causal read seldom finds a replica behind its `min_op`: backups apply within
  a heartbeat, and a read begins after a drawn span. A core that ignores
  `min_op` fails no seed from 1 to 15 of profile 268. `tests/integration/kv_world`
  scripts a read that has to wait.
- I10 is weak against a read barrier that confirms nothing: a core that serves
  linearizable reads as causal ones fails no seed from 1 to 8 of profile 260.
  `tests/unit/reads.c` and `tests/integration/reads.c` script the confirmation
  round.
- Under `VSR_REPLICATED` the whole group is never down at once: the mode
  promises nothing then ([model.md](model.md) "Replication and recovery").
- Only the simulation: real rings run the scripted I/O world tests alone.
- The history checks the first 8192 ops (W2), and the reply table holds
  4096 requests, which bounds a run's requests.
- Commands are at most 64 KiB (`IOW_COMMAND_MAX`) and blocks 4 KiB,
  `io_world`'s bounds; without flag `2`, 1024 bytes and 512 bytes,
  `io_world`'s default block.
