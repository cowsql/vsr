# Shapes goal 441's changes share

Binding while goal 441 runs; the lasting form goes into the headers and the
design tree with each change. Section numbers refer to
[stuck-disk.md](stuck-disk.md).

## C1. `vsr_status.waiting` (include/vsr.h)

```c
enum vsr_waiting {
    VSR_WAITING_STORE = 1u << 0,  /* A STORE not safe for view_timeout_ns. */
    VSR_WAITING_LOAD = 1u << 1,   /* A LOAD outstanding for view_timeout_ns. */
    VSR_WAITING_ROOM = 1u << 2,   /* No room for view_timeout_ns, and its
                                     checkpoint fails meanwhile. */
    VSR_WAITING_QUORUM = 1u << 3  /* Primary: its commitment hasn't advanced
                                     for view_timeout_ns. */
};
```

`struct vsr_status` gains `uint32_t waiting;`, a set of these flags, 0 when
the replica waits for nothing, also in every state where it does no protocol
work (before the first TIME, FAILED, STOPPING, STOPPED, RETIRED; in STARTING a
boot LOAD or STORE outstanding `view_timeout_ns` past the first TIME reports
LOAD or STORE, as built). Its place in
the struct is the implementer's, keeping natural alignment with no hole the
compiler adds (a `uint32_t` pad named `reserved` if one is needed);
`tests/integration/header.c` pins the new size. Meaning: stuck-disk.md 2.1.
A change of `waiting` sets `VSR_UPDATE_STATE_CHANGED`.

## C2. Internal (src/protocol.h)

```c
/* stuck-disk.md 2.1: STORE, LOAD or ROOM is set in v->status.waiting. */
bool vsr_protocol_aside(const struct vsr *v);
```

Modules read `v->status.waiting` and this function; neither recomputes the
flags. The flags are current at every poll and after every admitted event,
TIME included, so a module that reads them at its own poll sees the onset that
the last TIME reached.

## C3. The called view (src/transition.c)

A view round's election timer (`election_at` of `struct vsr_transition`) is
`VSR_NO_DEADLINE` until the round first holds START_VIEW_CHANGE from `q`
members, itself among them; it is then armed `view_timeout_ns` ahead, once per
round. stuck-disk.md 2.6.

## C4. Hanging one kind of record (include/vsr-sim.h)

```c
/* Hangs the records of the node's disk whose op is in ops, a set of
 * enum vsr_sim_disk_op; 0 ends the hang. Otherwise as vsr_sim_disk_hang. */
void vsr_sim_disk_hang_ops(struct vsr_sim *sim, uint32_t node, uint32_t ops);
```

`vsr_sim_disk_hang(sim, node, hung)` stays, and means
`vsr_sim_disk_hang_ops(sim, node, hung ? every op : 0)`, every op being
`READ | WRITE | FALLOCATE | FSYNC | PATH` and whatever else
`enum vsr_sim_disk_op` names. A record whose op is not in the set completes as
on a disk that doesn't hang.

## How changes check (the owner's rules)

For every change of this goal and every task under it:

- Test a change with the tests that cover it plus the scheduler runs that
  `make check` has. At most 100 extra seeds in all, once, at the end, and only
  if the core's protocol changed.
- At most 2 jobs at a time, under `nice -n 19`, builds too: `make -j2`, never
  `-j"$(nproc)"`.
- Don't rerun the "Campaigns" table of `docs/design/testing.md`.
- Don't look for unrelated bugs; only record one that a test meets, as an open
  record (docs/design/README.md "Open problems").
