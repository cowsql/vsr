# Fix what the audit found outside each goal's area

Status: done. It landed as task 390 (pull request #138) at `dfbe80e`.

- 29 items fixed, 8 already right, 5 changed to follow the code.
- New records: `open/sim-inet6-socket` and `open/build-gcc-werror`.
- Merged `open/engine-completion-times-lag` into
  `open/link-completion-recorded-times`.
- Its two leftovers, and the unused code, went into task 394 (pull
  request #139, `c9a50a6`). That change:
  - removed `vsr_lease_id`, `VSR_IO_CLIENT_TOMBSTONE_HI`,
    `clients_tombstones` and `VSR_IO_STORE_CLOSING`;
  - added `open/engine-file-slots-undercounted` (`Kind: bug`): a store
    that finds no slot when opening its log fences the replica;
  - reworded the history comments in `tests/unit/store.c`.
- The last history comments, in `tests/unit/engine.c`, `link.c`,
  `snapshot.c` and `stream.c`, landed as task 397 (offer 6, `land`) at
  `95eb06d`. It also fixed a false comment in `link.c`: no stream frame
  is sent after the good HELLO. Nothing is left.

## What it is for

The audit milestone (task 268, eight goals, all landed) corrected each
area's own documents. Each goal also reported false sentences in files
another goal owned, and left them alone, as `drift-audit.md` asked. This
change fixes those.

The goals ran in parallel, so some items may already be fixed on `main`
by the owning goal. Before editing, check each item against the code and
the current file on `main`:

- if the file is already right, skip the item and say so in the report;
- if the code disagrees with the correction below, follow the code and say
  so.

The task number after each item is where the finding came from. Read that
task's result for more detail.

## What changes and what doesn't

Changes:

- Markdown;
- comments in headers, sources, tests, `Makefile.am` and `configure.ac`;
- new and merged open records.

Doesn't change: what any code does, any test, the build, `tools/docs`, or
`docs/design/README.md`.

## Items

### `include/vsr.h`

1. The `struct vsr_store` comment (around lines 456-459) says the core
   validates the retained suffix and truncates any divergent tail before
   RESTORE. The code issues RESTORE (with HARD_STATE) first, then compares;
   later TRUNCATE+APPEND or TRUNCATE+HARD_STATE transactions remove a
   divergent tail. Task 341 may have fixed this. (302)
2. The `join_role` comment says "RECOVER: warm-up role when no store
   survives". It applies only to a replica absent from the seed; a seed
   member takes its seed role (`src/protocol.c`, around line 165). (302)
3. `VSR_REPLY_LIMIT`: say that the core never emits it (an oversized
   request gets `VSR_ELIMIT` unconsumed) and that `vsr-client.h` treats it
   as final. (302)
4. `vsr_reply.membership`, "Latest known group, else NULL": the core always
   sets it; only a decoder can leave it NULL. Say both. (285, 302)

### `include/vsr-io.h`

5. Bulk streams: "The engine sends buffers zero-copy". Correction: caller
   buffers are sent in place with no engine copy, zero-copy only by the
   send flag rule (pool memory, or a send of at least `zero_copy_bytes`,
   and not after the link refused zero-copy). (312, 313)
6. `nodelay`: TCP_NODELAY applies to every link but one dialed to an
   `AF_UNIX` address. Task 291 already removed "default 1". (310)
7. `last_received_ns`, "Last frame accepted from the node": a MESSAGE body
   the replica rejects, and a stream frame the stream module refuses, also
   move it. State what the code does and cite
   `open/link-rejected-message-received-time`. (311, 354, 360)
8. Store section: "One write per loop iteration covers everything packed
   since the last one." Correction: at most one record write per replica
   per prepare, from where the last one ended to the end of its extent; a
   segment header is a write of its own; up to `inflight_writes` are in
   flight. (325, 352)
9. "NEW and JOIN create the store; RECOVER opens it and reports NOT_FOUND
   when the directory has no log." Correction: every start mode recovers
   an existing log and creates a missing one; RECOVER reports `NOT_FOUND`
   at once, then creates it. (325, 352)
10. The STORE hold list ("Those are the only times storage latency reaches
    the core"). Add: while it needs a segment slot that isn't free yet,
    while the log is being created, and behind an earlier held STORE. The
    clients-file wait applies on a FULL replica, to a RESTORE or a PUBLISH
    of a snapshot that is neither the latest capture nor the current base.
    (325, 352)
11. `flush_interval_ns`: it is also the idle superblock delay, and 0 means
    100 ms. (325)
12. Around line 880: "a record that is short, fails its CRC, or breaks the
    sequence ends the log". Correction: inside a block it ends only that
    block, and the chain resumes at the next boundary; a verdict at a
    block boundary ends the segment's walk, and the chain goes on to the
    successor. (327, 352)
13. `vsr_io_store_status.durable`, "Last flushed transaction": not so in
    replicated mode. Say what it is there and cite
    `open/store-status-durable-replicated`. (352)
14. `file_slots` (around line 401): per replica, the log, plus the snapshot
    module's directory, its kept clients files (base, latest capture,
    pending base) and one transient clients file. (329)
15. Around line 641: a SNAPSHOT_DROP whose file a served stream still reads
    completes at the caller's completion, and unlinks after the stream
    ends. (329)
16. Around line 640: any failed library half of a FETCH completes without
    the caller: `RETRY` for a lost stream, `FAILED` for bytes that fail
    verification, else the source's END status. (329)

### Other public documents

17. `docs/vsr-api.md`, "Requests, replies, and reads": view and epoch
    changes don't "restart" unfinished rounds. The reads of an unfinished
    round are rejected (`NEW_EPOCH`, `NOT_PRIMARY` or `BUSY`), and later
    reads start a fresh round without reusing old acknowledgments. (287)
18. `docs/vsr-api.md`, "Indexed storage": check that the RESTORE paragraph
    and the `RESTORE_CHECKPOINT` row ("retaining validated log entries")
    match item 1. Task 302 rewrote the paragraph; the row may remain.
    (341)
19. `docs/vsr-api.md`, "Log and checkpoint transfer": "the oldest
    unreferenced offer may be evicted earlier" should read "the
    unreferenced offer that expires first (the least recently made or
    renewed)" (`offer_current`). (278)
20. `docs/protocol.md`, "Read barriers": "Reads admitted after its first
    probe cannot join it" should read "Reads admitted after the round
    starts cannot join it". (287)
21. `AGENTS.md`: "`make check` runs every test layer and the examples"
    should name what it runs: the unit, integration, regression and seeded
    fuzzy layers and the examples, not the benchmarks or the libFuzzer
    harnesses. Match `docs/development.md` as it is now. (303)

### I/O sources

22. `src/io/link.h`, around lines 135-137: `wanted` is cleared when a peer
    link is established and when no authorization names the node; an idle
    close doesn't clear it. (311)
23. `src/io/link.h`, around lines 377-378, `open_stream`: `EINVAL` also for
    the engine's own node and while the engine is closing. (311)
24. `src/io/wire.h`, lines 11-13, and `docs/design/io/codec.md`, around
    line 41: every structure is a multiple of 8 bytes, but the segment
    header's trailing CRC and each clients-file record's CRC leave the
    next object 4 bytes off an 8-byte boundary. (326)
25. `src/io/wire.h`, `vsr_io_wire_client_record.length`: "Result bytes
    that follow, before their padding to 8." (326)
26. `src/io/wire.h`, the record comment: a record is stale when its run is
    below the current run (the run of the record before it, raised by a
    successor header's run). (326)
27. `src/io/store.h`: (327)
    - around lines 41-42: a scan that ends below F is CORRUPT, not "at or
      below" (`r->sequence < durable_floor`);
    - around lines 62-65: the freeing floor also takes the kept versions'
      `appended` term;
    - around lines 31-34: the hold reasons also include the slot, the base
      file and creation;
    - around lines 589-593: any queued load (hot or cold), if task 325
      didn't already fix it.
28. `src/io/snapshot.h`, the header comment: SYNC is an fdatasync of
    `clients-<id>`, then an fsync of the directory (`STEP_FSYNC_DIR`).
    (330)
29. `docs/design/decisions/snapshot-fetch.md`, Deadlines: "a capture whose
    base file is closed" should read "a capture cold read with no slot (no
    base slot for a file-only record, no log slot for a log record)".
    (329)
30. `docs/design/io/engine.md`, around line 264: "Blocked at an internal
    completion or a priority event" should include TIME. (293)
31. `src/io/loop.c`, the header comment and `drop_invalid`: the loop drops
    an event at any negative status from the core, not only `EINVAL`.
    (293)
32. `src/io/deadline.h`, `vsr_io_deadlines_rebase`: the next poll or
    prepare, whichever comes first, rebases the timers by how far its
    clock is past `io->now`. (293)
33. `docs/design/decisions/admission-in-flight-flag.md`: "a refused REQUEST
    never takes a place" holds only for one the event ring refuses. One the
    core refuses at its step keeps its place: cite
    `open/engine-refused-request-holds-admission`. (293)

### Records

34. `open/engine-completion-times-lag` and `open/link-completion-recorded-
    times` record one problem: times recorded during completions are the
    previous poll's. Merge them into one record and rewrite the citations
    (`io/engine.md` and `io/link.md`). (292, 293)
35. `open/test-size-configuration-campaigns`: "Only the first runs" is
    false. The large-limit configuration runs, but the scheduler's commands
    are always 32 bytes, so no large command runs. (321)
36. `open/test-ring-conformance-skips`: the rows skip depending on the
    runner, not always. `odirect_address` skips when the file's direct-I/O
    memory alignment is 0 or above 512 (statx), not by filesystem name.
    (321)
37. Add an open record of `Kind: gap` for the simulation's SOCKET: it
    accepts `AF_INET` and `AF_UNIX` and refuses `AF_INET6` with
    `-EAFNOSUPPORT` (`src/sim/net.c`, around line 869), though
    `decisions/raw-socket-addresses` accepts `AF_INET6` on the real host.
    (311)
38. Add an open record of `Kind: gap` for GCC: with `CC=gcc CFLAGS='-O2 -g
    -DNDEBUG' --enable-werror`, GCC 16.2 fails on
    `-Wanalyzer-null-dereference` (`src/io/stream.c:751`,
    `src/io/link.c:856`), `-Wstrict-aliasing` (`src/io/snapshot.c:1302`)
    and `-Warray-bounds` (a memset in `src/io/store.c`, `index_apply`,
    `vsr_io_store_base_record`). CI builds with Clang. (303)

### Test and build comments

39. `tests/regression/dead_backup_apply.c`, the header: the primary
    announces, and so applies, nothing while any other member's
    `commit_sent` (from a PREPARE or a COMMIT) is below `stable_commit`.
    (277)
40. `tests/fuzzy/frame.c`, the header: record, superblock, segment and HELLO
    inputs are read in one piece, and
    `vsr_io_codec_get_library_request` isn't fuzzed. (309)
41. `tests/unit/store.c`, the header: "phase 1 ... for the recovery tests of
    later phases" is history. Describe what the file covers. (325)
42. `Makefile.am`: "compiled by the header check until their sources land"
    is a stale plan; they are the I/O layer's private headers. (303)

## Checks

- `tools/docs check` passes.
- Only Markdown and comments change, plus the open records in items 34,
  37 and 38.
- The report lists, for each item, fixed, already right, or changed
  otherwise (and why).

## Not in this change

- Code that has no caller (`vsr_lease_id` in `src/internal.h` and
  `src/core.c`; `VSR_IO_CLIENT_TOMBSTONE_HI`, `clients_tombstones` and
  `VSR_IO_STORE_CLOSING` in the store), reported by tasks 285 and 273.
  Removing it is a code change.
- `make check-valgrind` and a full GCC `-O2` `make check` weren't run
  by the audit.

## Open questions

None.
