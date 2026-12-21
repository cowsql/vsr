# Replication

Covers: `src/protocol.c`, `src/protocol.h`, `src/jepsen-trace.h`
Contract: `include/vsr.h`; docs/design/model.md "Replication and recovery", "Storage and application state", "Client and read semantics", "Memory, scheduling, and failure"; docs/protocol.md "Authority and quorums", "Preparation and view change", "Restart and persistence"; docs/vsr-api.md "Driving the core", "Requests, replies, and reads", "Indexed storage"
Tests: `tests/unit/inline_members.c`, `tests/integration/replication.c`, `tests/integration/normal_contract.c`, `tests/integration/clients.c`, `tests/integration/room.c`, `tests/integration/failures.c`, `tests/integration/lifecycle.c`, `tests/regression/lagging_reload.c`, `tests/regression/load_across_epochs.c`, `tests/regression/pressure_reload.c`, `tests/regression/trim_resend.c`, `tests/regression/reply_restore.c`, `tests/regression/restore_client_load.c`, `tests/regression/matching_retry_after_eviction.c`, `tests/regression/covered_request_route.c`, `tests/regression/limit_from_deposed_primary.c`, `tests/regression/view_change_minimum.c`, `tests/regression/dead_backup_apply.c`, `tests/regression/stuck_backup_messages.c`, `tests/regression/waiting_status.c`, `tests/regression/stuck_disk.c`, `tests/regression/primary_store_bytes.c`, `tests/regression/hard_state_continues.c`, `tests/fuzzy/cluster.c`

## Purpose

`src/protocol.c` is the core's protocol module: the state every replica keeps
in normal operation and the work it issues from that state. It owns:

- the log cache, its slots and the log frontiers;
- preparation, acknowledgment and commitment in a NORMAL view;
- the storage transactions it submits for itself and for the modules beside
  it, and the readable, durable and safe frontiers those transactions move;
- the hard state written to the store;
- application of committed entries and storage of their results;
- client request routes, the client cache and replies;
- boot from the store, up to the point where `src/transition.c` takes over;
- the emission helpers every core module uses to issue an effect or send a
  message, nonces, internal no-ops and the readiness test;
- what the replica waits for, `vsr_status.waiting`.

Of these, [log.md](log.md) holds the log cache and frontiers, the storage
transactions, the hard state and boot, and [requests.md](requests.md) holds
application and the client routes, cache and replies. This doc holds the
rest, and for the whole module the invariants, the edges, the failure
handling and the tests that prove it.

`src/protocol.h` is the module's private interface: `struct vsr_protocol`
and the helpers the other core modules call (all but `vsr_protocol_send`,
which only this module calls). Its public entry points
(`vsr_protocol_size`, `_init`, `_event`, `_complete`, `_poll`,
`_relieve_pressure`, `_deadline`, `_stop`, `_waiting`) are declared in `src/internal.h`
and called by `src/core.c`.

View change, recovery, discovery, state transfer and boot restore are the
transition module's: [transition.md](transition.md). Checkpoints are
[checkpoint.md](checkpoint.md)'s, epoch handoff is [epochs.md](epochs.md)'s,
and the instance, its operations and leases are [overview.md](overview.md)'s.

The rules this module implements are the public contract's, and this doc does
not restate them: the quorum rules are in
[docs/protocol.md](../../protocol.md) "Authority and quorums", PREPARE, COMMIT
and PREPARE_OK in "Preparation and view change", the durable prerequisites of
each action in "Restart and persistence", and the store's transaction and load
rules in [docs/vsr-api.md](../../vsr-api.md) "Indexed storage".

## Invariants

1. **Nothing grows with the history.** Every array in `struct vsr_protocol`
   is sized by `vsr_options.limits` and laid out once in the instance arena.
   The store is the log and the client index; the module's arrays are bounded
   working sets and completion scoreboards.
2. **An unstored entry keeps its slot.** Entry `op` lives only in log slot
   `(op - 1) % log_cache_entries`. A slot whose entry has no transaction yet
   (`sequence == 0`) or whose transaction is not yet stored
   (`sequence > stored_sequence`) is never evicted or replaced. A proposal
   or a log load that needs such a slot waits; a PREPARE's entry that needs
   one is not taken. Three
   releases do not ask whether an entry is stored: `vsr_protocol_log_clear`
   dropping a suffix the transition module discards, the checkpoint module
   dropping the prefix below a restored checkpoint, and `vsr_protocol_stop`.
3. **One op, one entry.** A slot holding `op` is never overwritten with a
   different entry for the same `op`. `vsr_protocol_log_put` fences the
   replica with `VSR_FAILURE_INVARIANT` when offered one. PREPARE admission
   checks every cached entry of the batch before it pins any.
4. **Frontiers advance over contiguous prefixes.** `stored_sequence` advances
   only across completed transactions with no gap. `durable_sequence` is the
   lesser of the highest SYNC completion and `stored_sequence`. The safe
   sequence is `durable_sequence` under `VSR_DURABLE` and `stored_sequence`
   under `VSR_REPLICATED`. `stable_end` and `stable_commit` take the values a
   transaction recorded only once that transaction is safe.
5. **Loads stay inside the revision they name.** Every LOG, CLIENT and REQUEST
   load names the current `stored_sequence`. A log load starts at or above
   `readable_begin` and below `written_end`, and at most one of this module's
   log loads is outstanding.
   `log_begin <= readable_begin` always: `log_begin` describes the safe
   revision that offers name, `readable_begin` the stored one
   ([decisions/readable-begin-bounds-log-loads](../decisions/readable-begin-bounds-log-loads.md)).
6. **A vote is the safe prefix.** A replica's acknowledged position is
   `stable_end - 1`: a backup's PREPARE_OK carries it, and in NORMAL a
   primary counts itself at it. No transport completion or receipt of a batch
   counts as a vote.
7. **Commitment needs a quorum of safe prefixes.** The primary raises
   `desired_commit` only to a position below its own `stable_end` that at
   least `q = count - faults` members of the current membership, itself
   included, have acknowledged. Commit choice and commit messages never
   lower it.
8. **Only persisted commitment is announced.** The commit a replica sends in
   PREPARE and COMMIT, reports as `vsr_status.committed` and applies through
   is `stable_commit`, the commitment of a safe HARD_STATE. A HARD_STATE
   never records a commitment beyond the last entry appended by its own
   transaction or an earlier one, and a PREPARE's `committed` never passes its
   batch's last entry.
9. **Normal work waits for readiness.** Proposals, commit choice and the
   normal-case sends happen only while `vsr_protocol_ready` holds: NORMAL,
   boot finished, a member of the current membership, not in a TRANSFERRING
   epoch, no hard-state change pending, and the last HARD_STATE safe.
10. **Only a ready full primary proposes, and nothing follows a boundary.** A
    proposal (a request or a no-op) needs readiness, the primary's identity,
    the FULL role, no waiting flag set ("Standing aside") and a free or stored
    slot at `log_end`. No proposal follows
    a RECONFIGURE of the current epoch in the log (`proposed_boundary`), even
    when its slot has been evicted.
11. **Application is ordered and serialized.** Only a FULL member applies.
    It applies from `applied + 1` in order, never past `notified_commit` (so
    never past `stable_commit`), only while nothing holds the application
    (`application_busy`: an APPLY, or the READ_READY, SNAPSHOT_CAPTURE or
    SNAPSHOT_INSTALL of another module), and not before the previous
    batch's results are stored.
12. **An executed reply is backed by the current revision.** A reply with
    `VSR_REPLY_EXECUTED` carries a completed client record loaded from the
    store in the current history generation, and is not emitted while a
    RESTORE is emitted but not yet safe
    ([decisions/executed-reply-redecided-after-restore](../decisions/executed-reply-redecided-after-restore.md)).
13. **Transaction sequences are dense.** Each STORE takes `next_sequence`,
    which then increments. The scoreboard has `operations + 1` slots indexed
    by sequence; a slot is freed when its transaction is safe, and a STORE is
    not issued while its slot is held.
14. **Nonces never repeat within an incarnation.** A nonce is the instance's
    incarnation and a counter that only increments.
15. **No entry is accepted without room.** A proposal or a PREPARE's entry is
    accepted only while the entries accepted and not yet emitted are fewer than
    the host's last ROOM less the entries emitted since. A state transfer
    stores only the entries that fit in the same way
    ([decisions/host-reports-room](../decisions/host-reports-room.md)).

## How it works

### The arena

`vsr_protocol_size` plans one arena: `struct vsr_protocol`, which holds the
current and previous member arrays and the peers inline, each of
`VSR_MAX_MEMBERS` entries, then, each aligned to the cache line
(`cache_line_bytes`, 64 by default, never below `max_align_t` or the
extension arena's alignment), the log cache, the client cache, the routes, the
transaction scoreboard (`operations + 1` slots), the batch scratch array, the
result records and last the extension arena. Sizes use checked arithmetic,
and an impossible plan is `VSR_ELIMIT`. `vsr_protocol_init` points the
remaining arrays into the arena, sets `next_sequence` and the log frontiers to 1 (the
commit frontiers stay 0), installs the seed membership, takes the role from
the seed, else `join_role`, else WITNESS, and initializes the extension
modules in their arena.

### The poll

`src/core.c` calls `vsr_protocol_poll` repeatedly, within its work budget,
until it reports no progress. Each call
does at most one bounded step, trying in order:

1. the boot machine;
2. releasing the result lease once the results' transaction is stored;
3. deciding routes, while fewer than `batch_entries` proposals await their
   APPEND, so that new proposals join the pending batch;
4. the normal STORE (`store_poll`), then SYNC;
5. the extension modules (`vsr_extension_poll`);
6. commit choice on the primary;
7. commit notification;
8. the routes;
9. application;
10. the network: PREPARE and COMMIT on the primary, PREPARE_OK on a backup;
11. evicting one stored cache entry under resource pressure;
12. RECLAIM.

Completions (`vsr_protocol_complete`) only record what happened; the work
they enable is issued by a later poll. Completions dispatch on the tag's
lower 32 bits: tags below `VSR_TAG_EXTENSION` (256) are the module's own,
and tags at or above it go to the extension modules. A route load carries
its route index in the tag's upper 32 bits.

### Room

`entry_room` and `client_room` hold what the host last reported, less what the
core has emitted since; `UINT64_MAX`, the value at init, is no limit. A ROOM or
CLIENT_ROOM event replaces the number. Emitting an APPEND takes its entries from
`entry_room`, in `store_poll` and in `vsr_protocol_store`, and the clients its
proposals brought from `client_room`. A number that would fall below 0 stays 0.

What is accepted and not yet emitted is `[written_end, log_end)`. It is
subtracted when a number is read, not kept, so a discarded proposal gives its
place back, and a TRUNCATE gives none. `vsr_protocol_entry_room` asks whether
`count` more entries may be accepted now, and `vsr_protocol_short` whether not
one may. A proposal for a client with no known request marks its log slot
(`new_client`), and `decide_route` counts the marks in that range
([requests.md](requests.md) "Client routes").

### Preparation

A proposal takes the slot at `log_end` (invariant 10), with the current
epoch and view, and the request's payload lease. The route that proposed it
waits. Without room for one entry (invariant 15) nothing is proposed, no-ops
included, and every route stays as it is until the next ROOM. A full replica
takes a checkpoint meanwhile ([checkpoint.md](checkpoint.md) "Capture").

On the primary, `network_poll` visits peers round-robin from `peer_cursor`,
skipping itself and any peer with a send outstanding (`sending`). For a peer
whose next entry is `max(sent, prepared) + 1`:

- If that entry lies in `[readable_begin, stable_end)`, it builds one
  PREPARE: consecutive cached entries from there, up to `batch_entries`
  entries and `message_bytes` of command payload, stopping at the first
  entry not cached or whose lease cannot be held, with `committed` set to
  `stable_commit` capped at the batch's last entry. If the first entry is
  not cached, it loads from there up to `stable_end` and holds the cursor on
  that peer until the load completes
  ([decisions/log-load-serves-its-peer-first](../decisions/log-load-serves-its-peer-first.md)).
  While that load is out, or when it can't be issued, the peer gets a COMMIT
  heartbeat instead, if its heartbeat is due or it has not been sent that
  number: the lesser of `stable_commit` and the peer's `prepared`, which the
  peer holds, so it sees no gap and its election timer is renewed. If only an
  operation slot is missing, the cursor stays on that peer.
- Otherwise, if the peer's heartbeat is due or it has not been sent the
  current `stable_commit`, it sends COMMIT. A peer acknowledged below
  `readable_begin` thus receives a COMMIT beyond its history and catches up
  through state transfer.

A primary that waits for its disk sends neither ("Standing aside"), so a
primary whose LOAD of a peer's entries hangs is replaced once that LOAD is
`view_timeout_ns` old.

While a boundary waits to be announced, the choice is narrower ("Commit
notification").

Only entries below `stable_end`, that is safely stored on the primary, are
sent. `sent` records the last entry sent, and `commit_sent` the commitment
the PREPARE or COMMIT carried. Each PREPARE sets the peer's `retry_at`
`retry_ns` ahead; when a TIME reaches it, and on any failed SEND, `sent`
falls back to `prepared` and the next PREPARE resends from the acknowledged
position. A COMMIT does not move `retry_at`.

A backup admits a PREPARE (`normal_message`) only in NORMAL, from the
primary of its current epoch and view, and the cluster's; admission does not
wait for readiness. Every such PREPARE re-arms the election deadline, whatever
the backup takes of it. A batch starting beyond `log_end` is then ignored; the
retry brings the gap. A cached entry that differs fences the replica
(invariant 3) before anything is pinned. Of the entries at or beyond `log_end`
it takes only as many as there is room for, and only up to the first whose
cache slot holds an unstored entry; it drops the rest, and the message is
consumed all the same
([decisions/messages-dropped-not-refused](../decisions/messages-dropped-not-refused.md)).
Its acknowledgment then makes the primary send them again. Admitted entries
extend `log_end` and pin the message's lease, and
those that are not no-ops enter the client cache as known requests; entries
below `log_end` are skipped. An
admitted entry whose lease cannot be retained fences the replica
(`VSR_FAILURE_INVARIANT`). Admission does not arm `append_at`, so the
backup's APPEND does not wait for a batch. A higher `committed`, cut at
`log_end - 1`, raises `desired_commit` and marks the hard state dirty, and every PREPARE that
passes these checks, even one whose entries all lie below `log_end`,
marks a PREPARE_OK due. Dropping entries sets
`cut_until` `view_timeout_ns` ahead. Until then a message past the log's end
starts no catch-up (`vsr_protocol_cut`,
[decisions/dropped-entries-are-no-gap](../decisions/dropped-entries-are-no-gap.md)).

The backup sends PREPARE_OK with `stable_end - 1` whenever that passes what it
last sent or its heartbeat is due, one at a time (invariant 6). The primary
records a PREPARE_OK, from a member of its current membership in its
cluster, epoch and view, as the sender's `prepared` when it is higher and
below the primary's own `stable_end`; a higher one is dropped, not capped.

### Commitment

`commit_poll` runs on a ready primary. For each member's `prepared` above
`desired_commit` and below `stable_end` it counts the members at or above
it, and adopts the highest position with at least `count - faults` votes. It
then marks the hard state dirty: the new commitment reaches peers and the
application only through `stable_commit` (invariant 8).

A backup learns commitment from a PREPARE's `committed` or from COMMIT, which
also re-arms its election deadline. A COMMIT beyond `log_end` raises
`desired_commit` only to `log_end - 1`; the HARD_STATE clamp keeps
`stable_commit` within the stored log. A COMMIT above `desired_commit` sets
`hard_dirty` to whether `desired_commit` now exceeds `stable_commit`. A
COMMIT does not mark a PREPARE_OK due.

In the temporary Jepsen comparison build only, `commit_poll` records
quorum choice separately from increases in the status's effective committed
prefix. The latter can be learned or restored rather than newly chosen.
The observations copy scalars into a bounded buffer lent by the example;
they do not change the replica's time or decisions.

### Commit notification

While `notified_commit < stable_commit`, the poll announces each next
committed entry, in order, to the extension modules
(`vsr_extension_committed`), loading it if it is not cached. Entries below
`readable_begin` are skipped: a published checkpoint already covers them. No
entry but a boundary waits for a peer, so a dead member never holds back
application or replies.

Announcing the current epoch's RECONFIGURE (`proposed_boundary`) changes the
membership at once, and no COMMIT of the old epoch can follow it. A NORMAL
primary therefore first runs the network until each other member either

- has been sent `stable_commit` in a PREPARE or COMMIT (`commit_sent`), or
- still has a SEND outstanding (`sending`) once `boundary_at` has passed. The
  poll that first finds the boundary waiting sets `boundary_at` `retry_ns`
  ahead.

Issuing the message is enough: a SEND that ends RETRY rewinds `sent`, not
`commit_sent`. While the boundary waits, a peer gets a PREPARE only if that
PREPARE carries `stable_commit`, and nothing is loaded for it; any other peer
gets a plain COMMIT, since a lagging or dead one would otherwise be sent batch
after batch that ends below the commitment. A member left out learns the
epoch from START_EPOCH or NEW_EPOCH
([decisions/boundary-final-commit](../decisions/boundary-final-commit.md)).

These are the primary's own rules for ending the wait. It often ends sooner: a
live backup that receives the final commitment enters the new epoch and
announces it, and its START_EPOCH takes the waiting primary in at once
([epochs.md](epochs.md) "From a message"), even with a SEND to a dead member
outstanding.

### Timers

A TIME event arms `heartbeat_at`, `election_at` and each peer's `retry_at` if
unset. At `heartbeat_at` every peer's heartbeat is marked due; at a peer's
`retry_at` its `sent` falls back to `prepared`. `vsr_protocol_normal` re-arms
all of them. `vsr_protocol_deadline` reports the earliest of `heartbeat_at`,
the peers' `retry_at`, `append_at`, `boundary_at`, the waiting onsets, the
routes' deadlines and the extension
modules' deadline, each only while something would act on it
([decisions/deadline-means-work](../decisions/deadline-means-work.md)):

- `heartbeat_at` and the peers' `retry_at` count in every state, since every
  TIME past them re-arms them. The heartbeat also brings every replica a
  TIME at least once per `heartbeat_ns`, so a timer that a message arms
  starts from a `now` no older than that.
- `append_at` counts while entries past `written_end` wait for it and the
  STORE could be issued: its transaction slot is free and an operation is
  available.
- `boundary_at` counts while a boundary waits only for members whose SEND is
  outstanding, and its entry is cached or could be loaded, so a host that
  wakes at the deadline waits for outstanding SENDs at most `retry_ns`.
  `vsr_protocol_normal` and `vsr_protocol_configuration` clear it.
- A route's deadline, `view_timeout_ns` after it asked for a round of read
  probes, counts while the route waits for that round before a LIMIT
  ([requests.md](requests.md) "Client routes").
- A waiting flag's onset counts while its cause holds and the flag isn't
  set: the TIME that reaches it sets the flag ("Waiting"). The transition
  module also reports expiry deadlines for recovery observations.
- The backup's `election_at` is reported by the transition module, whose
  poll acts on it.

### Waiting

`vsr_protocol_waiting` keeps `vsr_status.waiting`. `src/core.c` calls it after
every admitted event and every poll, and once more before a step ends, so the
flags are current at each poll and after each TIME; a change calls
`vsr_changed`, so the step reports `STATE_CHANGED`. A flag is set once its
onset, `view_timeout_ns` after its cause began, is at or before `now`, and is
cleared when the cause is gone or its onset moves ahead
([decisions/waiting-counts-op-age](../decisions/waiting-counts-op-age.md)).
A cause dated before the first TIME counts from that TIME (`origin`). These
onsets cost constant time:

- **STORE**: the transaction past `safe_sequence`, if one is out, is the
  oldest STORE not yet safe, since transactions turn safe in sequence order;
  each records `now` when it is emitted (`emitted`).
- **LOAD**: the runtime keeps its published LOADs in a list in publication
  order, so the head is the oldest (`vsr_operation_oldest_load`). A LOAD
  leaves it when its completion is admitted, `RETRY` included, or when a stop
  recycles it unissued.
- **ROOM**: `room_since` is when `entries_left` went to 0, `VSR_NO_DEADLINE`
  while there is room. The checkpoint module reports a failed CAPTURE or a
  SNAPSHOT_SYNC that ended `RETRY` (`vsr_protocol_checkpoint_failed`, which
  sets `room_failed` while the room is 0) and each publication
  (`vsr_protocol_checkpoint_published`, which restarts `room_since` and
  clears `room_failed`). The cause holds only with `room_failed`.
- **QUORUM**: `quorum_since` is when this NORMAL primary began to hold a
  stable entry above `desired_commit` (invariant 7's commitment) or when that
  commitment last changed while it did; `quorum_commit` holds the commitment
  it was then.

**RECOVERIES** comes from the transition module's bounded current-member
observations. It is a warning only ([recovery.md](recovery.md) "Suspected
group loss").

In FAILED, STOPPING, STOPPED and RETIRED, and once quiesced, the flags are 0
and `room_since` and `quorum_since` are reset. `vsr_protocol_aside` says
whether STORE, LOAD or ROOM is set; modules read it and the flags, and none
recomputes them.

### Standing aside

A NORMAL primary acts on the disk and quorum flags, not RECOVERIES
([decisions/stuck-disk-stands-aside](../decisions/stuck-disk-stands-aside.md)):

- While it waits for its disk (`vsr_protocol_aside`) it falls silent:
  `network_poll` sends no PREPARE or COMMIT, and the transition module no
  START_VIEW. Its backups elect after their view timeout; it stays in its view
  and state, and leads again once the wait ends if it still is the view's
  primary. A backup that waits still acknowledges what it stores.
- While it waits for its disk or for its quorum (QUORUM), it proposes nothing
  (invariant 10), no-ops included, and answers `VSR_REPLY_BUSY` to each new
  request, to a route in DECIDE that would propose or wait for an entry already
  in the log, and to a route in WAIT whose op its stored results don't yet
  cover. A route whose LOAD is out keeps waiting for it; a client query is
  answered as before ([requests.md](requests.md) "Client routes"). Waiting for
  its quorum alone, it goes on sending PREPAREs and heartbeats: its backups may
  be the ones that can't store, and they elect no one.

### Emission and sends

`vsr_protocol_emit` is the one way the core modules issue an effect: it
acquires an operation with the given completion-byte reservation, copies the
metadata, holds each named lease and publishes. A refused acquire or hold
aborts and returns false, leaving the caller to retry from a later poll.
`store_poll`, `network_poll` and `apply_poll` build their operations
directly, holding one lease per entry.

`vsr_protocol_send` wraps a message in the envelope of the replica's cluster,
epoch, view and identity, and emits it as SEND with one lease. This module
sends PREPARE_OK and COMMIT through it and builds PREPARE directly; the
other modules emit their messages with tags of their own. A SEND
completion clears the destination peer's `sending` flag (the sender's own
for PREPARE_OK), found by member id in the current membership; a failed
SEND also rewinds `sent` and marks the heartbeat due.

### Configuration, readiness, no-ops and nonces

`vsr_protocol_configuration` copies an epoch's current membership, and its
previous one when it names one, into the module's own arrays, finds the
replica's index, updates the status (configuration, epoch, transition op,
primary) and resets every peer: its id, a heartbeat due, no `retry_at`, and
all progress and `sending` cleared, with the cursor at the first and no
longer due back at the peer of an outstanding log load. A new epoch clears
`proposed_boundary` and changes the history generation.
`vsr_protocol_normal` marks boot READY and, unless a later epoch's
descriptor waits for its fence (`vsr_epochs_waiting`, [epochs.md](epochs.md)
invariant 3), enters NORMAL: it sets `last_normal_view` to the view, finds
the primary, resets the peers' progress and re-arms the timers, sets the
replica's own `prepared` to `stable_end - 1` when it is a member, and calls
`vsr_extension_normal`. Each safe transaction in NORMAL moves that own
`prepared` with `stable_end`.

`vsr_protocol_noop` proposes a NOOP under the same conditions as a request;
`src/reads.c` uses it to commit a current-view entry. `vsr_protocol_nonce`
returns the next nonce; `vsr_protocol_ready` is invariant 9's test.

### Stop

`vsr_protocol_stop` stops the extension modules and releases every route's
leases, every cached entry and the result lease; a second call does
nothing. `src/core.c` calls it once, when it quiesces the protocol, and
passes the module no event,
completion or poll after it. `vsr_protocol_complete` also ignores every
completion once the replica is RETIRED.

## Edges

- **[overview.md](overview.md)** (`src/core.c`, `src/objects.c`): the core
  calls the entry points, validates every event and completion before they
  arrive, fences failed completions itself, and owns operations, leases and
  the reserves. `vsr_protocol_event` returns `VSR_AGAIN` only before it
  retains or changes anything. `vsr_protocol_relieve_pressure` runs only
  when the poll is idle and an input is blocked.
- **`src/validate.c`**: a PREPARE reaching `normal_message` is nonempty, ends
  at `number` and commits no further; requests and entries are structurally
  valid.
- **[transition.md](transition.md)**: every event goes first to the
  extension modules, which handle what is theirs, and completions tagged at
  or above `VSR_TAG_EXTENSION` are theirs alone. The transition
  module reads `election_at` to start a view change, and on leaving view
  change or recovery calls `vsr_protocol_normal`. It uses
  `vsr_protocol_log_put`, `_log_clear`, `_log_find` and `_load_log` to
  install a selected log, `vsr_protocol_store` and `vsr_protocol_hard` to
  persist it, `vsr_protocol_history_changed`, `vsr_protocol_configuration`,
  `vsr_protocol_available_bytes`, `vsr_protocol_nonce`,
  `vsr_protocol_ready`, `vsr_protocol_cut` and `vsr_protocol_emit`, and writes the frontiers,
  `hard_sequence`, `hard_dirty`, `identity_pending`, `proposed_boundary`,
  `replay` and `replay_through` directly. When it discards a log suffix it also moves each WAIT
  route at or beyond it to REPLY with NOT_PRIMARY. It owns boot from the
  RECOVER step (`vsr_extension_boot_loaded`, `_boot_missing`) and gates
  application with `vsr_extension_apply_ready`.
- **[checkpoint.md](checkpoint.md)**: publishes, trims and restores through
  `vsr_protocol_store` and `vsr_protocol_hard`, calls
  `vsr_protocol_history_changed` after a restoration, emits its own effects
  through `vsr_protocol_emit`, and reads `vsr_protocol_available_bytes`,
  `applied_view` and the frontiers. It writes `log_begin`,
  `checkpoint_requested` and `application_busy`, and for a restoration
  `hard_sequence`, `written_end`, `log_end`, `desired_commit`,
  `clients_stored`, `clients_sequence`, `applied_view` and `replay`; it
  releases the cache entries below a restored checkpoint itself. Its
  outstanding reads bound RECLAIM.
- **[epochs.md](epochs.md)**: installs configurations through
  `vsr_protocol_configuration`, persists epoch records through
  `vsr_protocol_hard` and `vsr_protocol_store`, sends through
  `vsr_protocol_emit`, and calls `vsr_protocol_normal` when a member
  finishes installing an epoch. `vsr_protocol_hard` asks it and the transition
  module what they have issued that memory doesn't have yet
  (`vsr_epochs_issued`, `vsr_transition_issued`). It also writes the epoch's phase, the
  previous membership, `last_normal_view`, `hard_sequence`, `hard_dirty` and
  `replay` directly. It receives commit notifications, vetoes
  application per entry (`vsr_extension_apply_allowed`), answers
  `vsr_epochs_ready` for CHECK_EPOCH replies, and is told of each entry into
  NORMAL.
- **`src/reads.c`**: uses `vsr_protocol_ready`, `vsr_protocol_noop`,
  `vsr_protocol_awaits` and `vsr_protocol_nonce`, confirms the view for a route
  before a LIMIT (`vsr_reads_ask`, `vsr_reads_round`), emits its effects
  through `vsr_protocol_emit`, sets `application_busy` while its READ_READY is
  outstanding, and is told of each entry into NORMAL (`vsr_extension_normal`).
- **The host** sees only effects: STORE, SYNC, LOAD, RECLAIM, APPLY,
  SNAPSHOT_INSTALL, SEND and REPLY, under
  [docs/vsr-api.md](../../vsr-api.md) "Indexed storage" and "Application
  operations and failures".

## Failure handling

| Condition | Outcome |
| --- | --- |
| A different entry offered for a cached op | `VSR_FAILURE_INVARIANT` |
| An admitted PREPARE entry the cache refuses | `VSR_FAILURE_INVARIANT` |
| Metadata too large to copy into an operation | `VSR_FAILURE_INVARIANT` |
| A STORE completion naming another transaction than its scoreboard slot holds, or a route load naming a route beyond `pending_requests` | `VSR_FAILURE_INVARIANT` |
| A LOG, CLIENT or REQUEST load completing NOT_FOUND (the other failing statuses are fenced before) | `VSR_FAILURE_STORAGE` |
| A load returning another revision than requested | `VSR_FAILURE_STORAGE` |
| A client record for another client or beyond `vsr_status.committed`; a request entry for another client or at or beyond `written_end` | `VSR_FAILURE_STORAGE` |
| A stored identity or start mode that does not match | `VSR_FAILURE_IDENTITY` |
| `next_sequence`, a recovered sequence, `log_end`, the nonce counter or `history_generation` at its limit | `VSR_FAILURE_EXHAUSTED` |

Transient outcomes are retried, never fenced:

- A RETRY on the boot load returns to LOAD; on a route load, the route
  returns to the state that issues it; on a log load, the next poll that
  needs the entries loads again. A route load completing for an old history
  generation is dropped, whatever its status, and the route reloads.
- A failed SEND rewinds the peer to its acknowledged position and marks its
  heartbeat due.
- A failed RECLAIM lowers the issued floor to the last completed one, so the
  next poll issues it again.
- A refused emission, a full scoreboard slot, a missing operation slot or a
  hold refused for resources leaves the state unchanged; a later poll retries.
- A REQUEST or CLIENT_QUERY with no free route returns `VSR_AGAIN` before it
  is retained. A PREPARE whose new entries find no free cache slot is
  consumed and cut there (decisions/messages-dropped-not-refused).

`src/core.c` fences failed STORE and SYNC (STORAGE), failed APPLY
(APPLICATION), a failed SNAPSHOT_INSTALL (SNAPSHOT if CORRUPT, APPLICATION
otherwise), a LOAD that is CORRUPT, FAILED or CANCELLED (STORAGE), a
RECOVERY load that is REFUSED (IDENTITY) and a CORRUPT RECLAIM before they
reach `vsr_protocol_complete`. A failed SEND and any other failed RECLAIM
reach it.

The client-record check compares with the safe commitment while the load
reads the stored revision. Only a RESTORE stores client records above the
safe commitment, and no route loads until it is safe
([requests.md](requests.md) "Client routes"), so a record above the
commitment is inconsistent storage.

## Tests that prove it

- `tests/integration/replication.c`: groups of one to five members, with
  and without a witness, prepare, commit and apply commands past the log and
  client caches; duplicate, stale and non-primary replies; heartbeat
  commits.
- `tests/integration/normal_contract.c`: progress at the minimum capacities;
  readability waiting for the first missing STORE completion (invariant 4);
  lagging peers sharing one cache slot (invariant 2); a witness rejoining a
  primary that trimmed below it.
- `tests/integration/clients.c`: the reply table, conflicting retries before
  and after restart, ordering, routing, boundary BUSY, client queries,
  shared routes, payload backpressure and `batch_delay_ns`, whose deadline
  is not reported while no operation slot is free.
- `tests/integration/room.c`: a primary and a backup short of room, what each
  number counts, `LIMIT`, and both events in every state (invariant 15).
- `tests/integration/failures.c`: each load status and inconsistent load
  result, boot load retry, absent store and identity mismatch.
- `tests/integration/lifecycle.c`: every operation reached through protocol
  work, under STOP and failure; crashes between STORE and SYNC.
- `tests/regression/lagging_reload.c`: a log load serves its peer first.
- `tests/regression/load_across_epochs.c`: a log load that outlives its
  configuration leaves the new group's cursor alone.
- `tests/regression/pressure_reload.c`: pressure relief waits for an idle
  poll.
- `tests/regression/trim_resend.c`: loads stay above `readable_begin`, and a
  peer below it gets COMMIT (invariant 5).
- `tests/regression/reply_restore.c`: invariant 12.
- `tests/regression/restore_client_load.c`: between a RESTORE's STORE and its
  SYNC no route loads and no executed reply is emitted (invariant 12).
- `tests/regression/matching_retry_after_eviction.c`: a route whose own
  entry was evicted isn't compared with an older one
  ([requests.md](requests.md) "Client routes").
- `tests/regression/covered_request_route.c`: a route that gave up its
  request, and whose op a restored checkpoint covers, is never proposed or
  compared ([requests.md](requests.md) "Client routes").
- `tests/regression/limit_from_deposed_primary.c`: a route is answered LIMIT
  only once a round has confirmed the view, and BUSY at its deadline or while
  the primary waits for its disk or its quorum ([requests.md](requests.md)
  "Client routes").
- `tests/regression/view_change_minimum.c`: a waiting route releases its
  payload once stored.
- `tests/regression/dead_backup_apply.c`: a group with a dead member keeps
  replying far past `batch_entries` requests, and a boundary waits for a
  dead member's SEND no longer than "Commit notification" allows. Over real
  engines, `test_backup_down` in `tests/integration/engine.c` proves the
  first with a crashed backup, which then recovers and catches up.
- `tests/regression/waiting_status.c`: each waiting flag's onset, deadline,
  `STATE_CHANGED` and end, in both durability modes, and the states that
  report none.
- `tests/regression/stuck_disk.c`: "Standing aside", in both durability
  modes: a primary whose STOREs or client LOAD are held falls silent and
  answers BUSY, every member's STOREs held, a primary that waits for its
  quorum answers BUSY and goes on sending, and a lagging backup gets COMMITs
  it holds while its entries load. Over the simulation,
  `tests/integration/full_disk.c` holds a hang, a full disk and failed writes
  on a backup, on the primary and on all members to what standing aside
  promises (`hang`, `full`, `errors`), and keeps the views still while the
  primary can't read (`reads`).
- `tests/regression/primary_store_bytes.c`: a primary that takes more than
  `message_bytes` of commands at once stores them in STOREs of at most
  `message_bytes` of APPEND payload, the first before its batch delay ends.
- `tests/regression/hard_state_continues.c`: no hard state undoes a change that
  an earlier one stored and memory doesn't have yet ([log.md](log.md) "Hard
  state").
- `tests/fuzzy/cluster.c`: seeded and fuzzed clusters under faults, with the
  memory host's convergence and storage oracles.

## Known limits

- **A request short of room can wait for ever.** It holds its route and its
  payload until the host reports room, so `pending_requests` of them keep new
  requests and queries out. The replica's own checkpoint makes the host report it
  ([decisions/full-log-takes-a-checkpoint](../decisions/full-log-takes-a-checkpoint.md)),
  unless an entry that doesn't commit keeps the log.
- **Each change of commitment pauses the pipeline.** Readiness requires a
  clean, safe hard state, so after every commit advance the primary neither
  proposes nor sends until the HARD_STATE carrying it is safe, which under
  `VSR_DURABLE` includes a SYNC; a backup likewise stops acknowledging.
- **A peer may get two sends at once.** `vsr_protocol_normal` and
  `vsr_protocol_configuration` clear every peer's `sending` flag while sends
  may be outstanding
  ([open/peer-send-flag-reset](../open/peer-send-flag-reset.md)).
- **A demoted primary may delay one APPEND.** A transfer that discards an
  unstored proposal leaves `append_at` set, so the replica's first APPEND as
  a backup can wait for it, at most `batch_delay_ns`
  ([open/demoted-primary-append-delay](../open/demoted-primary-append-delay.md)).
- **Some branches and fields are dead**: an own-install boot branch, a
  CHECKPOINT event case and fields that are never read
  ([open/protocol-unreachable-state](../open/protocol-unreachable-state.md)).
- **One rule of the boundary's wait is untested**: that a member with no SEND
  outstanding is waited for after `boundary_at` too
  ([open/test-boundary-wait-no-slot](../open/test-boundary-wait-no-slot.md)).
