# Replication

Covers: `src/protocol.c`, `src/protocol.h`
Contract: `include/vsr.h`; DESIGN.md "Replication and recovery", "Storage and application state", "Client and read semantics", "Memory, scheduling, and failure"; docs/protocol.md "Authority and quorums", "Preparation and view change", "Restart and persistence"; docs/vsr-api.md "Driving the core", "Requests, replies, and reads", "Indexed storage"
Tests: `tests/integration/replication.c`, `tests/integration/normal_contract.c`, `tests/integration/clients.c`, `tests/integration/failures.c`, `tests/integration/lifecycle.c`, `tests/regression/lagging_reload.c`, `tests/regression/pressure_reload.c`, `tests/regression/trim_resend.c`, `tests/regression/reply_restore.c`, `tests/regression/view_change_minimum.c`, `tests/fuzzy/cluster.c`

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
  message, nonces, internal no-ops and the readiness test.

`src/protocol.h` is the module's private interface: `struct vsr_protocol`
and the helpers the other core modules call. Its public entry points
(`vsr_protocol_size`, `_init`, `_event`, `_complete`, `_poll`,
`_relieve_pressure`, `_deadline`, `_stop`) are declared in `src/internal.h`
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
   (`sequence > stored_sequence`) is never released or replaced. A proposal,
   an admitted PREPARE or a log load that needs such a slot waits.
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
    the FULL role and a free or stored slot at `log_end`. No proposal follows
    a RECONFIGURE of the current epoch in the log (`proposed_boundary`), even
    when its slot has been evicted.
11. **Application is ordered and serialized.** Only a FULL member applies.
    It applies from `applied + 1` in order, never past `notified_commit` (so
    never past `stable_commit`), with one APPLY outstanding, and not before
    the previous batch's results are stored.
12. **An executed reply is backed by the current revision.** A reply with
    `VSR_REPLY_EXECUTED` carries a completed client record loaded from the
    store in the current history generation, and is not emitted while a
    RESTORE is outstanding
    ([decisions/executed-reply-redecided-after-restore](../decisions/executed-reply-redecided-after-restore.md)).
13. **Transaction sequences are dense.** Each STORE takes `next_sequence`,
    which then increments. The scoreboard has `operations + 1` slots indexed
    by sequence; a slot is freed when its transaction is safe, and a STORE is
    not issued while its slot is held.
14. **Nonces never repeat within an incarnation.** A nonce is the instance's
    incarnation and a counter that only increments.

## How it works

### The arena

`vsr_protocol_size` plans one arena: `struct vsr_protocol`, then, each
aligned to the cache line (`cache_line_bytes`, 64 by default, never below
`max_align_t` or the extension arena's alignment), the current and previous
member arrays, the peers, the log cache, the client cache, the routes, the
transaction scoreboard (`operations + 1` slots), the batch scratch array, the
result records and last the extension arena. Sizes use checked arithmetic,
and an impossible plan is `VSR_ELIMIT`. `vsr_protocol_init` points the
arrays into the arena, sets `next_sequence` and the log frontiers to 1 (the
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
they enable is issued by a later poll. Completion tags below
`VSR_TAG_EXTENSION` (256) are the module's own; higher tags go to the
extension modules. A route load carries its route index in the tag's upper 32
bits.

### Log cache and frontiers

The log cache holds `log_cache_entries` slots. Each holds an entry, its
payload lease and the sequence of the transaction that appended or loaded it.
The frontiers are log positions:

| Frontier | Meaning |
| --- | --- |
| `log_begin` | first entry the safe revision retains |
| `readable_begin` | first entry the stored revision retains |
| `stable_end` | end of the log appended by safe transactions |
| `written_end` | end of the log that has an APPEND issued |
| `log_end` | end of the log in memory, including unstored proposals |
| `desired_commit` | commitment known locally, to be persisted |
| `stable_commit` | commitment of the latest safe HARD_STATE |
| `notified_commit` | last entry announced to the extension modules |
| `applied` (status) | last entry applied |

A cached entry leaves its slot in three ways: another entry takes the slot
once this one is stored (invariant 2), `vsr_protocol_log_clear` drops a
suffix for the transition module, or eviction releases it. Eviction takes
the first stored entry it finds, one per call: the poll evicts when free
leases are within two of the reserve or available payload bytes fall below
the progress reserve, and `vsr_protocol_relieve_pressure` evicts when
`src/core.c` asks for room for a blocked input while the poll is idle. An
evicted entry returns through a log load
([decisions/log-cache-evicts-only-stored-entries](../decisions/log-cache-evicts-only-stored-entries.md)).

`vsr_protocol_load_log(first, end)` issues one LOG load of at most
`batch_entries` entries and at most `message_bytes` (or the available payload
bytes, if fewer), and refuses when fewer than `command_bytes` are available.
It shortens the range at the first entry whose slot holds a different,
unstored entry. Loaded entries enter the cache marked with the load's
sequence, so they are evictable at once. When an unstored entry has taken a
loaded entry's slot in the meantime, that entry and the rest of the result
are dropped; the range stays loadable.

### Storage transactions

The module submits every STORE in the core, through two paths:

- `store_poll` writes the normal case's own changes, at most one of each, in
  one transaction: IDENTITY while `identity_pending` is set (a store being
  created), APPEND of up to `batch_entries` cached entries from
  `written_end`, CLIENTS for the last application batch, and HARD_STATE
  while `hard_dirty` or `identity_pending` is set. It issues once any of
  these is pending.
  An APPEND alone, shorter than a batch, waits until `append_at`, which a
  proposal arms with `batch_delay_ns` when it starts a new batch.
- `vsr_protocol_store` submits a transaction another module builds: the
  checkpoint module's PUBLISH_CHECKPOINT, RESTORE_CHECKPOINT, TRIM and
  HARD_STATE; the transition module's TRUNCATE, APPEND and HARD_STATE; the
  epochs module's HARD_STATE. The caller states the log end, commitment and
  client-record frontier the transaction leaves. A TRIM or RESTORE change
  also records the retained log begin and whether it replaces the client
  base.

Both record a scoreboard entry: sequence, `append_end`, committed position,
`clients_through`, retained begin and the restore flag. A STORE completion
marks it complete; `advance_transactions` then moves `stored_sequence` over
the completed prefix, raising `readable_begin` and the stored client
frontier (`clients_stored`) from each transaction, and moves the safe
sequence. Each safe transaction sets `stable_end` to its `append_end`, raises
`stable_commit` to its commitment and frees its scoreboard slot. Every
transaction therefore states the log end it leaves, including one that
appends nothing.

Under `VSR_DURABLE`, `sync_poll` keeps one SYNC outstanding through the
highest issued sequence. Under `VSR_REPLICATED` no SYNC is issued and the
stored prefix is the safe one.

`reclaim_poll` issues RECLAIM up to the lowest of: the safe sequence, the
lowest sequence the extension modules still read
(`vsr_extension_min_sequence`), and the sequence named by any outstanding
LOAD (other than RECOVERY) or SNAPSHOT_CAPTURE. It issues only when that
floor rises, one at a time.

### Hard state

`vsr_protocol_hard` builds the record from the status: view,
`last_normal_view`, `desired_commit`, the configuration, the role, and a
state mapped from the replica's state (VIEW_CHANGE; RECOVERING for
RECOVERING and WARMING; TRANSITIONING; RETIRED; NORMAL otherwise). Any module
that changes one of these sets `hard_dirty`; `store_poll` writes the record,
clamping its commitment to the log the same transaction leaves appended, and
records the transaction as `hard_sequence`. `hard_dirty` stays set while the
written commitment is below `desired_commit`. Readiness (invariant 9)
requires the record clean and `hard_sequence` safe, so each change of view,
role, epoch or commitment pauses normal sends and proposals until its
HARD_STATE is safe.

### Preparation

A proposal takes the slot at `log_end` (invariant 10), with the current
epoch and view, and the request's payload lease. The route that proposed it
waits.

On the primary, `network_poll` visits peers round-robin from `peer_cursor`,
skipping itself and any peer with a send outstanding (`sending`). For a peer
whose next entry is `max(sent, prepared) + 1`:

- If that entry lies in `[readable_begin, stable_end)`, it builds one
  PREPARE: consecutive cached entries from there, up to `batch_entries`
  entries and `message_bytes` of command payload, with `committed` set to
  `stable_commit` capped at the batch's last entry. If the first entry is
  not cached, it loads from there and holds the cursor on that peer until
  the load completes
  ([decisions/log-load-serves-its-peer-first](../decisions/log-load-serves-its-peer-first.md)).
  If only an operation slot is missing, the cursor stays on that peer.
- Otherwise, if the peer's heartbeat is due or it has not been sent the
  current `stable_commit`, it sends COMMIT. A peer acknowledged below
  `readable_begin` thus receives a COMMIT beyond its history and catches up
  through state transfer.

Only entries below `stable_end`, that is safely stored on the primary, are
sent. `sent` records the last entry sent; `retry_ns` after the last PREPARE
and on any failed SEND, `sent` falls back to `prepared` and the next PREPARE
resends from the acknowledged position.

A backup admits a PREPARE (`normal_message`) only in NORMAL, from the
primary of its current epoch and view. A batch starting beyond `log_end` is
ignored; the retry brings the gap. Admission is atomic: a cached entry that
differs fences the replica (invariant 3), and an entry at or beyond `log_end`
whose slot holds an unstored entry makes the whole message `VSR_AGAIN`
before anything is pinned. Admitted entries extend `log_end` and pin the
message's lease; entries below `log_end` are skipped. Admission does not
arm `append_at`, so the backup's APPEND does not wait for a batch. A higher `committed` raises `desired_commit`, and every
admitted PREPARE re-arms the election deadline and marks a PREPARE_OK due.

The backup sends PREPARE_OK with `stable_end - 1` whenever that passes what it
last sent or its heartbeat is due, one at a time (invariant 6). The primary
records a PREPARE_OK as the sender's `prepared` when it is higher and below
the primary's own `stable_end`.

### Commitment

`commit_poll` runs on a ready primary. For each member's `prepared` above
`desired_commit` and below `stable_end` it counts the members at or above
it, and adopts the highest position with at least `count - faults` votes. It
then marks the hard state dirty: the new commitment reaches peers and the
application only through `stable_commit` (invariant 8).

A backup learns commitment from a PREPARE's `committed` or from COMMIT, which
also re-arms its election deadline. A COMMIT beyond `log_end` raises
`desired_commit` only to `log_end - 1`; the HARD_STATE clamp keeps
`stable_commit` within the stored log.

### Commit notification

While `notified_commit < stable_commit`, the poll announces each next
committed entry, in order, to the extension modules
(`vsr_extension_committed`), loading it if it is not cached. Entries below
`readable_begin` are skipped: a published checkpoint already covers them. A
NORMAL primary first runs the network until every other member has been sent
`stable_commit` in a PREPARE or COMMIT (`commit_sent`), so that a boundary
announcement, which changes the membership at once, comes after the final
commit of the old group has been issued.

### Application and results

`apply_poll` collects consecutive cached committed entries from
`applied + 1`, up to `batch_entries` and to as many as the available payload
bytes can hold results of `result_bytes`, stopping at the first entry the
extension modules do not allow (`vsr_extension_apply_allowed`). A missing
first entry is loaded first. While a transition forbids application
(`vsr_extension_apply_ready`), nothing is loaded or applied. The APPLY reserves the
batch's result bytes only and carries the replay flag during boot replay.

The APPLY completion records one client record per non-no-op entry, updates
the client cache, sets `applied` and marks the results pending. The next
`store_poll` transaction carries them as a CLIENTS change, with
`clients_through` set to the batch's last op. A batch of only no-ops writes
no CLIENTS change; if nothing else is pending either, `clients_stored`
advances at once with no transaction. The next APPLY waits until the
results' transaction is stored, and routes waiting on those entries move on
once `clients_stored` reaches them.

### Client routes

A REQUEST or CLIENT_QUERY takes a route among `pending_requests`
(`request_event`). A new attempt of a request already routed shares its route,
which then replies on the newest route handle; one with different contents
gets INVALID on a route of its own. A request from a client with a different
request pending gets BUSY if newer, STALE_REQUEST if older. A witness answers
NOT_PRIMARY to everything, a backup to requests, and a replica not in NORMAL
answers BUSY. With no free route the event is `VSR_AGAIN`.

A route then moves through these states:

| State | Work |
| --- | --- |
| CLIENT | load the client's completed record (CLIENT load) |
| REQUEST | load the client's latest retained entry (REQUEST load); skipped when the completed record already reaches the request |
| DECIDE | merge the loads with the cache and in-flight proposals, then reply, wait or propose |
| WAIT | proposed or known pending; wait until `clients_stored` reaches its op, then reload |
| REPLY | emit the reply and free the route |

`decide_route` merges the loaded records with the log cache, other waiting
routes and the client cache into the client's latest known request. A
stored completed record in the client cache (`completed_op <=
clients_stored`) newer than the loaded one sends the route back to reload. A
query then replies with the client's state. A request is answered under the
contract's reply table ([docs/vsr-api.md](../../vsr-api.md) "Requests,
replies, and reads"), checked in this order:

1. a completed match replies OK and EXECUTED; a CHECK_EPOCH match first
   waits for `vsr_epochs_ready`;
2. a newer known or completed request replies STALE_REQUEST;
3. a known pending match waits, or replies INVALID if its contents differ;
4. a known request newer than the completed one replies BUSY;
5. the epoch, primary, RECONFIGURE target, boundary and CHECK_EPOCH target
   checks;
6. a new proposal.

The client cache (`client_cache_entries`) remembers each client's latest
known and completed request and op, evicting the least recently stamped.
`vsr_protocol_history_changed` clears it and bumps `history_generation`; a
route whose generation is old starts again from CLIENT, whether it is
loading, deciding or holding an executed reply. A WAIT route releases its
request payload once the append carrying it is stored, cached or not
([decisions/stored-proposal-releases-payload](../decisions/stored-proposal-releases-payload.md)).

### Timers

A TIME event arms `heartbeat_at`, `election_at` and each peer's `retry_at` if
unset. At `heartbeat_at` every peer's heartbeat is marked due; at a peer's
`retry_at` its `sent` falls back to `prepared`. `vsr_protocol_normal` re-arms
all of them. `vsr_protocol_deadline` reports the earliest of `heartbeat_at`,
`append_at`, the peers' `retry_at` and the extension modules' deadline. The
backup's `election_at` is not reported: the transition module checks it in
its poll, and the heartbeat deadline, always shorter than `view_timeout_ns`,
brings the TIME after which that poll observes it.

### Boot

The module's boot machine runs before any normal work:

| Step | Effect |
| --- | --- |
| LOAD | issue LOAD RECOVERY of `manifest_bytes` |
| LOADING | on RETRY, back to LOAD; on NOT_FOUND, CREATE under `VSR_START_NEW`, RECOVER otherwise; on success, restore the frontiers and RECOVER |
| CREATE | the first STORE carries IDENTITY and HARD_STATE; then PERSIST |
| PERSIST | once that HARD_STATE is safe: INSTALL, or NORMAL for a witness |
| INSTALL | issue SNAPSHOT_INSTALL; INSTALLING until it completes |
| RECOVER | the transition module drives the replica |

A loaded store must match the options' cluster, replica and durability and
be opened with `VSR_START_RECOVER`, or the replica fences with
`VSR_FAILURE_IDENTITY`. Its hard state restores view, role, configuration,
commitment and `last_normal_view`, and its sequence restores every sequence
frontier. The machine then stays in RECOVER, and
`vsr_extension_boot_loaded` hands the replica to the transition module, which
restores, replays and enters a state. While the transition module sets
`replay`, application runs although boot is not READY, and each APPLY carries
the replay flag. `boot_complete` also has a branch that installs the
application and replays itself, taken when `vsr_extension_boot_loaded`
returns false; it never does
([open/protocol-unreachable-state](../open/protocol-unreachable-state.md)).
An INSTALL completion enters NORMAL.

### Emission and sends

`vsr_protocol_emit` is the one way the core modules issue an effect: it
acquires an operation with the given completion-byte reservation, copies the
metadata, holds each named lease and publishes. A refused acquire or hold
aborts and returns false, leaving the caller to retry from a later poll.
`store_poll`, `network_poll` and `apply_poll` build their operations
directly, holding one lease per entry.

`vsr_protocol_send` wraps a message in the envelope of the replica's cluster,
epoch, view and identity, and emits it as SEND with one lease. Its
completion clears the destination peer's `sending` flag (the sender's own for
PREPARE_OK); a failed SEND also rewinds `sent` and marks the heartbeat due.

### Configuration, readiness, no-ops and nonces

`vsr_protocol_configuration` copies an epoch's current and previous
memberships into the module's own arrays, finds the replica's index, updates
the status and resets every peer. A new epoch clears `proposed_boundary` and
changes the history generation. `vsr_protocol_normal` enters NORMAL: it
marks boot READY, sets `last_normal_view` to the view, finds the primary,
resets the peers' progress and re-arms the timers, sets the replica's own
`prepared` to `stable_end - 1` when it is a member, and calls
`vsr_extension_normal`. Each safe transaction in NORMAL moves that own
`prepared` with `stable_end`.

`vsr_protocol_noop` proposes a NOOP under the same conditions as a request;
`src/reads.c` uses it to commit a current-view entry. `vsr_protocol_nonce`
returns the next nonce; `vsr_protocol_ready` is invariant 9's test.

### Stop

`vsr_protocol_stop` stops the extension modules and releases every route's
leases, every cached entry and the result lease. `src/core.c` calls it
once, when it quiesces the protocol, and passes the module no event,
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
  `vsr_protocol_nonce`, `vsr_protocol_ready` and `vsr_protocol_emit`, and
  writes the frontiers,
  `hard_dirty`, `identity_pending` and `replay` directly. It owns boot from
  the RECOVER step (`vsr_extension_boot_loaded`, `_boot_missing`) and gates
  application with `vsr_extension_apply_ready`.
- **[checkpoint.md](checkpoint.md)**: publishes, trims and restores through
  `vsr_protocol_store` and `vsr_protocol_hard`, calls
  `vsr_protocol_history_changed` after a restoration, emits its own effects
  through `vsr_protocol_emit`, reads `applied_view` and the frontiers, and
  sets `log_begin`, `clients_sequence` and `checkpoint_requested`. Its
  outstanding reads bound RECLAIM.
- **[epochs.md](epochs.md)**: installs configurations through
  `vsr_protocol_configuration`, persists epoch records through
  `vsr_protocol_hard` and `vsr_protocol_store`, sends through
  `vsr_protocol_emit`, and calls `vsr_protocol_normal` when a member
  finishes installing an epoch. It receives commit notifications, vetoes
  application per entry (`vsr_extension_apply_allowed`), answers
  `vsr_epochs_ready` for CHECK_EPOCH replies, and is told of each entry into
  NORMAL.
- **`src/reads.c`**: uses `vsr_protocol_ready`, `vsr_protocol_noop` and
  `vsr_protocol_nonce`, emits its effects through `vsr_protocol_emit`, and
  is told of each entry into NORMAL (`vsr_extension_normal`).
- **The host** sees only effects: STORE, SYNC, LOAD, RECLAIM, APPLY,
  SNAPSHOT_INSTALL, SEND and REPLY, under
  [docs/vsr-api.md](../../vsr-api.md) "Indexed storage" and "Application
  operations and failures".

## Failure handling

| Condition | Outcome |
| --- | --- |
| A different entry offered for a cached op | `VSR_FAILURE_INVARIANT` |
| Metadata too large to copy into an operation | `VSR_FAILURE_INVARIANT` |
| A completion naming an unknown transaction or route | `VSR_FAILURE_INVARIANT` |
| A load completing with another status than OK, RETRY or the boot load's NOT_FOUND | `VSR_FAILURE_STORAGE` |
| A load returning another revision than requested | `VSR_FAILURE_STORAGE` |
| A client record for another client or beyond commitment; a request entry for another client or beyond `written_end` | `VSR_FAILURE_STORAGE` |
| A stored identity or start mode that does not match | `VSR_FAILURE_IDENTITY` |
| `next_sequence`, a recovered sequence, `log_end`, the nonce counter or `history_generation` at its limit | `VSR_FAILURE_EXHAUSTED` |

Transient outcomes are retried, never fenced:

- A RETRY on the boot load returns to LOAD; on a route load, the route
  returns to the state that issues it; on a log load, the next poll that
  needs the entries loads again.
- A failed SEND rewinds the peer to its acknowledged position and marks its
  heartbeat due.
- A failed RECLAIM lowers the issued floor to the last completed one, so the
  next poll issues it again.
- A refused emission, a full scoreboard slot, a missing operation slot or a
  hold refused for resources leaves the state unchanged; a later poll retries.
- An input that cannot be admitted (no free route, an unstored slot for a
  PREPARE) returns `VSR_AGAIN` before it is retained.

`src/core.c` fences failed STORE and SYNC (STORAGE), failed APPLY and
SNAPSHOT_INSTALL (APPLICATION), a LOAD that is CORRUPT, FAILED or CANCELLED
(STORAGE) and a CORRUPT RECLAIM before they reach `vsr_protocol_complete`.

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
  shared routes, payload backpressure and `batch_delay_ns`.
- `tests/integration/failures.c`: each load status and inconsistent load
  result, boot load retry, absent store and identity mismatch.
- `tests/integration/lifecycle.c`: every operation reached through protocol
  work, under STOP and failure; crashes between STORE and SYNC.
- `tests/regression/lagging_reload.c`: a log load serves its peer first.
- `tests/regression/pressure_reload.c`: pressure relief waits for an idle
  poll.
- `tests/regression/trim_resend.c`: loads stay above `readable_begin`, and a
  peer below it gets COMMIT (invariant 5).
- `tests/regression/reply_restore.c`: invariant 12.
- `tests/regression/view_change_minimum.c`: a waiting route releases its
  payload once stored.
- `tests/fuzzy/cluster.c`: seeded and fuzzed clusters under faults, with the
  memory host's convergence and storage oracles.

## Known limits

- **A dead backup stops the primary applying.** The primary announces a
  commit, and so applies it, only after sending that position to every other
  member. A backup more than one batch behind only ever receives
  PREPAREs of its next batch, whose `committed` is capped at the batch's
  end, and each failed SEND or `retry_ns` rewinds it to the same batch, so
  its `commit_sent` never reaches the commitment. With one backup unreachable
  and its SENDs completing RETRY, the primary stops applying and replying
  ([open/dead-backup-stops-apply](../open/dead-backup-stops-apply.md)).
- **Each change of commitment pauses the pipeline.** Readiness requires a
  clean, safe hard state, so after every commit advance the primary neither
  proposes nor sends until the HARD_STATE carrying it is safe, which under
  `VSR_DURABLE` includes a SYNC; a backup likewise stops acknowledging.
- **A peer may get two sends at once.** `vsr_protocol_normal` and
  `vsr_protocol_configuration` clear every peer's `sending` flag while sends
  may be outstanding
  ([open/peer-send-flag-reset](../open/peer-send-flag-reset.md)).
- **Conflicting retries are caught only while the original is at hand**: a
  route still holding its request, the cached entry, or the client's latest
  entry in the retained log. Completed records keep no body, as the contract
  allows.
- **Lookups scan.** Deciding a route scans the whole log cache and route
  table, and the client cache is searched linearly; each is bounded by its
  limit.
- **Some branches and fields are dead**: an own-install boot branch, a
  CHECKPOINT event case and fields that are never read
  ([open/protocol-unreachable-state](../open/protocol-unreachable-state.md)).
