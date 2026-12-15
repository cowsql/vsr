# Every lease region of an attached replica has a slab in the pool

Governs: `src/io/replica.c`, `src/io/pool.c`, `src/io/pool.h`, `src/io/engine.c`, `src/io/engine.h`, `include/vsr-io.h`, `tests/unit/engine.c`, `tests/unit/pool.c`

A replica has `input_leases + events` lease regions, and each holds at most
one slab (decisions/message-and-load-leases). The pool covers them all:

```text
slabs - reserve - caller_slabs >= links + streams + 4
    + (input_leases + events) summed over the attached replicas
```

- `vsr_io_attach` checks the rule with the new replica in the sum, last of
  its checks and before it registers anything, and returns `ELIMIT`. A
  STOPPED replica counts until it is detached.
- `vsr_io_layout` and `vsr_io_init` check the rule with no replica
  attached. `vsr_io_replica_layout` does not look at the pool.

The sum is the pool's **leases' share**. Provision keeps FREE the part of
it that no lease holds, as it does for the reserve and the caller's share
(decisions/pool-shares):

- A slab counts as held by a lease from the moment it is out of the ring
  with a lease taken on it until it is FREE.
- While a replica entry is free, the leases' share is everything the
  reserve, the caller's share and `links + streams + 4` leave. A replica
  attached later then finds its slabs FREE instead of in the ring. Once
  every entry is attached, the share is the sum, and what is left over goes
  to the ring.

Why:

- A MESSAGE lease keeps its whole slab, however small the message. The core
  keeps the leases of its cached log entries. It releases them only when a
  later entry overwrites them, on a truncation, when its own leases run
  short or when it refused an input. With fewer slabs than leases, the
  cache can hold every slab while none of these happens. The ring is then
  empty, each receive has ended with `-ENOBUFS`, and nothing can arrive to
  overwrite an entry.
- A LOAD lease takes a FREE slab. If provision gave the ring every slab
  above the reserve, LOAD results would use up the reserve. A replica that
  has no peer to fill the ring's slabs would never get one back.

The cost is memory: 256 leases and 16 events on 64 KiB slabs add 17 MiB.
An engine with a free replica entry also runs its ring at the least share.

Rejected:

- A byte budget: a few small messages hold as many slabs as large ones.
- Asking the core to release cached entries when the pool runs dry: the
  core would gain an input for one host's memory, and entries still in use
  could not be released anyway.
- Copying small messages out of their slab: a copy for each message on the
  receive path.
- Checking the rule at attach and leaving provision as it was: the ring
  takes the slabs that LOAD results need.
- Giving the ring the slabs left over while an entry is free: the kernel
  returns a provided slab only once it has filled it, so a replica attached
  later would find its share gone.
