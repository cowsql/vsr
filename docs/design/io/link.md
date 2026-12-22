# Links

Covers: `src/io/link.c`, `src/io/link.h`, `src/io/tcp.h`
Contract: `include/vsr-io.h`
Tests: `tests/unit/link.c`, `tests/integration/engine.c`, `tests/integration/kernel_refusals.c`, `tests/integration/uring_shared.c`, `tests/integration/uring_faults.c`, `tests/regression/partition_heal.c`

## Purpose

The link module covers everything between a node table entry and a decoded
frame: the node and authorization tables, dialing and accepting, the
handshake, the per-node send queues, send coalescing, and the carving of
received bytes into frames. It is a sans-IO planner. It consumes executor
completions and the core's SEND ops, emits executor records from prepare
and MESSAGE events into replica queues, and never calls the executor.

A NODE is a transport identity: one process that may host replicas of
several groups, with an optional address and a dial backoff. An
AUTHORIZATION says that node N may act as replica R of cluster C. One table
serves both directions: it names the node to dial for a SEND, and every
received MESSAGE envelope must pass it. Learners and discovery peers are
authorizations the application adds before they connect, which is the
administrative authorization the protocol contract asks of the adapter. A
LINK is one connection of either purpose, PEER or STREAM, in either
direction. Links are keyed by node and shared by every replica of the
engine.

The core requires that a MESSAGE claiming to come from replica R of cluster
C really did, and that the sender is authorized for its role; otherwise
anything that can reach the port can vote. The model is crash-only and
non-Byzantine, so the handshake keeps outsiders out. How strongly is the
application's choice (decisions/application-owns-authentication):
`VSR_IO_HANDSHAKE_TRUSTED` asserts a node identity,
`VSR_IO_HANDSHAKE_EXTERNAL` hands the socket to the application's own
authentication, and `vsr_io_adopt` takes a connection the application set
up.

The public calls and their errors are in `include/vsr-io.h`: the node table
and authorization (`vsr_io_node_set`, `vsr_io_node_clear`,
`vsr_io_authorize`), `vsr_io_adopt`, `vsr_io_node_status`, the
`VSR_IO_OP_HANDSHAKE` and `VSR_IO_OP_LINK_WANTED` ops, and the send flag
rule. The byte layouts of the frame header, HELLO and MESSAGE are in
[codec.md](codec.md).

## Invariants

1. **Known identities.** An established link belongs to a node in the
   table. An inbound link learns its node only from a HELLO or an
   `EXTERNAL` completion naming a known node other than the engine's own
   (decisions/own-identity-refused). The engine never dials, announces,
   adopts or opens a stream to its own node.
2. **Authorized delivery.** A MESSAGE reaches a replica only when the
   envelope's cluster has a replica on this engine and
   `vsr_io_links_lookup(cluster, from)` is the link's node
   (decisions/message-refusals).
3. **One carrier.** A node's carrier is the established peer link dialed by
   the lower node identity, oldest first, or with none so dialed the oldest
   established peer link (decisions/carrier-link-rule). Only the carrier
   encodes the node's queued messages. A stream link is never a carrier and
   never counts as a pending peer dial.
4. **One send in flight.** A link has at most one send in flight and at
   most `VSR_IO_LINK_SENDS` (4) sends in flight or awaiting their NOTIF.
   The build is empty while a send is in flight, so `vecs` is that send's.
5. **Offsets never rewind.** `notified_offset <= sent_offset <=
   stream_offset`, and `header_head <= header_sent <= header_tail <=
   header_head + slab_bytes` (decisions/send-build-ring).
6. **The started messages are a prefix.** The queued messages whose `end`
   is assigned are a prefix of the node's queue: the retiring ones first,
   then the carrier's (decisions/send-queue-rules).
7. **Exactly once, never while read.** Every queued SEND completes exactly
   once. OK comes only once the carrier's `notified_offset` reaches the
   message's `end`. RETRY for a retiring message comes only once its link's
   `notified_offset` reaches it or that link has no live send. The one
   exception is `vsr_io_node_clear` and shutdown
   (open/link-dropped-retiring-pin).
8. **The descriptor has one user.** While a takeover is in flight, or while
   the caller holds the descriptor for a `HANDSHAKE` op, the link issues no
   record on it. After the takeover every record is `FIXED_FILE` on the
   engine slot (decisions/link-descriptor-takeover).
9. **Receive references balance.** A link holds one pool reference per run:
   the partial run (the reassembly slab's own reference once the run lives
   there) and each held run, plus its send slab. A peer link holds at most
   `VSR_IO_LINK_HELD` (8) runs, a stream link at most `held_per_link`
   (decisions/held-runs). Closing releases every receive reference at once.
10. **Whole frames only.** A frame is handed on only when its header and
    body are both present, its header passes the codec's checks, the whole
    frame, header included, is within `frame_limit` (`slab_bytes`) and its
    body CRC32C matches.
11. **A closing entry waits for its records.** A CLOSING link becomes FREE
    only once its teardown records went out and every slot it owns has
    completed: the receive, the shutdown slot, the connect slot and every
    send, NOTIFs included.
12. **Counters match the tables.** `dials_due` counts the nodes with `due`
    set, `handshakes_due` the `EXTERNAL` links whose op is still to emit,
    `retries_due` the links with `retry` set, and `pending` and
    `established`, globally and per node, the links in those states.
13. **Peer dials are paced.** A node is dialed, or announced with
    `LINK_WANTED`, only while the engine is not closing and the node is not
    its own, is wanted, has no carrier, no pending peer link and no wait in
    progress, and its backoff, if any, has passed.

## How it works

### Tables and memory

`vsr_io_links_size` plans one region from the limits, each table at its
type's alignment: the node table (`limits.nodes`), the authorization table
(`limits.authorizations`), the link table (`limits.links`), the send queues
(`link_queue` entries per node, one ring each), `VSR_IO_SEND_VECTORS` (128)
vectors per link, and `held_per_link` runs per link, `max(VSR_IO_LINK_HELD,
slabs)`. The listener table (`VSR_IO_LISTENERS_MAX`, 8) and the orphan
table (`VSR_IO_LINK_ORPHANS`, 16) are fixed arrays in `struct
vsr_io_links`. A link takes its send slab from the pool on first use and
keeps it until the entry frees.

### Nodes and authorizations

- `vsr_io_node_set` adds a node, or changes its address. A changed address
  closes the node's links with `-ECONNABORTED` and restarts its dial
  schedule. A NULL address makes the node caller-dialed.
- `vsr_io_authorize` names a node already in the table
  (decisions/authorization-and-dial). Re-pointing an authorization, or
  revoking it with `VSR_IO_NO_NODE`, closes the previous node's links once
  no authorization names it any more, and clears its want.
- `vsr_io_node_clear` closes the node's links, completes its whole queue,
  removes its authorizations and frees the entry.
- `vsr_io_node_status` reports the node's state, its established link
  count, since when it has had one, the time of the last accepted frame,
  the next dial time while it is unlinked, and the last error
  (decisions/link-status-query). A node is LINKED with any established
  link of either purpose, and PENDING while a link is pending or a
  `LINK_WANTED` wait runs.

Addresses are raw socket addresses, `AF_INET`, `AF_INET6` or `AF_UNIX`
(decisions/raw-socket-addresses).

### Link states

```
dial:     FREE -> CONNECTING (SOCKET, then CONNECT on the raw fd)
          -> HELLO (TRUSTED) | EXTERNAL
accept:   ACCEPT -> FREE -> HELLO (TRUSTED) | EXTERNAL
adopt:    flags 0: FREE -> HELLO (takeover only) -> ESTABLISHED
          HANDSHAKE: FREE -> HELLO (TRUSTED) | EXTERNAL
HELLO     -> takeover, then the HELLOs -> ESTABLISHED
EXTERNAL  -> preamble -> HANDSHAKE op -> caller OK -> takeover
          -> ESTABLISHED
any       -> error, timeout, revoke, close -> CLOSING
CLOSING   -> teardown out, every slot completed -> FREE
```

CONNECTING, EXTERNAL and HELLO are the pending states. A dial, peer or
stream, arms the dial timeout (`dial_timeout_ns`, which 0 sets to
`handshake_timeout_ns`) and records its deadline in `dial_deadline_ns`.
Starting a handshake, TRUSTED or EXTERNAL, arms the handshake timeout
(`handshake_timeout_ns`) from then, though never past a dialed link's
dial deadline. Either closes a link still pending with `-ETIMEDOUT`. So a
dialed link is pending at most `dial_timeout_ns`, and an accepted or
adopted one `handshake_timeout_ns` from its handshake's start. An adopt
with flags 0 waits only for its takeover. `stage` tracks progress within a
state: the dial's two records, the `EXTERNAL` preamble send or receive,
the `HANDSHAKE` op, and the tags of the takeover and socket-option records
on the connect slot.

### Descriptors and listeners

A link's socket is a raw descriptor (`raw_fd`) until the link takes it over
into an engine file slot (`fd`), with a `FILES_UPDATE` LINKed to a `CLOSE`
of the raw descriptor on the connect slot. The takeover, its triggers, its
failure and the listener chain are decisions/link-descriptor-takeover.

Each listen address is a listener (decisions/one-accept-at-a-time): a
chain of `SOCKET` (`DIRECT` into its own engine slot), `SETSOCKOPT` on
IPv4 and IPv6, `BIND`, `LISTEN` and its first single-shot `ACCEPT`. The
option is `SO_REUSEADDR` at `SOL_SOCKET`, set to 1 so the listener can
rebind while old connections are in `TIME_WAIT`, but not while another
listener owns the address (decisions/listener-address-reuse). Setup goes
out at the first prepare
(decisions/executor-contract-conformance). A listener has one `ACCEPT` in
flight, armed only at a prepare that finds a link entry free and no
descriptor in `orphans`; a setup that finds none ends its chain at
`LISTEN`, and the kernel's backlog holds the connections meanwhile. If
only four records fit the Internet setup, `LISTEN` is likewise the counted
tail and the first `ACCEPT` follows on its own slot. This keeps the minimum
prepare capacity at five even with one place reserved for `PROVIDE`. Its
states:

```
SETUP     -> chain out -> STARTING
STARTING  -> success -> REARM; failure -> WAITING (slot cleared)
REARM     -> entry free, no orphan -> ACCEPT out -> ACCEPTING
ACCEPTING -> success, -ECONNABORTED, -ECANCELED -> REARM;
             failure -> WAITING (same socket)
WAITING   -> LISTEN deadline -> SETUP (no socket) | REARM
any       -> programming errno, shutdown -> CANCEL -> CLOSING -> FREE
             (shutdown in SETUP, or in WAITING with no socket: FREE)
```

A failed setup (no free engine file slot counts as `-ENFILE`) clears its
slot and is made again whole after the engine's backoff; a failed later
`ACCEPT` goes out again on the same socket after it. An environment errno
is the listener's `waiting` until a setup or `ACCEPT` succeeds, and a
success starts the backoff over. Only a programming errno is fatal for the
engine (`stats.failure`) and ends that listener. An accepted descriptor
becomes an inbound PEER link with no node yet. When no link entry is free
(a dial took the last one since the `ACCEPT` was armed) or the engine is
closing, it is parked in `orphans`, one per listener at most, and closed by
the next prepare.

With `options.nodelay`, each taken-over socket gets one `TCP_NODELAY`
record whose result is ignored, except a socket dialed to an `AF_UNIX`
address (decisions/tcp-nodelay). Independently of that flag, the engine
attempts one `TCP_RTO_MAX_MS` of 1000 on each taken-over IPv4 or IPv6
socket, including stream and adopted links. The dial or listener gives the
family; for an adopted socket the engine asks with `GETSOCKOPT(SOL_SOCKET,
SO_DOMAIN)` and requires a full `int` result. The fixed-file option records
share the connect slot one at a time, independently of send and receive.
The engine does not set the ceiling on a Unix socket or after a failed
family query, and it ignores a refused setter
(decisions/peer-retransmission-bound).

### Dialing and LINK_WANTED

A node is wanted when an authorization or a SEND names it while it has no
carrier. Establishing a peer link clears the want, and so does losing the
node's last authorization (decisions/authorization-and-dial). The want is
therefore clear while a carrier exists, and a lost carrier is redialed by
the next SEND or authorization, at once, since establishment reset the
schedule.

A wanted node other than the engine's own, with no carrier, no pending
peer link and no wait in progress, is due at once when it has no backoff
or its `next_dial_ns` has passed, and otherwise gets a DIAL deadline at
`next_dial_ns`. The poll takes the due nodes (`dials_due`) and checks the
same conditions again:

- A node with an address is dialed: a CONNECTING peer link whose `SOCKET`
  and then `CONNECT` go out from prepare. With no free link entry the dial
  counts as failed with `-ENFILE` and backs the node off. No link closes,
  but the node's queue is reviewed as after a failed dial's link: the node
  is unlinked, so its unstarted messages complete RETRY.
- A caller-dialed node gets a `LINK_WANTED` op carrying the attempt number
  (decisions/caller-owned-listeners). The op counts as an attempt at once,
  and its wait is a DIAL deadline at the backoff. If the forwarded ring is
  full, the node stays due.

`attempts` counts consecutive dials that failed at any step before
ESTABLISHED, and `LINK_WANTED` ops. The next attempt waits
`connect_backoff_ns << min(attempts - 1, 4)` from the failure or the
`LINK_WANTED` op. An
established peer link resets `attempts`, `next_dial_ns` and `last_error`.
The node's `last_error` is the last failure of a link identified as its,
so an inbound link that failed before naming its node is nobody's.

Once a fault ends, a wanted node with an address is linked again within
`dial_timeout_ns + (connect_backoff_ns << 4)` plus one fault-free dial's
round trips: a dial in flight when the fault ends fails within the dial
timeout, the next waits at most the capped backoff, and that one meets no
fault (`test_dial_recovery`; over real engines, `kernel_refusals`).

If the carrier survives instead, a sender with unacknowledged data and
`TCP_RTO_MAX_MS` successfully set to 1000 has at most about one second
of retransmission backoff left when packet delivery resumes, provided the
current interval was armed under the cap. Each direction has its own timer;
add scheduling, delivery, and the work of processing the request and its
replies. This bounds TCP silence, not an election, an idle application's
next send, or a commit without a healthy quorum. The cap also shortens
Linux's established-data retry budget (decisions/peer-retransmission-bound).
A sender that exhausts it loses the carrier instead: the relink bound above
applies once the node is wanted, not a second TCP resume guarantee.

### TRUSTED handshake

1. Once its takeover is done, the dialer's first build is the 8-byte
   preamble, `VSR_IO_WIRE_MAGIC`, followed by its HELLO frame.
2. The acceptor matches the preamble byte by byte, across deliveries if
   need be, then reads the HELLO. The HELLO must carry the engine's own
   mode and a node; for an inbound link that node must be in the table and
   not the engine's own. The link takes the HELLO's node and purpose, is
   established, and sends its own HELLO without a preamble.
3. The dialer is established on the acceptor's HELLO, whose node and
   purpose must be the dialed ones.

A refused HELLO, a second HELLO, a HELLO on an established link, and a
MESSAGE or stream frame before the handshake is done close the link with
`-EPROTO`; a HELLO body the codec rejects closes it with `-EBADMSG`, as
does a frame header of another wire version. Messages queued during the
handshake flow once the link is established and elected. The HELLO's nonce
comes from the engine's generator (decisions/engine-entropy); nothing
checks it (open/link-keyed-handshake).

### EXTERNAL handshake and adopt

The preamble travels on the raw descriptor before the caller sees it:

- The dialer sends the preamble through its send slab, a short send going
  on with the rest. Once the send results cover all 8 bytes, the
  `HANDSHAKE` op names the raw descriptor, `OUTBOUND`, the expected node
  and the address the link dialed (none for an adopted descriptor).
- The acceptor reads exactly the 8 bytes with a plain `RECV` on the raw
  descriptor, re-issued after a short read, and checks them (`-EPROTO` on
  a mismatch, `-EPIPE` at end of stream). The op names the descriptor with
  `INBOUND`, no node and no address.

If the forwarded ring is full, the op waits (`handshakes_due`) for the
next poll. The engine touches the socket no further until the caller's
completion, which it hands to `vsr_io_links_handshake_done`:

- status OK with the expected node (outbound), or with a known node other
  than the engine's own (inbound), starts the takeover, and the link is
  established when it completes;
- any other status, or another node, closes the link with `-EACCES`;
- OK without a node closes it with `VSR_EINVAL`
  (open/link-handshake-no-node-error).

A link closed while the caller holds its descriptor stays CLOSING until
the completion returns it; the teardown is then a plain `CLOSE` of the raw
descriptor.

`vsr_io_adopt` takes a raw descriptor. With flags 0 the caller has
authenticated the peer, the node must be known and not the engine's own,
and the link is established when its takeover completes. With `HANDSHAKE`
the configured mode runs on it, as an inbound link (no node) or, with
`OUTBOUND`, as a dial to the given node. Adopt is `EINVAL` for a negative
descriptor, an unknown flag, `OUTBOUND` without `HANDSHAKE`, a node where
none belongs, an unknown or own node, or a closing engine, and `ELIMIT`
without a free link entry.

### Carrier election and idle links

Whenever a peer link of node N becomes established or leaves ESTABLISHED,
`node_elect` recomputes `nodes[N].carrier` by invariant 3: the preferred
direction is `OUTBOUND` when the engine's node is lower than N, else
`INBOUND`. Both ends compute the same link
(decisions/carrier-link-rule), and the queue is then reviewed (below).

The idle timer is lazy. It is armed at establishment for
`last_active_ns + idle_timeout_ns`, and when it pops on a link that was
active meanwhile it is re-armed from the last activity, so a delivery
costs no heap operation. Activity is a received byte or a completed send.
An idle link closes in order (error 0). The carrier is not closed while
its node has queued sends, and a link bound to a stream is never
idle-closed (decisions/stream-links). `idle_timeout_ns` 0 disables the
timer.

### Send queue

`vsr_io_links_send` resolves the member through the replica's cluster to a
node, wants a link to it, digests the message with the replica's limits
(`vsr_io_codec_message_digest`) and queues it in the node's ring. It
returns RETRY, which the engine completes through the replica's deferred
ring `retry_ns` later, for an unattached replica, a closing engine, an
unknown, unauthorized or own destination, a message the codec cannot
digest, or a queue full of messages already on the wire. A full queue with
a message not yet on the wire evicts the oldest such, RETRY through the
same deferred ring, and takes the newcomer
(decisions/send-queue-rules).

The node's queue is reviewed after a peer link of the node is established
or closes, a failed dial's link included:

- A carrier change or loss retires the started prefix. Each retiring
  message names the old link and completes RETRY once its bytes are
  released, or at once when that link has no live send. A demoted link
  still ESTABLISHED with a message half encoded, a build pending or a send
  in flight (its vectors are still in use) closes with `-ECANCELED`.
- A node with no carrier and no pending peer link retries its unstarted
  messages at once: after its dial's link fails or its carrier is lost. A
  caller-dialed node's unstarted messages also retry when a `LINK_WANTED`
  wait ends unanswered.
- Then every message nobody reads any more completes: the carrier's with OK
  once its `end <= notified_offset`, a retiring one with RETRY as above.
  Completions may leave the queue out of order, and the carrier's encoder
  follows the message it is on.

`vsr_io_node_clear` completes the node's whole queue with RETRY, and
shutdown every queue with CANCELLED, retiring messages included
(open/link-dropped-retiring-pin). `messages_sent` counts the OK
completions and `messages_retried` the RETRY ones, the returned RETRY
included.

### Send path

The bytes a link sends form one stream counted by `stream_offset`. The
BUILD is the send under construction: `vec_count` vectors covering the
`build_bytes` below `stream_offset`. Control bytes (preamble, HELLO),
encoded messages and stream frames all append to it. Header bytes live in
the send slab, a ring addressed by unwrapped counters: `header_tail` is
the write position, `header_sent` the start of the build's header bytes,
and `header_head` the floor, the oldest live send's `header_begin`. The
writer area is the contiguous room at the tail, which skips to the slab's
start when less than a frame header plus one inline copy is left before
the end and the front holds more (decisions/send-build-ring).

At each prepare, for a link with nothing in flight and a free entry:

1. The node's carrier extends the build with queued messages in order,
   through `vsr_io_encoder_emit` into the free vectors and the writer
   area. It stops at `send_coalesce_bytes`, `VSR_IO_SEND_VECTORS` or the
   ring's room, and a message continues in the next build. A message's
   `end` is assigned when its encoding starts. A vector contiguous in
   memory with the previous one merges into it.
2. A non-empty build goes out as one vectored `SEND`. `build_bytes`
   counts the full vector lengths, headers included. Below
   `zero_copy_bytes`, or once the socket has refused zero-copy, the send
   goes plain and the slot expects one result. Otherwise it goes zero-copy
   and the slot expects a result and a NOTIF; only an all-pool zero-copy
   send uses `FIXED_BUFFER` (decisions/send-flag-rule). The entry records
   its stream range (`begin`, `end`) and ring range (`header_begin`,
   `header_end`).
3. At the result:
   - `-EOPNOTSUPP` with `MORE` on a zero-copy send sets `plain_sends`
     and counts as a short send of nothing;
   - any other failure closes the link with the error; an entry whose
     NOTIF follows waits for it, and one refused before the kernel took it
     completes once (decisions/zero-copy-completion-count);
   - a short result trims the entry to the bytes sent and advances
     `sent_offset` to its end; the unsent tail of the vectors is the next
     build, its header bytes reserved from the entry's own `header_begin`.
     Its flags are chosen anew when it goes out;
   - a full result advances `sent_offset` and empties the build.
4. A plain send's result or an accepted zero-copy send's NOTIF frees the
   entry. The floor and `notified_offset` become the minimum over the live
   entries, falling back to `header_sent` and `sent_offset`, so NOTIFs may
   arrive in any order. A copy completing behind an older live send does
   not release bytes past that send's start.
   At that release, and at a zero-copy send's result, the node's queue
   completes what nobody reads any more, or an established stream link
   tells its stream (`vsr_io_streams_sent`).

### Receive path

An installed link in HELLO or ESTABLISHED runs one multishot `RECV` with
`BUFFER_SELECT` on the pool's group. Prepare re-arms a terminated receive
after a positive result without `MORE` (a full completion queue,
decisions/executor-review-rules), after `-ENOBUFS` once the pool has
provided slabs again, and after a pause's cancel once the pause lifts. End
of stream closes the link with `-EPIPE`, and any other failure with its
error.

Each delivery is `(slab, offset, bytes)` through `vsr_io_pool_recv_begin`,
and becomes the link's PARTIAL run when it has none. A delivery contiguous
in the same slab with the link's last run, the last held run or the
partial run while none is held, extends that run and drops its own
reference; any other joins the HELD runs in arrival order. A link that
would need one more run than it may hold closes with `-ENOBUFS`
(decisions/held-runs).

Carving works on the partial run:

1. While the preamble is expected (a TRUSTED acceptor), match it byte by
   byte; a mismatch closes the link with `-EPROTO`.
2. With fewer bytes than a frame header (24), or than the frame the header
   announces, wait for more. A header `vsr_io_codec_get_frame` rejects
   (magic, version, kind, alignment, a body that would take the frame past
   `frame_limit`, header CRC, a nonzero reserved field) closes the link
   with `-EBADMSG`.
3. With the whole frame present, check the body CRC32C (`-EBADMSG` on a
   mismatch) and dispatch it: HELLO to the handshake, MESSAGE to delivery
   on an established peer link, the stream kinds to `vsr_io_streams_frame`
   on an established stream link. A frame in any other state or on the
   other purpose closes the link with `-EPROTO`.
4. When the partial run is consumed, the first held run becomes the
   partial. When the partial's frame is incomplete and a run is held, the
   frame is reassembled: the partial bytes move into a reassembly slab
   acquired for the frame, and the frame's missing bytes, header first and
   never past its end, are copied behind them from the held run, so the
   bytes after it stay in place. A frame fits one slab, so the copy always
   fits (decisions/frame-fits-one-slab); the slab is released once the
   frame is consumed.

Carving stops with `retry` set when a frame cannot be consumed yet: a
replica without a free decode region, a stream that cannot take its frame,
or no free slab for a reassembly. Every poll carves such links again
(open/link-peer-blocked-message). A stream link whose frame was refused
also pauses its receive (decisions/paused-stream-receive). A run's slab
reference is released once every byte of it is consumed or discarded;
each MESSAGE lease takes its own reference.

### Delivery

A MESSAGE on an established peer link has its envelope's cluster and
`from` read without decoding the body. The cluster's replica is resolved
(`vsr_io_engine_replica`) and the sender's node must be the link's
(invariant 2). Then `vsr_io_engine_deliver` decodes it into a region and
queues the event. A body shorter than its envelope, an unknown cluster, an
unauthorized sender, or a body the decoder rejects is dropped and counted
in `frames_rejected`, and the link stays up (decisions/message-refusals).
An accepted HELLO, MESSAGE or stream frame updates the node's
`last_received_ns`. So do a MESSAGE whose body the decoder rejects and a
stream frame the stream module refuses, since `vsr_io_engine_deliver` and
`vsr_io_streams_frame` report them consumed
(open/link-rejected-message-received-time).

### Stream links

`vsr_io_links_open_stream` dials a STREAM link for a stream at once,
whatever the node's backoff; the stream module owns it from then on
(decisions/stream-links). The module hears `vsr_io_streams_link_up` at
establishment and `vsr_io_streams_link_lost` at closure, gets every stream
frame, and appends frames with `vsr_io_links_send_frame`, which pads the
body to 8 bytes from the send slab and extends the caller's CRC. An inbound
stream link learns its purpose from the HELLO and is bound when the stream
module sets `link->stream` at the request frame. A stream link's failure
schedules nothing for its node.

### Deadlines and poll

Each link has a LINK deadline handle, used for the dial and handshake
timeouts and then the idle timer; each node has a DIAL handle, numbered
after the links' (decisions/deadline-tie-break). The engine dispatches a
popped deadline to `vsr_io_links_deadline` before `vsr_io_links_poll`. The
poll acts on due dials, `HANDSHAKE` ops still to emit, and links with
`retry` set. Every time-based decision uses `io->now`, the last poll's
time, since completions carry no clock
(open/link-completion-recorded-times).

### Closing and shutdown

`link_close` moves a link to CLOSING at once and updates what depends on
its state: the node's `last_error` (for a nonzero error), the counts, the
election, the node's backoff (for a pending outbound peer link), the queue
review, and a stream link's loss. It releases every receive reference and
drops the build unless a send is in flight. A link with no descriptor and
no record that could still produce one frees at once. Otherwise prepare
emits the teardown on the shutdown slot, once the caller has returned an
`EXTERNAL` descriptor, a paused receive's `CANCEL` has completed, and a
`SOCKET`, takeover or socket-option record on the connect slot has
completed:

- an installed link: `SHUTDOWN`, a `CANCEL` of the receive if armed, and a
  `CLOSE` of the slot;
- a raw descriptor: a `CANCEL` of an in-flight `CONNECT` or preamble
  `RECV`, then a `CLOSE` (decisions/closing-link-cancels).

The entry frees by invariant 11. `vsr_io_links_shutdown` cancels the
listeners (one whose retry waits has its `LISTEN` deadline disarmed), closes
every link with `-ECANCELED`, completes every queue with CANCELLED and
clears the dial schedule. The engine's close waits for the listeners,
links and orphaned accepted descriptors as well as their slots
(decisions/detach-and-close).

## Edges

- **Engine ([engine.md](engine.md)).** The engine sizes and initializes
  the tables, wraps the public calls, and runs the module's entry points
  from its loop: completions by slot kind (`vsr_io_links_complete`), the
  `HANDSHAKE` completion, deadlines, poll and prepare. `src/io/loop.c`
  routes each core SEND to `vsr_io_links_send` and completes a returned
  RETRY through the deferred ring. The module calls back into the engine to
  resolve and deliver MESSAGEs, complete SEND ops
  (`vsr_io_engine_complete_core`, `vsr_io_engine_complete_later`), forward
  `HANDSHAKE` and `LINK_WANTED` ops (`vsr_io_forward`), allocate, free and
  clear engine file slots, and draw nonces. It uses the pool (send slabs,
  reassembly slabs, receive references, `vsr_io_pool_contains` for the
  flag rule), the slot table and the deadline set, all described there.
  Attach refuses a replica whose largest frame exceeds a slab
  (decisions/frame-fits-one-slab).
- **Codec ([codec.md](codec.md)).** Frame headers and their checks, HELLO
  bodies, the MESSAGE digest and the incremental encoder, and CRC32C.
- **Streams ([stream.md](stream.md)).** The stream module opens and closes
  its links, sends frames through `vsr_io_links_send_frame`, and receives
  `vsr_io_streams_frame`, `vsr_io_streams_sent`, `vsr_io_streams_link_up`
  and `vsr_io_streams_link_lost`. Its own inactivity timer bounds its links
  (decisions/stream-inactivity-timeout).
- **Snapshots ([snapshot.md](snapshot.md)).** A fetch resolves its source
  node with `vsr_io_links_lookup`.
- **Executor ([uring.md](uring.md)).** The records the module emits:
  `SOCKET`, `BIND`, `LISTEN`, single-shot `ACCEPT`, `CONNECT`, `RECV`
  (multishot with `BUFFER_SELECT`, or plain for the preamble), vectored
  `SEND` (plain or zero-copy, fixed or nonfixed for zero-copy),
  `FILES_UPDATE`, `SETSOCKOPT`, `SHUTDOWN`, `CANCEL` and `CLOSE`. The
  simulation ([sim.md](../sim.md)) refuses a zero-copy send on `AF_UNIX`
  as the kernel does.

## Failure handling

- **Dial failures** (`SOCKET`, `CONNECT`, a refused handshake, the dial
  or handshake timeout, a failed takeover) close the link and back the
  node off. The node's unstarted messages retry at once when no other peer
  link is pending. A dial with no free link entry backs the node off and
  retries them the same way.
- **Protocol errors** close the link and count in `frames_rejected`: a
  preamble mismatch or a refused HELLO (`-EPROTO`), a bad frame header,
  body CRC or HELLO body (`-EBADMSG`), a frame of the wrong kind for the
  link's state or purpose (`-EPROTO`).
- **Refused MESSAGEs** are dropped and counted; the link stays up.
- **Resource shortages wait.** No free decode region, a full stream
  window, no reassembly slab: the bytes stay held and the poll retries. No
  send slab: the build waits for the pool. No slot or no room in the
  record array: prepare stops and resumes next time. Two shortages fail
  instead: too many held runs closes the link with `-ENOBUFS`, and no free
  engine file slot for a takeover closes it with `-ENFILE`.
- **Send failures** close the link except for the socket's zero-copy
  refusal. On close the queued messages complete RETRY through the
  review, never before their bytes are released.
- **Link loss** by reset, end of stream or a failed receive closes the
  link with the error; a stream link's loss goes to its stream.
- **Listener failures** wait out the engine's backoff and are made again:
  a whole setup, or the `ACCEPT` on the same socket; an environment errno
  shows in `stats.waiting` meanwhile. Only a programming errno is fatal
  for the engine (decisions/one-accept-at-a-time).

## Tests

`tests/unit/link.c` drives two engines with fake executors over modelled
sockets, and checks records, completions and pool references:

- `test_tables`, `test_backoff` and `test_link_wanted`: the tables,
  dialing with backoff to 16x, and `LINK_WANTED` on the same schedule
  (invariant 13).
- `test_handshake`, `test_refusals`, `test_external`,
  `test_adopt_and_close` and `test_review_own_node`: both handshake modes,
  refusals of bad preambles, headers, modes and nodes, the own node
  refused in every path, adopt, revoke and address change (invariants 1,
  8).
- `test_listener_records` checks the IPv4, IPv6 and Unix setup records,
  their chain flags and order, and a separate `ACCEPT` when only four
  Internet setup records fit. `test_listener_reuse_refused` checks the
  file slot clear and whole-chain retry after option refusal, and a fatal
  programming errno.
- `test_dial_accept_sockopts` and `test_adopt_sockopts`: both Internet
  families, no RTO option on Unix or an unknown domain, nonblocking data
  progress, refused options and teardown waiting for an option's completion
  (invariants 8, 11).
- `test_election`: a simultaneous dial elects the same carrier on both
  ends, and the idle timeout closes the other link (invariant 3).
- `test_listener_setup`, `test_listener_accept` and
  `test_listener_one_accept`: a failed setup and a failed `ACCEPT` by errno
  class, their backoff and `waiting`, shutdown while one waits, no
  `ACCEPT` with the link table full, the one orphan a racing dial leaves,
  and a flood against a full table that leaks nothing.
- `test_listener_and_pressure` and `test_capacity`: accept re-arm,
  `-ENOBUFS`, and prepare under record and slot pressure.
- `test_receive_splits`, `test_receive_fill`, `test_receive_pressure` and
  `test_receive_random`: frames split at every byte boundary across
  slabs, full and slab-sized frames, refused delivery retried at poll,
  reassembly without a slab, refusals, and seeded walks in which every
  authorized message arrives once, in order and byte-identical, with
  references balanced (invariants 2, 9, 10).
- `test_send_flags` and `test_send_short_flags`: flag selection at the
  threshold and on a short remainder, and release at a plain result or
  a zero-copy NOTIF without passing an older live send.
- `test_send_coalesce`, `test_send_short`, `test_send_pressure`,
  `test_send_loss`, `test_send_switch`, `test_send_reject`,
  `test_send_fallback` and `test_send_random`: coalescing bounds and ring
  wrap, short sends at every boundary, NOTIFs out of order, a full queue,
  link loss, a carrier change with a frame half sent, translation
  rejection, sticky socket refusal, and a seeded two-engine walk
  (invariants 4 to 7).
- `test_stream`: stream links, their TCP cap, refusals, `EBUSY`, `ELIMIT`
  and the idle exemption.
- `test_review_failed_send_closing`, `test_review_link_wanted_retiring`,
  `test_review_teardown_cancel` and `test_review_handshakes_due`: the
  closing paths (invariants 7, 11, 12).
- `test_dial_options`, `test_dial_timeout`, `test_dial_handshake_deadline`,
  `test_dial_timeout_not_accepted`, `test_dial_no_entry` and
  `test_dial_recovery`: the dial timeout's option and default, a `CONNECT`
  that never completes, the handshake's deadline capped by the dial's,
  accepted and adopted links on the handshake timeout alone, a dial with
  no free link entry, and the bound on relinking after a fault.

`tests/integration/engine.c` runs the module inside real engines: its
`test_queue_full` checks the paced eviction, and `test_listener_faults` a
node whose listener fails for a while in a running group.
`tests/integration/kernel_refusals.c` fails the module's records with each
shortage and environment errno, and measures how soon every node is linked
again once the dial side, the listeners or the network stop failing.
`tests/regression/partition_heal.c` cuts the sole TCP carrier of a warmed
quorum for 3.410 s and submits a fresh command during the cut. In the
survival case both ends keep that carrier. The heal-to-reply deadline is
1 s plus 5 ms for delivery, store work and fixture scheduling; the reply
must match the applied request and digest history. Without the setter the
same schedule misses this deadline. This measures a commit with the view
held steady, not a general commit bound.

The reset case sets the simulator's stall expiry to 14.4 s, the modeled
Linux threshold in decisions/peer-retransmission-bound, not a measured
Linux timeout. After the carrier dies, it observes renewed demand, then a
dial timing out in the cut. It heals during the first backoff and checks
the replacement handshake separately from the commit. The relink bound
in this fixture is 364 ms (40 ms dial timeout, 16 × 20 ms capped backoff,
and 4 ms for CONNECT and the two HELLOs). `kernel_refusals` also checks the
relink bound with the backoff already at its cap and a dial in flight.

`tests/integration/uring_faults.c` checks real loopback TCP listeners.
`test_tcp_listener_restart` establishes a link dialed only by the peer,
closes from the listening side and checks that the peer sees EOF. Once
both old engines and rings are closed, a plain bind still gets
`EADDRINUSE`. On the same address the replacement listener binds on its
first attempt, and both endpoints relink within the dial bound plus a
loopback and driver allowance, with no listener setup retry.
`test_tcp_listener_exclusion` leaves the first listener live and checks
that a second engine on the same address reports positive `EADDRINUSE`
in `waiting` without a fatal failure.
`tests/integration/uring_shared.c` adopts a real Internet link and verifies
its cap on the engine's fixed file.
`tests/integration/streams.c` (`test_burst`) checks a stream link's held runs and pause, and
`tests/integration/executor_conformance.c` the `AF_UNIX` zero-copy refusal
on both executors.

## Known limits

- The `KEYED` handshake is not built, so a `TRUSTED` link's integrity is
  CRC32C alone (open/link-keyed-handshake).
- An `EXTERNAL` completion with OK and no node records `VSR_EINVAL` as
  the node's last error (open/link-handshake-no-node-error).
- An accepted link does not know its peer's address
  (open/link-accepted-peer-address).
- An `EXTERNAL` inbound link cannot carry a stream
  (open/link-external-stream-purpose).
- An adopted link without `HANDSHAKE` always counts as dialed by this
  engine (open/link-adopt-direction).
- A peer link blocked on a region retries at every poll
  (open/link-peer-blocked-message), and a paused stream link can still
  overflow its runs (open/link-paused-stream-runs).
- A node's queue is scanned linearly (open/link-queue-scan-cost).
- A MESSAGE body the decoder rejects, or a stream frame the stream module
  refuses, still updates the node's `last_received_ns`
  (open/link-rejected-message-received-time).
- `vsr_io_node_clear` and shutdown complete messages a zero-copy send may
  still read (open/link-dropped-retiring-pin).
- Times recorded during completions lag the clock
  (open/link-completion-recorded-times).
- A frame must fit one slab (open/codec-multi-slab-frames).
- A source's linger can end before a slow requester reads its END
  (open/stream-source-linger).
