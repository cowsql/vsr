# I/O data path and memory

Covers: nothing; [overview.md](overview.md) covers the layer's header and links this doc.
Contract: `include/vsr-io.h`
Tests: `tests/unit/slots.c`, `tests/unit/pool.c`, `tests/unit/engine_tables.c`, `tests/integration/engine.c`

## Purpose

This doc gives how bytes travel through the I/O layer and who owns them:
the ownership model, one PREPARE followed from receive to release, the
receive and send paths, and the memory model with its capacities.

[overview.md](overview.md) holds the layer's architecture, its numbered
invariants, its edges, its failure handling and its tests. The steps the
PREPARE diagram names are those of the loop in [overview.md](overview.md)
"A loop-less library".

## How it works

### Ownership model

The rules of `vsr.h` hold unchanged: an accepted event lends its whole
graph under its lease until the RELEASE, and an emitted op pins its graph
until its completion. The engine adds three things.

- **Slabs.** The payload pool is a caller-supplied, page-aligned region of
  `slabs` slabs of `slab_bytes`. It is registered with the executor as one
  buffer region and handed to the kernel through a provided-buffer ring
  with incremental consumption. A slab's holders are counted references:
  message and LOAD leases, in-flight send vectors, stream DATA ops,
  stream chunk reads, cold-load and recovery reads, copies of hot LOAD
  results, the caller (`vsr_io_slab_acquire`), link send slabs, reassembly
  and snapshot staging (`src/io/pool.h`). The pool has at most 32768
  slabs, the limit of a provided-buffer ring. The store copies records
  into its own tail ring, so a STORE pins a received slab only until its
  record is packed. A LOAD answered from that ring is copied back out of
  it, so no lease points into the ring (decisions/hot-load-copies). A slab
  whose references reach zero, once the kernel has left it, is FREE and
  goes back to the ring at the next prepare, unless it is needed to keep
  the provision floor (invariant 8 of [overview.md](overview.md)).
- **Leases.** Invariant 6 of [overview.md](overview.md): the
  `VSR_IO_LEASE_ENGINE` bit decides whether a RELEASE op is executed by
  the engine or forwarded to the caller.
- **user_data.** The top byte is the owner tag, `VSR_IO_OWNER`. The engine
  uses `vsr_io_options.owner` and the caller any other tag, so one
  executor serves both in one loop. Below its tag the engine packs a kind,
  a slot index into a fixed per-engine table, and a generation that
  rejects stale completions (`src/io/slots.h`).

```
 user_data, 64 bits
 ┌───────┬───────┬──────────────┬──────────────┐
 │ owner │ kind  │ index        │ generation   │
 │ 8     │ 8     │ 24           │ 24           │
 └───────┴───────┴──────────────┴──────────────┘
 owner = the engine's tag or the caller's; the caller owns the layout below its tag
 engine kinds: listen, connect, recv, send (its NOTIF shares the slot),
   shutdown, write, flush, superblock, load, file, clients, stream, files
   (a peek kind is reserved and never issued)
 the PROVIDE record holds no slot: it completes only when it fails
```

### One PREPARE through the mechanics

A backup receives a PREPARE whose frame lies inside one slab S:

```
 peer TCP ──▶ RECV multishot CQE {buffer_id -> slab S, length}
                │
                ▼  frame carved and decoded in place, no copy
   link ──▶ MESSAGE event {headers decoded into a region,
                           bodies are spans into S,
                           engine lease L = a reference on S}     S.refs = 1
                │
                ▼  (step 2, inside vsr_io_poll)
   vsr core ──▶ STORE {APPEND: entry bodies are spans into S}
            ──▶ SEND  {PREPARE_OK}
            ──▶ APPLY {entries: spans into S}                     pins S
                │
   ┌────────────┼──────────────────────────────────────────────────┐
   │ STORE ──▶ store: record copied into the tail ring (block-     │
   │           aligned, registered) and indexed; COMPLETE(STORE)   │
   │           queued at once (readable)                           │
   │           (prepare, step 3) ──▶ WRITE FIXED_BUFFER of the     │
   │           packed range; its CQE only advances written/durable │
   │ SEND  ──▶ link: queued for the node, coalesced at prepare     │
   │           ──▶ SEND VECTORED {frame header in the send slab,   │
   │               body spans}, flags by the send rule             │
   │           COMPLETE(SEND, OK) once the kernel no longer reads  │
   │           the bytes: the result, or the NOTIF of a zero-copy  │
   │           send                                                │
   │ APPLY ──▶ returned by vsr_io_poll ──▶ caller reads spans in S │
   │           ──▶ vsr_io_submit(COMPLETE(APPLY, results))         │
   └────────────────────────────────────────────────────────────────┘
                │
   later: the core emits RELEASE(L) ──▶ S.refs--
          S is FREE once the kernel has left it and refs reach 0
```

The STORE completes when its record is packed, before the write
(decisions/store-completes-before-write); [store.md](store.md) says when a
STORE is held instead.

### Receive path

Every link runs one multishot RECV with buffer selection from the engine's
provided-buffer group. A frame that lies within one slab is carved and
decoded in place: it is zero copy all the way to the core, the application
and any forwarded send. A frame that straddles slabs is copied once into a
fresh reassembly slab (decisions/held-runs). Large slabs and incremental
consumption make that rare.

When the pool runs dry the kernel stops delivering, which is the intended
backpressure toward peers: TCP flow control does the rest. A RECV that
ends with `-ENOBUFS` is re-armed once the ring holds a buffer again.

A frame that its header check, its CRC or the link's state refuses closes
the link. A MESSAGE whose `from` is not authorized for the link's node,
that names no replica of this engine, or that is shorter than its envelope
is dropped and counted in `vsr_io_stats.frames_rejected`. A MESSAGE whose
replica has no free decode region stays in its slab and is retried at
every poll; a peer link that would hold more than `VSR_IO_LINK_HELD` (8)
runs of undelivered bytes is closed with `-ENOBUFS`.

A frame fits one slab (invariant 7 of [overview.md](overview.md)).
`slab_bytes` less framing is therefore the cluster's largest message and,
through the core's `message_bytes`, its largest command. The decoder reads
through a boundary-aware cursor (`src/io/cursor.h`), so a frame spanning
slabs would change no contract (open/codec-multi-slab-frames).
[link.md](link.md) holds the framing and the held runs.

### Send path

- Each node has a bounded queue of pending core SEND ops,
  `vsr_io_limits.link_queue` entries. Several links to a node may exist;
  the carrier link drains the queue (decisions/carrier-link-rule).
- At prepare the messages queued for a node are gathered into one vectored
  send of at most `send_coalesce_bytes` and `VSR_IO_SEND_VECTORS` vectors.
  Frame headers are written into a pool slab the link owns, its send slab;
  bodies are referenced where they live. A message that does not fit
  continues in the next send, since the connection is a byte stream.
- One kernel send is in flight per link, because two sends on one socket
  may complete out of order. Up to `VSR_IO_LINK_SENDS` (4) sends of a link
  may await their NOTIF.
- The flag rule is exact (decisions/send-flag-rule). A send whose vectors
  all lie in the pool (frame headers, received bytes, caller bytes in
  taken slabs) goes `SEND_ZERO_COPY | VECTORED` with `FIXED_BUFFER` on the
  pool's region. A send with any vector outside the pool (the tail ring,
  the core arena, caller memory) goes zero-copy without `FIXED_BUFFER`,
  which pins the pages per send, when its bytes reach `zero_copy_bytes`,
  and as a plain vectored SEND below. A socket that refuses zero copy
  (`-EOPNOTSUPP`, as on `AF_UNIX`) gets plain sends from then on.
- An application whose request bodies are hot, such as a database
  submitting its own pages, places them in slabs it takes with
  `vsr_io_slab_acquire`, so the primary's hottest send is a fixed-buffer
  one (decisions/send-memory-and-lent-slabs).
- A SEND waits in the queue while its node is being dialed or
  handshaken. A full queue completes the oldest message not yet on the
  wire with RETRY, or the new one when every queued message is on the wire
  (decisions/send-queue-rules). A node that is unlinked, unknown or
  unauthorized completes its SENDs RETRY; changing a node's address or
  revoking its authorization closes its links, and their queued sends
  complete RETRY.
- Messages a carrier has put on its stream complete RETRY when it is lost
  or demoted, once its kernel no longer reads their bytes, since the next
  link does not deliver them.
- A completion the engine decides at once, such as a refused SEND's
  RETRY or a malformed op's FAILED, reaches the core the replica's
  `retry_ns` later, through its deferred ring (`complete_now` in
  `src/io/loop.c`), so a refused destination costs one attempt per
  `retry_ns` (open/engine-refused-send-retry-delay). The core coalesces
  retries under its retry timer, so this is bounded and never silent.

### Memory model

The engine has two regions and each replica two more, sized by layout
functions and supplied by the caller:

```
 vsr_io_layout(options)                     vsr_io_replica_layout(io, options)
 ┌──────── metadata (4 KiB aligned) ──────┐ ┌──────────── metadata ───────────┐
 │ provided-ring memory, slab entries     │ │ core arena (vsr_layout)         │
 │ struct vsr_io                          │ │ seed members, store path        │
 │ listen address copies                  │ │ internal completion ring and    │
 │ slot table                             │ │   deferred completions [ops]    │
 │ deadline set                           │ │ COMPLETE/STOP ring [ops + 1]    │
 │ nodes, authorizations, links,          │ │ caller events [events]          │
 │   send queues [nodes * link_queue],    │ │ MESSAGE ring [regions]          │
 │   send vectors, held runs              │ │ step scratch: events, ops       │
 │ stream tables                          │ │ lease table [regions]           │
 │ forwarded-op ring [ops]                │ │ decode regions [regions]        │
 │ replica table [replicas]               │ │ store bookkeeping (indexes,     │
 │ engine file-slot free list             │ │   segments, extents, queues)    │
 │ vsr_io_run scratch                     │ │ snapshot registry, capture      │
 │ slot clears, PROVIDE buffers           │ │   table, regions                │
 └────────────────────────────────────────┘ └─────────────────────────────────┘
 ┌──────── payload (4 KiB aligned) ───────┐ ┌──── tail (max(block, 4 KiB)) ───┐
 │ slabs[slabs] of slab_bytes: registered │ │ ring [cache_bytes] + 2 super-   │
 │ as ONE region, buffer_region_base      │ │ blocks: registered as region    │
 │                                        │ │ buffer_region_base + 1 + index  │
 └────────────────────────────────────────┘ └─────────────────────────────────┘
```

`struct vsr_io_replica` itself lives in the engine's replica table; the
replica's metadata region holds what it points at. In the replica's
region, `ops` is the core's `operations` limit and `regions` is the core's
`input_leases` plus the engine's `events`.

Capacities derive from `vsr_io_limits`, `vsr_io_store_options` and the
replica's `vsr_limits`. `vsr_io_layout` and `vsr_io_init` check the
engine's; `vsr_io_replica_layout` and `vsr_io_attach` check the replica's.
A capacity that can never be met is `VSR_ELIMIT`.

| Capacity | Value | Where |
| --- | --- | --- |
| Batch | at least 5 records | `engine.c` |
| Decode regions per replica | `input_leases + events` | `replica.c`, decisions/message-and-load-leases |
| Decode region bytes | the largest of a message region, a load region and a snapshot checkpoint copy, rounded up to 16 | `replica.c` |
| Frame limit | `vsr_io_codec_frame_limit(core limits) <= slab_bytes` at attach; `stream_chunk_bytes` + 40 bytes of framing `<= slab_bytes` | `replica.c`, `engine.c` |
| Record limit | `vsr_io_codec_record_limit(limits)`, `<= slab_bytes - 2 * block_bytes` and `<= segment_bytes - header bytes` | `store.c`, decisions/max-record-bytes |
| Segment header bytes | `vsr_io_codec_segment_limit(limits)` rounded up to `block_bytes` | `store.c` |
| Tail region | `cache_bytes + 2 * block_bytes`; `cache_bytes >= write_behind_bytes + 2 * record limit + 2 * header bytes + block_bytes` | `store.c`, decisions/tail-ring |
| Single write | `write_behind_bytes + record limit + block_bytes <= 1 GiB`; `segment_bytes + 2 * block_bytes <= UINT32_MAX` | `store.c`, decisions/no-split-writes |
| Slots | `listeners + 7 * links + streams * (stream_window + 2) + replicas * 16 + 8`. Per link a receive, a shutdown, a connect and 4 sends awaiting NOTIF; per replica 8 writes (the most `inflight_writes` may be; attach refuses more), a flush, a superblock, a load, four file operations and a clients-file chunk | `slots.c`, `engine.c` |
| Deadlines | `links + nodes + 4 * replicas + streams + listeners + 1` | `engine.c` |
| Pool reserve | `links + streams * stream_window + 4 * replicas + 1` slabs | `engine.c`, decisions/pool-shares |
| Minimum slabs | `2 * links + streams * (stream_window + 1) + 4 * replicas + 5 + caller_slabs`: the reserve, the ring's `links + streams + 4`, the caller's share | `engine.c` |
| Minimum slabs at attach | the minimum slabs, plus `input_leases + events` of every attached replica, the new one included | `replica.c`, decisions/lease-slabs |
| File slots | at least `listeners + links + streams + 2 * replicas` | `engine.c` |
| Buffer regions | at least `replicas + 1` | `engine.c` |
| Index ranges | `file_slot_base + file_slots <= 2^31`; `buffer_region_base + buffer_regions <= 2^16` | `engine.c` |
| Hard bounds | `slabs <= 32768`; `replicas <= 2^23`; `listen_count <= 8`; slots `<= 2^24`; per replica `input_leases + events <= 2^24` and `inflight_writes <= 8` | `pool.c`, `engine.c`, `slots.c`, `replica.c` |
| Send queue | `link_queue` entries per node | `link.c` |
| Versions table | `max_entries` | `store.c` |
| Client table | the next power of two above `2 * max_clients` buckets | `store.c` |
| Snapshot registry | `transfers + 4` per replica | `snapshot.c` |
| Store op queues | `operations` each for held STOREs, SYNCs and LOADs; `3 * operations` completions | `store.c` |

## Known limits

- A frame must fit one slab, which caps a transaction's size
  (open/codec-multi-slab-frames).
- The pool's reserve does not cover slabs held past their purpose
  (open/engine-pool-reserve-held-slabs).
