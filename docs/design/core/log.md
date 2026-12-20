# Log, storage transactions and boot

Covers: nothing; [replication.md](replication.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/design/model.md "Storage and application state"; docs/protocol.md "Restart and persistence"; docs/vsr-api.md "Indexed storage"
Tests: `tests/integration/normal_contract.c`, `tests/integration/failures.c`, `tests/integration/lifecycle.c`, `tests/regression/lagging_reload.c`, `tests/regression/pressure_reload.c`, `tests/regression/trim_resend.c`, `tests/regression/restart_without_refill.c`, `tests/regression/primary_store_bytes.c`

## Purpose

This doc gives how the core's protocol module, `src/protocol.c`, keeps the
log and its storage:

- the log cache, its slots and the log frontiers;
- the storage transactions, and the SYNC and RECLAIM that follow them;
- the hard state written to the store;
- boot from the store.

[replication.md](replication.md) holds the module's numbered invariants, its
arena and poll, preparation and commitment, the edges, the failure handling
and what each test proves. [requests.md](requests.md) holds application and
the client requests.

## How it works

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
| working `applied` | last entry applied to the working history |

`vsr_protocol_log_put` caches an entry with a lease it retains and the
sequence it is given. Offered an entry equal to the one cached for its op,
it keeps the cached one, with that one's lease and sequence. Each
RECONFIGURE of the current epoch it caches, whether proposed, admitted,
loaded or installed, sets `proposed_boundary` to its op.
`vsr_protocol_log_clear` resets `proposed_boundary` when it drops the
boundary's op, and so does the checkpoint module when a RESTORE or a TRIM
drops the prefix that held it.

A foreign RESTORE can reset the log and commitment frontiers. During that
join, `vsr_get_status` still reports the old commitment and applied position
with the old restart number and survived position; the working frontiers
drive operations and replay.

A cached entry leaves its slot in five ways: another entry takes the slot
once this one is stored (invariant 2 of [replication.md](replication.md)),
`vsr_protocol_log_clear` drops a suffix for the transition module, the
checkpoint module drops the prefix below a restored checkpoint, eviction
releases it, or `vsr_protocol_stop` releases every slot. Eviction takes
the first stored entry it finds, one per call: the poll evicts when free
leases are within two of the reserve or available payload bytes fall below
the progress reserve, and `vsr_protocol_relieve_pressure` evicts when
`src/core.c` asks for room for a blocked input while the poll is idle. An
evicted entry returns through a log load
([decisions/log-cache-evicts-only-stored-entries](../decisions/log-cache-evicts-only-stored-entries.md)).

`vsr_protocol_load_log(first, end)` issues one LOG load of at most
`batch_entries` entries and at most `message_bytes` (or the available payload
bytes, if fewer). It refuses while another log load is outstanding, when
fewer than `command_bytes` are available, and when the range is empty,
starts below `readable_begin` or at or beyond `written_end`. It also refuses
while a foreign RESTORE awaits safe publication. It does not shorten `end`
to `written_end`, so each caller bounds it (by
`stable_end` or `stable_commit + 1`). It shortens the range at the first
entry whose slot holds a different, unstored entry, and refuses if that is
the first. Loaded entries enter the cache in order, marked with the load's
sequence, so they are evictable at once. The first entry the cache refuses
ends the result: the rest is dropped, and the range stays loadable. A
refused entry is one whose slot an unstored entry has taken in the
meantime, or one whose lease cannot be retained.

### Storage transactions

The module submits every STORE in the core, through two paths:

- `store_poll` writes the normal case's own changes, at most one of each, in
  one transaction: IDENTITY while `identity_pending` is set (a store being
  created), APPEND of cached entries from `written_end`, up to
  `batch_entries` entries and `message_bytes` of command payload, CLIENTS
  for the last application batch, and HARD_STATE while `hard_dirty` or
  `identity_pending` is set. It issues once any of these is pending; the
  entries an APPEND leaves go in the next.
  An APPEND alone waits until `append_at` while it would take every cached
  proposal and they are fewer than `batch_entries`: proposals that fill a
  batch, or whose payload no longer fits in `message_bytes`, go at once.
  A proposal arms `append_at` with `batch_delay_ns` (when nonzero) when it
  starts a new batch, and it clears once every cached proposal has its
  APPEND. The APPEND stops at the first entry whose lease cannot be held;
  if that is the first, nothing is issued. It makes no progress either while the next
  sequence's scoreboard slot is held or no operation is free.
- `vsr_protocol_store` submits a transaction another module builds: the
  checkpoint module's PUBLISH_CHECKPOINT, RESTORE_CHECKPOINT, TRIM and
  HARD_STATE; the transition module's TRUNCATE, APPEND and HARD_STATE; the
  epochs module's HARD_STATE. The caller states the log end, commitment and
  client-record frontier the transaction leaves. A TRIM or RESTORE change
  also records the retained log begin and whether it replaces the client
  base. It keeps a HARD_STATE it carries as the last one issued, and leaves
  `hard_dirty` and `hard_sequence` alone: the caller sets them itself.

Both record a scoreboard entry: sequence, `append_end`, committed position,
`clients_through`, retained begin, the restore flag and whether the
transaction must be durable even in replicated mode. A STORE completion
marks it complete; `advance_transactions` then moves `stored_sequence` over
the completed prefix, raising `readable_begin` and the stored client
frontier (`clients_stored`, with `clients_sequence`) from each transaction,
and moves the safe
sequence. Each safe transaction sets `stable_end` to its `append_end`, raises
`stable_commit` to its commitment and frees its scoreboard slot. Every
transaction therefore states the log end it leaves, including one that
appends nothing. A `store_poll` transaction without HARD_STATE records
commitment 0, which raises nothing.

A foreign RESTORE is the exception to the increasing position frontiers.
On issue, `vsr_protocol_rebase_begin` records its sequence, freezes the live
status tuple, sets the issued end and desired commitment, and invalidates
the old client caches. At the readable frontier that transaction replaces
`readable_begin` even if it is lower. At the safe frontier it resets
`stable_commit`, `notified_commit` and `clients_stored` to the base. The
checkpoint module reconciles `log_begin` and the log cache before reading
resumes. Full replicas then INSTALL and replay; these working frontiers are
reported as the new history only once its installation record is safe.

`sync_poll` keeps at most one SYNC outstanding. It targets the highest
issued sequence under `VSR_DURABLE`, and the latest transaction marked for
flush under `VSR_REPLICATED`. In the latter mode, `advance_transactions`
advances the safe prefix through readable transactions, stopping before a
marked one until `durable_sequence` reaches it. Later STORE completions
cannot pass that fence, even if they advance `stored_sequence`.

`reclaim_poll` issues RECLAIM up to the lowest of: the durable sequence in
durable mode or the stored sequence in replicated mode, the
lowest sequence the extension modules still read
(`vsr_extension_min_sequence`), and the sequence named by any outstanding
LOAD (other than RECOVERY) or SNAPSHOT_CAPTURE. It issues only when that
floor rises, one at a time.

### Hard state

`vsr_protocol_hard` builds the record from protocol state and status: view,
`last_normal_view`, `desired_commit`, the configuration, the role,
`promised`, `survived`, `origin`, `partial`, the reason a recovery is owed
(`vsr_transition_recovery_owed`), and a state mapped from the replica's
state (VIEW_CHANGE; RECOVERING for RECOVERING and WARMING; TRANSITIONING;
RETIRED; NORMAL otherwise). Every hard state is built there, whichever
module stores it. Some changes are stored first
and reach the status only once they are safe, and a record built from the status
alone would undo them. So the modules that issue them add them to each record
until then: `vsr_transition_issued` a transfer's NORMAL and the end of a quorum
recovery, `vsr_epochs_issued` the phase of an epoch, with the role or the state
that comes with it, and `vsr_checkpoint_issued` the role of an in-flight
foreign RESTORE
([decisions/hard-state-continues-the-last](../decisions/hard-state-continues-the-last.md)).
Any module
that changes one of these sets `hard_dirty`; `store_poll` writes the record,
clamping its commitment to the log the same transaction leaves appended, and
records the transaction as `hard_sequence`. `hard_dirty` stays set while the
written commitment is below `desired_commit`.

`hard_issued` is a copy of the last record issued, whichever path issued it, or
of the one the boot recovered. Under `VSR_REPLICATED`, `hard_issue` compares
each newly issued record with this copy. It marks the transaction for flush
if the new record is the first with its non-genesis epoch's boundary
committed, enters INSTALLED, raises `promised`, or raises the restart number
of `last_normal_view` (decisions/few-records-are-flushed). A later-number
join raises the restart number of `last_normal_view` at installation. The
restart round that would raise `promised` and allocate the new number does
not run.

If the clamped record says the same as `hard_issued`, including its restart
fields and recovery debt, `store_poll` leaves HARD_STATE out and issues no
STORE if nothing else is pending. `hard_dirty` clears as if it had been
written, and `hard_sequence` still names the STORE that carries it. The one exception is a pending
IDENTITY, which always goes with a hard state
([decisions/unchanged-hard-state-not-stored](../decisions/unchanged-hard-state-not-stored.md)).
Readiness (invariant 9 of
[replication.md](replication.md)) requires the record clean and
`hard_sequence` safe, so each change of view, role, epoch or commitment
pauses normal sends and proposals until its HARD_STATE is safe.

### Boot

The module's boot machine runs before any normal work:

| Step | Effect |
| --- | --- |
| LOAD | issue LOAD RECOVERY of `manifest_bytes` |
| LOADING | on RETRY, back to LOAD; on NOT_FOUND, CREATE under `VSR_START_NEW`, RECOVER otherwise (`vsr_extension_boot_missing`); on success, restore the frontiers and RECOVER |
| CREATE | the first STORE carries IDENTITY and HARD_STATE; then PERSIST |
| PERSIST | once that HARD_STATE is safe: INSTALL, or NORMAL for a witness |
| INSTALL | issue SNAPSHOT_INSTALL, setting `application_busy`; INSTALLING until it completes |
| RECOVER | the transition module drives the replica |

A loaded store must match the options' cluster, replica and durability and
be opened with `VSR_START_RECOVER`, or the replica fences with
`VSR_FAILURE_IDENTITY`; a load that ends REFUSED fences it so before it
gets here (`completion_failure`). Its hard state restores view, role, configuration
(which resets the peers), commitment, `last_normal_view` and the four
restart fields (`promised`, `survived`, `origin`, `partial`); its sequence
restores every sequence frontier, including `hard_sequence`; its
`clients_through`, up to the recovered commitment, restores `clients_stored`
([decisions/replay-keeps-stored-results](../decisions/replay-keeps-stored-results.md));
and its log bounds restore `log_begin` and `readable_begin`, and `log_end`,
`written_end` and `stable_end`. The machine then stays in RECOVER, and
`vsr_extension_boot_loaded` hands the replica to the transition module, which
restores, replays and enters a state. While the transition module sets
`replay`, and then through `replay_through`, application runs although boot is not
READY, and each APPLY carries the replay flag. `boot_complete` also has a branch
that installs the application and replays itself, taken when
`vsr_extension_boot_loaded` returns false; it never does
([open/protocol-unreachable-state](../open/protocol-unreachable-state.md)).
An INSTALL completion clears `application_busy` and enters NORMAL; its case
for that branch's replay is unreachable too.
