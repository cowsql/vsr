# Log and checkpoint transfer

This page belongs to the [adapter reference](vsr-api.md): how an adapter fetches log entries and checkpoints from other members and installs them.

A log offer identifies the source incarnation and exact store sequence, view,
last normal view, committed position, retained range, restart report (`survived`
and `origin`), `partial` flag, epoch, and optional checkpoint. In ordinary
transfer messages `message.number` is the offered last op (`log_end - 1`),
never the end of the included entry chunk. A bounded portion may accompany
the offer. A RESTART_ANSWER instead has `message.number = 0` and may offer a
log state without entries; a partial offer in that answer must end at
`committed + 1`. An INSTALLED replica in quorum recovery may make a partial
transfer offer for epoch installation only: its commitment is the boundary,
its `log_end` is `committed + 1`, and its last normal view is the epoch's
initial view. Complete offers use the store's retained log end.
The incarnation qualifies the revision, including when a store is reopened with
the same sequence numbers. Revision zero is reserved for discovery requests.

GET_STATE with zero revision and `first=end=0` discovers a current offer. Its
response has `first=next=0`. Range GET_STATE or GET_LOG names an exact revision
and `[first,end)` with positive entry/byte limits; GET_LOG is used for the log
chosen by view change. A successful chunk echoes the nonce and first, contains
exactly `[first,next)`, and advances toward the requested end. Metadata remains
fixed for that revision even if the sender's current envelope view advances.
All responses are checked against the outstanding request and protocol context.
`max_bytes` bounds every blob in the response, including its checkpoint manifest,
and `max_entries` bounds its entry array. Every fetch reserves at least
`command_bytes + manifest_bytes` and at most `message_bytes`. A range fetch
asks for as many entries as `batch_entries` and the requester's free payload
budget allow, so a transfer moves a batch per round trip; a chunk the requester
can no longer admit when it arrives is refetched, smaller, on its retry timer.
A nonempty range
must return at least one entry on success; an empty range returns `next=first=end`. Discovery
has no entries. STATE_UNAVAILABLE also obeys the byte limit. Responding to a
fetch does not mutate the source store. A partial boundary offer describes
only the prefix it is willing to serve from the named revision.

Unknown/expired revisions or unavailable ranges produce STATE_UNAVAILABLE with
the echoed nonce and first, `next=first`, and a current offer without chunk data.
The receiver revalidates that offer. `transfers` bounds retained offers;
`transfer_timeout_ns` expires idle offers. When capacity is needed for a newer
fenced revision, the unreferenced offer that expires first (the least recently
made or renewed) may be evicted earlier; requests for it receive
STATE_UNAVAILABLE and must revalidate. Active loads/sends retain their pins
until completion even if the offer expires. A valid range request renews its
retention. Discovery offers may include a checkpoint instead of older log data.

CAPTURE supplies a checkpoint template containing the exact op, view, and epoch,
and a readable store sequence with the matching completed client table. Return
the same logical boundary with a fresh snapshot ID and local manifest. Capture
must freeze both application state and that indexed client revision; it must not
read a moving current table. The core issues it only when client records through
that boundary are stored, and none past it. APPLY and INSTALL cannot overlap
capture. A CAPTURE or FETCH result whose op, view or epoch differs from the
task's checkpoint, a FETCH result with another ID, or a CAPTURE ID the core
already holds for another snapshot is consumed and fences
`VSR_FAILURE_SNAPSHOT`. In `vsr_snapshot_task`, `op` is the checkpoint's op,
`sequence` is the client revision on CAPTURE, one with this base on INSTALL, the
revision from which the store no longer needs the snapshot on DROP and 0
otherwise, `peer` is the FETCH source and 0 otherwise, and only FETCH sets
`basis`. Completion releases the mutation fence; later copying/flushing is free
to proceed concurrently.

FETCH names a peer, target checkpoint, and optional locally retained basis.
The adapter handles bulk transport, validation, and differential materialization
outside `step`. Success returns the same snapshot identity and logical contents,
fully readable locally; its local manifest may differ. The source adapter pins
authorized objects for active readers. An unavailable object causes rediscovery.
A witness cannot serve a full snapshot; the core chooses a full source.

Epoch descriptors retain the current and immediate previous membership plus the
committed transition boundary. Their phase is the owner's local progress, not
evidence that the receiver has caught up. How a handoff completes, for members
and learners, and what a demoted full member keeps until then, is in
docs/protocol.md "Epoch handoff and witnesses". The epoch metadata remains
after handoff so a restart can recover the configuration and removal boundary.

The order is SNAPSHOT_SYNC, STORE publication/restoration, then dependent
trimming or participation once the store revision is safe. That requires
SYNC in durable mode or when the replicated-mode safe prefix is blocked by
a handoff flush. Delete a
dropped snapshot only once the DROP's `sequence` is on media: an earlier
revision that a crash brings back may still name it. A host whose disk is full
or fails for now completes SNAPSHOT_SYNC with `VSR_IO_RETRY`: that snapshot is
never published, restored or synced again, since an fsync after a failed one
proves nothing about what the failed one lost. If this run captured or
transferred it, no revision names it, and its DROP need not wait. PUBLISH does
not rewind the running application or client table. RESTORE selects the indexed
base; INSTALL then establishes the application boundary before suffix replay.
At boot, or when a recovery goes back to the base that the store has, INSTALL comes
alone, and the client records above that base stay.
A failed INSTALL cannot be reported as partial success. Successful CAPTURE/FETCH
objects remain available until DROP or STOPPED, including when a subsequent
transition makes their original purpose obsolete. References from retained store
revisions and independent adapter readers can keep objects alive beyond either.
A successful RECOVERY load on a materialized full replica acquires a local hold
on its recovered checkpoint. Local core holds are keyed by snapshot ID: repeated
successful FETCH of the same ID shares one hold and requires one eventual DROP, not a DROP for each FETCH.
The core does not FETCH an ID while its DROP is in flight. After a completed
DROP, a subsequent FETCH can establish a new hold. An adapter cleans up private
partial CAPTURE/FETCH objects after failure. Corruption reported by any snapshot
operation fences the instance with `VSR_FAILURE_SNAPSHOT`.

CHECKPOINT events and `checkpoint_interval` are coalescible scheduling hints,
not completion promises. They capture only in NORMAL and only eligible applied progress, and may
be deferred while replay, transfer, or another application fence is active, or
while retained inputs leave less than the capture baseline; deferral releases
only applied cache entries whose release restores that baseline and never
blocks a transition.
A full replica also captures without a hint, in any state, when a full member asks
for its history and its newest checkpoint is older than the epoch's boundary: once
for an epoch at most, and deferred for the same baseline.
Witnesses ignore local capture hints. Observe `checkpoint_op` to track published
coverage; snapshot capture alone does not advance it.

For witnesses, a published checkpoint is a remote recovery anchor only; no local
application image or completed-client table is implied. Such anchors are
rediscovered from full replicas when needed; witnesses do not issue CAPTURE,
SNAPSHOT_SYNC, or INSTALL for them. When a witness may publish, install or trim
against one, and what its promotion needs first, is in docs/protocol.md "Epoch
handoff and witnesses". DROP releases only locally owned snapshot objects after
adapter readers drain, never another replica's anchor.
