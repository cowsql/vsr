# random-io: the plan

The goal: `tests/fuzzy/iocluster`, a seeded program over real engines in the
simulated world (goals.md "random-io"). The design that lasts is
`docs/design/iocluster.md`, written on the goal's branch before the code
(DESIGN.md allows it); each change makes the code agree with it and corrects
it where the code shows it wrong. Shared names are in `contracts.md`.

## Decisions

1. **The design doc first.** iocluster.md holds the arguments, flags,
   budget, actions, oracles I1 to I7 and the end phase. testing.md,
   harnesses.md and tests/README.md only link it and name the program, so
   nothing is said twice. testing.md is near its 40 KiB limit.
2. **One file per family** behind `tests/fuzzy/iocluster.h`, so that six
   changes build at once after the base, each adding its file and one table
   line.
3. **The budget is model.md's**: at most `f` members owe a recovery. That is
   the request's "at most f down or recovering" under VSR_REPLICATED and lets
   VSR_DURABLE lose the whole group, as production-readiness.md's notes ask.
4. **Flags** follow open/test-io-cluster-scheduler's numbering where it
   carries over; 32, 64 and 256 are kept for the later goals (membership,
   reads, clients). A flag draws only when set, so a seed recorded for one
   profile keeps replaying while other families change.
5. **Commands from 64 bytes to one slab** (production-readiness.md
   "random-io") need io_world's lease to stop holding the command: a change
   of its own to io_world, in parallel with the base.
6. **What was flushed** is read from `vsr_io_store_status.durable`, the last
   transaction on media in both modes, at each crash.
7. `open/store-status-durable-replicated` doesn't exist on main (7a4d42c) or
   on the goal's branch, and nothing cites it: nothing to close. I3 checks
   the store's `durable` under VSR_REPLICATED, which is what its name points
   at.
8. **The owner's limits on runs** (message 422) hold for every change: few
   short seeds in make check, under a minute in all on one core; each old bug
   put back once, at most 200 seeds, stop at the first that finds it, steer
   the draw if none does, else say so; at most 2 jobs under nice -n 19; no
   Campaigns table rerun and no new campaign; a failing seed met becomes an
   open record, with no search for more.
9. **A seed that fails on product code** becomes an open record (replay
   command, mechanism, effect) and its flag stays out of make check's profile
   unless make check's seeds pass. The coordinator cuts a fix change for each
   record, as the request says ("a change of its own").

## Changes

| Name | Builds | After |
| --- | --- | --- |
| io_world sizes | contracts.md section 2; a case over engines with commands up to a slab | none |
| base | iocluster.c and .h, base family, flag 1, I1 to I7, end phase, make check, docs, bite: the dead-backup wait | none |
| network | flags 4 and 128 | base |
| harsh | flag 8, bite: the unsynced directory | base |
| disks | flag 16, bite: the missing rewrite | base |
| damage | flag 512 | base |
| kernel | flag 1024, bite: the fatal ACCEPT | base |
| extremes | flag 2: block sizes, slabs, commands to one slab, smallest sizes | base, io_world sizes |

## Bugs to put back (each once, in the change named, then restored)

- **Dead-backup wait** (base): `boundary_waits` in src/protocol.c waits only
  at a RECONFIGURE's boundary and lets a member with a SEND outstanding past
  `boundary_at` go. Put back: it waits for every member at every commit, with
  no exemption. Expected by I7; not found (base, 2026-12-18): seeds 1 to 200,
  then steered once to eight times I7's requests, none failed on it. In the
  simulation a SEND to a crashed member ends with RETRY within the connect or
  stall timeout and the next COMMIT lets the primary go on, so I7 sees only
  delay. `tests/regression/dead_backup_apply`, whose SENDs never end, still
  catches it. Owner's bound (one put-back, 200 seeds, steer once) reached.
- **Base's command bound:** the base draws `command_bytes` up to its own
  `IOC_COMMAND_BASE_MAX` (1024) in `configure()`, since `IOW_COMMAND_MAX` is
  65536; flag 2 draws larger commands in its own draws.
- **Open record from the base, closed:** `core-store-batch-exceeds-record`
  (the primary's appending STORE in `store_poll` ignored `message_bytes`;
  about a third of seeds failed I4). Fixed on g (2026-12-18, pull #249,
  224e67e): `store_poll` stops at `message_bytes` of payload as
  `prepare_count` and `move_poll` do, a lone APPEND stops waiting for the
  batch delay once its pending entries pass `message_bytes`;
  `tests/regression/primary_store_bytes` pins it; the record is deleted.
  Seeds 4 and 6 under profiles 0 and 1 pass; 10, 11, 13 not rerun.
- **Flag 2 and make check (685):** make check runs only flag-2 profiles
  (seeds 3, 11, 12 under profiles 2 and 2 with g's families), chosen while
  the batch record was open. Now that it is fixed, families merging after
  may widen make check's seeds or profiles, within its minute. Its slab
  doubles, with no draw, where it would carry no 64-byte command
  (iocluster.md "A run"). After damage (683) merged, make check runs seeds
  3, 11, 12 under profiles 2 and 663 (warm, extremes, partitions, disks,
  network, damage), 26.6 s on one core (ASan).
- **What the damage change corrected (683, on g):** I3 said a clean start
  has `aside_files` 0, but io/store-open.md counts files earlier starts set
  aside, so a member that recovered from damage and restarted cleanly
  failed it; I3 now requires the store status's `damaged` NOT_DAMAGED, in
  iocluster.md and the code. A removal drawn while flag 16 hangs path
  records is dropped; a rotted member under a failing disk is restarted by
  the base later (iocluster.md "Actions" 512). No product bug found; one
  CORRUPT failure seen, after drawn damage.
- **Unsynced directory** (harsh): src/io/store.c, the creation's
  `FILE_RENAME` completion moves to `CREATION_DIR_SYNC`. Put back: it calls
  `creation_done` at once, skipping the directory's FSYNC. Found by I3 when a
  crash lands after READY and a SYNC, before the next directory flush (the
  first checkpoint's clients file), with unsynced names lost (flag 8).
  Found (harsh, 2026-12-18): seed 1, profile 8 (cold start, harsh), 200
  steps, I3 ("member 1 recovered transaction 0 of at least 1, damage 0
  found" since 683's I3 change), after one steer: under profile 9 no seed of 200 failed on it,
  since the warm start's checkpoint flushes the directory before any action.
  Make check's profile can't reach it for the same reason.
- **What the harsh change added, recorded on g** (iocluster.md "Actions" 8):
  a restart-then-crash action (weight 1) that crashes a restarted member
  after a drawn span, once it is RECOVERING or fetching, needed to reach
  members mid-recovery; no whole-group outage while a disk is full or
  failing under flag 16. "Failure budget" corrected: under VSR_DURABLE a
  down member counts only if it owes a recovery, as `ioc_may_lose` does.
- **Seed 59, profile 24 (harsh and disks), fails I6** (met by harsh): a
  member stays VIEW_CHANGE in its primary's NORMAL view after faults end.
  Fixed on g (pull #251, ccd2710), a harness bug, not a core one: io_world
  sets `idle_timeout_ns` 0, so the duplicate links two members dial at once
  never close; after a whole-group restart of five, each node held two links
  to each peer, all 8 of `links`, and the lagging member's checkpoint FETCH
  found no free link (ELIMIT, RETRY) and looped. iocluster now draws `links`
  as 2 × (members − 1) + `streams` plus a spare of 0 to 4 (iocluster.md
  "A run"). open/catchup-abandoned-by-view-change-call is a different
  mechanism and stays open. Other io_world users keep `links` 8 with the
  timeout off; not checked (outside the goal).
- **Last check (after the links fix):** the links draw changes the runs the
  three found bites were recorded on, so each is put back once more and only
  its recorded seed run, no search (decided 2026-12-18, past the owner's
  "once" by one seed each); a record that no longer holds is rewritten to
  say so. The same change times make check's run and adds the sizing rule
  for `links` with the idle timeout off to include/vsr-io.h. Done (pull
  #252, 1811ee6): all three still fail on their recorded seed and invariant
  (profile 8 I3, profile 17 I3, profile 1025 I5 ENOBUFS); tests/README.md's
  profile 17 line now says "its log found damaged". make check's iocluster
  run (seeds 3, 11, 12 under profiles 2 and 1695) takes 12.8 s on one core
  under ASan, nothing cut. Left outside the goal: tests/integration
  snapshots.c and engine.c run 4 nodes on io_world's default 8 links with
  the timeout off, below the rule (2 × 3 + 4 = 10); not run.
- **Missing rewrite** (disks): src/io/store.c `rewind_try` sets `issued`
  back to `flushed_floor` after a failed flush. Put back: it doesn't, so the
  bytes the failed flush lost are never written again. The simulation loses
  them at a crash whatever `unsynced_keep_ppm` says (vsr-sim.h, disk faults),
  so a crash after FSYNC errors (FDATASYNC sync mode, or VSR_REPLICATED's
  flushes) shows it by I3. Found (disks, 2026-12-18): seed 1, profile 17
  (warm and disks), 200 steps, I3 ("member 3 recovered transaction 0 of at
  least 273"), with no steering.
- **What the disks change departed from, and recorded on g:** EIO is drawn only
  on a READY store and never on PATH ops, since a store's open fails on an EIO
  other than a read's (io/store-open.md "Shortages and errors"); a member
  that crashes leaves its disk fault at the next `tick`, before any restart.
  A family that crashes and restarts a member within one action (harsh) must
  keep that true. The client oracle accepts STALE_REQUEST for a number below
  the client's current one (vsr-api.md). iocluster.md "Actions" 16 and
  "Clients" say both.
- **Fatal ACCEPT** (kernel): src/io/link.c `listener_complete`. Put back: an
  ACCEPT that fails with any errno but ECANCELED and ECONNABORTED sets
  `io->stats.failure`. Found (kernel, 2026-12-18): seed 1, profile 1025
  (warm and kernel shortages), 200 steps, I5 ("node 4's engine stopped:
  -105", ENOBUFS), with no steering. Not run again under make check's merged
  profile 1695; tests/README.md records profile 1025, which stays true.
- **What the kernel merge fixed, recorded on g** (iocluster.md "Actions"
  Base and 16): the base's restart no longer draws a down member whose disk
  fails under flag 16. The damage family crashes in its tick, after the disks
  family's tick, so a member could be opened on a failing disk (seed 3,
  profile 1687, I4). With this, "a member that crashes leaves the fault at
  the next tick, before it can be started again" holds again.
