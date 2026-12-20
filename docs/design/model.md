# Model

Covers: no file. Every area doc relies on these rules.
Contract: `include/vsr.h`; docs/protocol.md; docs/vsr-api.md
Tests: `tests/fuzzy/scenario.c`, `tests/fuzzy/cluster.c`

VSR separates a deterministic replication state machine from its environment.
The core decides which actions are safe and necessary; the host executes those
actions and reports their outcomes. This doc gives the failure model the core
assumes and the guarantees it keeps. [testing.md](testing.md) says how they
are tested.

The public types are in [include/vsr.h](../../include/vsr.h). The
[protocol contract](../protocol.md) gives the quorum and message rules, and
how they interact with recovery, membership changes and witness retention.
The [adapter reference](../vsr-api.md) gives the rules for driving an
instance.

The protocol foundation is Liskov and Cowling's
[Viewstamped Replication Revisited](https://pages.cs.wisc.edu/~remzi/Classes/739/Papers/vr-revisited.pdf).
Logical storage transactions, explicit ownership, bounded scheduling, and fresh
quorum read barriers are library contracts.

## Deliberate additions to the paper

- **Votes confirmed in rounds.** A vote sent before a crash can arrive after
  the sender has recovered and voted in a lower view. The new primary first
  collects a quorum of calls, then challenges the callers to confirm their
  votes in those same runs. This rules out a quorum assembled from votes of
  runs that never overlapped (`decisions/votes-confirmed-in-rounds`).
- **Quorum reads instead of leases.** For a linearizable read the primary gets
  fresh confirmation from a quorum after admitting the read. It can establish
  its authority without assuming bounded clock skew or relying on a lease.
- **Views called by a quorum.** A member may call for a new view on timeout.
  It won't time out *that round* into another view until a quorum has called
  for it. An isolated member can't run up view numbers on its own and then
  displace a healthy primary (`decisions/view-called-by-quorum`).
- **Witnesses.** A witness votes without an application snapshot. It needs
  checkpoint coverage from `f + 1` full members before trimming, so a copy
  survives `f` failures. On recovery it needs evidence of the prefix from
  `f + 1` full members including the primary, not a new round of checkpoint
  advertisements that could wait on the witness itself. Promotion requires a
  checkpoint reaching its retained log, so replay has no gap.
- **Storage limits.** Admission is bounded by backed log space. Space reserved
  to finish accepted work and publish checkpoints lets the store reclaim log
  slots; moving a pinned tail preserves entries already acknowledged. A full
  disk delays progress instead of weakening the storage requirement for a vote.

## Assumptions

Replicas fail by crashing. Messages can be delayed, lost, duplicated, or
reordered. Adapters authenticate peers, reject malformed encodings, preserve
message contents, and enforce administrative authorization. The io_uring
host's `TRUSTED` link mode authenticates nothing: a peer asserts its node
identity and frames carry only a CRC32C, so the network must provide
authentication. Its `EXTERNAL` mode runs the caller's own handshake, and its
node authorization table is the administrative authorization. Byzantine
replicas and storage that falsely acknowledges durability are outside the
model. A backup that receives a prepared entry differing from the one it holds
at the same position fences itself.

Commands and their results are deterministic from the same initial application
state. Time, randomness, and other nondeterministic choices enter as command
data. Timeouts affect progress, not safety. Progress requires an available
quorum, an eligible full replica, communication and execution delays eventually
within the configured timeouts, and continued service of time events and external
operations. At most `f` members may have lost unrecovered safety state; successive
restarts do not reset that failure budget. A member whose damaged log was set
aside has lost it. Known liveness defects have open
records in `docs/design/open/`.

A configuration has `n >= 2f + 1` members and quorum size `n - f`. At least
`f + 1` are full replicas; witnesses never lead or execute commands. Membership
is sorted by strictly increasing, nonzero, stable ID and holds at most
`VSR_MAX_MEMBERS` entries. View `v` selects full replica `v % full_count` in that
order. Views restart at zero in each epoch; operation positions start at one
and never reset. A one-member, zero-fault configuration is valid and tolerates
no failure.

## Deterministic execution

One owner serializes every call on an instance, including observation. The core
has no threads, atomics, callbacks, I/O, clock reads, random source, or allocator.
Configuration, event contents and order, step boundaries, and output capacities
fully determine logical outputs. Pointer addresses and physical encodings are
not part of replay equivalence. Instances share no mutable core state.

Time enters only as `TIME` events in one monotonic nanosecond domain. A `TIME`
earlier than one already accepted is rejected with `VSR_EINVAL`. Until the
first `TIME`, the core arms no timer and reports no deadline.

Work is bounded by configured limits and a per-call transition budget
(`work_per_step`). A step consumes an exact input prefix, emits bounded output,
and reports whether to drain, wait for resources, or wake at a deadline. An
invalid event is not consumed and ends the step with an error at its position;
operations emitted before it stand. Different batching boundaries may change
scheduling and grouping while preserving protocol guarantees.

## Replication and recovery

A replica acknowledges only a contiguous prepared prefix. A primary commits
only after the required quorum has prepared that prefix in the current epoch
and view. Full replicas execute committed entries in order; commitment,
application, readable storage, and durable storage are separate progress values.
Every quorum counts distinct members of one configuration. The local replica
counts only after satisfying the same state and persistence requirements as a
remote voter: an entry counts as prepared once the transaction holding it is
readable under `VSR_REPLICATED`, and once it is synchronized under
`VSR_DURABLE`. A commit number takes effect, and appears in
`vsr_status.committed`, only once the hard state recording it meets the same
requirement. Witnesses vote but never supply application results.

View change selects a log by its last normal view, then its last operation,
then the lower replica ID, and preserves the greatest known committed prefix.
Bounded log offers are metadata about complete histories: missing ranges must
be fetched before the selected state can be used. An offer left idle for
`transfer_timeout_ns` is released; a fetch naming an offer its server no longer
retains is answered `STATE_UNAVAILABLE`, and the requester starts its
selection again rather than substitute unrelated current data. Committed
entries cannot be truncated or overwritten: a transfer that meets a committed
entry differing from its own fences the replica. A divergent uncommitted
suffix is replaced in one truncate-and-append transaction, and a request whose
proposal it discards is answered `NOT_PRIMARY`.

Durability policy is fixed for the cluster:

| Policy | Before relying on local safety state | After restart |
| --- | --- | --- |
| `VSR_DURABLE` | Store and synchronize the necessary state | Recover a complete durable prefix, rebuild application state, and resume the recorded protocol state |
| `VSR_REPLICATED` | Keep state in the readable logical store; the core issues no `SYNC` | Obtain fresh recovery responses from a quorum of other replicas, including the primary of the highest reported view |

Every replica must use the same policy. The core checks only that a recovered
store was written under the policy, cluster, and replica it starts with; a
mismatch fails the replica with `VSR_FAILURE_IDENTITY`. A `VSR_DURABLE` restart
whose store records an unfinished quorum recovery resumes that recovery.

A recovering replica contributes no vote to its own recovery: it needs
responses from `n - f` other members. Missing durable storage under
`VSR_START_RECOVER` also requires quorum recovery, and the replica stays
nonvoting until that recovery completes, also when it first has to wait for a
group that names it. The io_uring host reports a damaged log as missing once
it has set the log aside ([io/store-open.md](io/store-open.md)); storage that
reports corruption to the core fences the replica.
Neither case authorizes creation of a new cluster: `VSR_START_NEW` and
`VSR_START_JOIN` require an empty store and fail with `VSR_FAILURE_IDENTITY`
on an existing one. Replicated mode cannot recover from loss of all
sufficiently recent copies. A zero-fault configuration has no spare replica
with which to complete quorum recovery after state loss: such a member stays
`RECOVERING` in its own epoch.

## Storage and application state

The adapter maintains immutable logical revisions of an indexed store. Atomic
transactions of one to `VSR_MAX_STORE_CHANGES` changes append or replace
suffixes, update client records and protocol metadata, publish or restore
checkpoint references, trim a prefix, and record the store identity once.
Transaction sequences are local storage identities, independent of consensus
positions. Recovery exposes a complete transaction prefix, including the
immutable cluster, replica, and durability identity.

Writes can be pipelined and physical completions reordered. A synchronization
operation certifies a durable transaction prefix. The core advances dependent
protocol work only after the relevant completions and durability barriers.
Revision retention, logical log trimming, and physical snapshot deletion have
separate lifetimes.

A full checkpoint binds application state, completed client records, and epoch
metadata to one operation boundary. Only a full replica captures one: a normal
one on a `CHECKPOINT` hint or every `checkpoint_interval` applied operations, and
one in any state when its store has no room for another entry, or when a full member
asks for its history and its newest checkpoint is older than the epoch's boundary
(decisions/promoted-witness-waits-for-checkpoint). A capture
that meets too few free resources is deferred until they return, and a failed
capture is retried after `retry_ns`. Capture briefly fences application
mutation; copying, transfer, and persistence proceed asynchronously afterwards.
A checkpoint is published or restored only after its contents are complete and
`SNAPSHOT_SYNC` has succeeded, under both policies. The log prefix it covers is
trimmed only after the publishing transaction is readable under
`VSR_REPLICATED`, or synchronized under `VSR_DURABLE`. The snapshot it replaces
is deleted only once that transaction is on media, under both policies: until
then a crash can bring back the older revision that names it.
Installing a checkpoint selects a matching store base without weakening current
view or epoch fences, then restores the application and replays its suffix.
Restoration retains validated suffix entries by reference, so transaction size
does not grow with history. Missing entries arrive in bounded subsequent batches.

Replay executes every committed entry after the checkpoint, including requests
whose result records survived the crash. Duplicate suppression must not skip
application reconstruction. External side effects require application-level
transactions or idempotency; replication alone cannot atomically update an
unrelated external system.

## Membership and state availability

Reconfiguration is the final logged request of its epoch. Once proposed, it
blocks later old-epoch proposals, which are answered `BUSY`, until resolved,
including after view change. The old group commits the boundary; the new group
obtains that history before participating. Only one handoff is active.
Nonvoting warm-up (`VSR_START_JOIN`) reduces the transfer required at the
boundary. A witness promoted to full must first reconstruct application and
client state.

A reconfiguration reply acknowledges the boundary, not permission to stop old
donors. `CHECK_EPOCH` is a logged request whose target epoch is at most its
routing epoch; its reply waits for handoff readiness into that target. A target
of zero, or of an epoch before the current one, is ready at once. Readiness
requires a new-group quorum and at least `f + 1` new full members with
recoverable state through the boundary, or a later boundary committed in the
new epoch. Removed replicas serve transfer until this condition holds, then
become `RETIRED`. One that learns of its removal only from a still later epoch
retires at once, since that handoff is over. With witnesses, this conservative retention rule can delay
retirement while a full member is unavailable, even when normal commands can
commit.
`CHECK_EPOCH` has an immutable target independent of its routing epoch. Its
successful result cannot be executed, cached, or replied to before that handoff
is safe. A committed `CHECK_EPOCH` that is not ready holds the application of
itself and of every later entry on that replica until it is. Another
reconfiguration is admitted only after the current handoff is complete; until
then it is answered `BUSY`. Demoted full members retain their donor state until
then; voting and primary eligibility follow the new membership immediately on
entering its epoch.

Full replicas retain a checkpoint plus its subsequent log. Witnesses can trim a
prefix only after at least `f + 1` full members in the responsible configuration
advertise retained checkpoints covering it. Advertisements are retention
promises: a checkpoint may be replaced by a later recoverable checkpoint, but
coverage cannot be withdrawn before safe handoff. Witnesses retain remote
checkpoint anchors as protocol metadata and never advertise ownership of
application snapshots. Recoverability must survive the configured failures
before any trim, deletion, demotion, or donor retirement.

## Client and read semantics

Each client incarnation has one outstanding request and monotonically increasing
request numbers. Retries preserve identity, type, and body. Completed records
and the retained-request index suppress duplicates across cache eviction,
restart, and reconfiguration. Only the latest completed result per client must
be retained, but it is retained for every incarnation ever seen: nothing
retires one
([open/core-retire-client-incarnation](open/core-retire-client-incarnation.md)).
A host therefore tells the core how many more its store takes, and the primary
answers `LIMIT` to a new incarnation beyond that. The io_uring host counts
against a deployment-wide `max_clients`.

The primary answers a retry of the latest completed request with its cached
result, and attaches a retry of a pending one to it. Older requests receive a
stale response and never execute again. A newer request while one is pending
is answered `BUSY`, and a retry whose contents differ from the known original
`INVALID`. A request to a witness, a backup, or a replica outside normal
operation is answered `NOT_PRIMARY` or `BUSY`; one whose routing epoch is not
the replica's current epoch is answered `NEW_EPOCH`. Local client queries
describe local knowledge; they cannot safely allocate a replacement request
number after a client loses its own sequence state.

An unlogged linearizable read requires a normal primary that has committed a
current-view entry after its inherited log. An existing command can establish
this fence; otherwise the core proposes a no-op. After admitting the read, it obtains
fresh quorum confirmation tied to a nonce, epoch, view, and commit floor. It
waits for that floor and the requested minimum to be applied, then fences
application mutation while the host captures a read snapshot. There are no
clock leases. A view or epoch change rejects every read not yet fenced with
`BUSY`, `NOT_PRIMARY`, or `NEW_EPOCH`, and a read whose deadline passes first
is answered `TIMEOUT`.

A causal read can use a normal full backup and guarantees only its requested
applied minimum within this cluster. A witness, or a backup asked for a
linearizable read, answers `NOT_PRIMARY`. Clients carry operation positions
from completed writes and read fences to preserve their dependencies. Reads
that mutate application state must be logged commands.

## Memory, scheduling, and failure

The caller supplies one fixed arena. Metadata uses contiguous arrays and slab
indices, with frequently accessed state separate from transfer and checkpoint
state. Hot array bases are aligned to `cache_line_bytes` (64 when zero); small
descriptors are not padded to a cache line. The core may copy small metadata
but does not flatten payloads or retain the entire history in memory.

Immutable input leases and operation pins make buffer lifetime explicit.
Persisted data can leave the caches and return through bounded indexed loads.
Large payloads stay in adapter-owned pools and may back several concurrent sends
and stores. Payload quotas count logical bytes; adapters also bound actual
allocations, registered buffers, transport queues, and disk usage.

Admission reserves resources for issued operations' bounded completions, lease
release, and shutdown. Input that lacks resources is left unconsumed with
`VSR_AGAIN` and `INPUT_BLOCKED`; input that can never fit is refused with
`VSR_ELIMIT`. Slow peers coalesce retry intent instead of growing unbounded
queues. Storage and application batches share work without imposing a flush
per entry; intentional batching delay is bounded by `batch_delay_ns`. No
accepted work is silently lost to resource exhaustion.

A replica fences participation, enters `FAILED`, and latches its first failure
in `vsr_status.failure`:

- `VSR_FAILURE_STORAGE` on any unsuccessful `STORE` or `SYNC` completion,
  including `RETRY` and `CANCELLED`, and on a `LOAD` that reports corruption,
  `FAILED`, `CANCELLED`, or an unexpected absence;
- `VSR_FAILURE_APPLICATION` on any unsuccessful `APPLY` or `SNAPSHOT_INSTALL`,
  or an `APPLY` result that does not match its batch;
- `VSR_FAILURE_SNAPSHOT` on any unsuccessful `SNAPSHOT_SYNC` but `RETRY`, a
  `CORRUPT` snapshot completion, or a snapshot that does not match its
  request;
- `VSR_FAILURE_IDENTITY`, `VSR_FAILURE_EXHAUSTED`, and
  `VSR_FAILURE_INVARIANT` for a mismatched store, an exhausted counter, and
  inconsistent protocol state.

Other failures are retried or abandoned: a failed `SEND` retries protocol work,
a failed `REPLY` or `READ_READY` abandons that route, a failed `CAPTURE` is
retried, a failed `FETCH` restarts discovery, and a `SNAPSHOT_SYNC` that ends
`RETRY` costs its snapshot, which is dropped and taken again. A `FAILED` replica consumes
well-formed events without admitting work. STOP disables protocol activity and
drains ownership; it does not promise commitment or persistence of pending
requests. No instance memory is reclaimed before outstanding accesses end:
`vsr_deinit` returns `VSR_EBUSY` until the replica is `STOPPED` with no
outstanding operations or leases.

Validation requires deterministic network fault simulation, crash injection at
transaction and checkpoint boundaries, and exhaustive ownership accounting under
small arenas and saturated queues. Safety cases include stale read probes,
recovery during view change, disjoint membership handoff, and witness promotion.
Allocation, copying, cache behavior, throughput, and latency require measurement;
public structure sizes alone are not performance evidence. The validation matrix
also requires maximum-size commands and results under completion backpressure,
checkpoint restore with a suffix larger than one transaction, duplicate
`CHECK_EPOCH` requests across redirects, and demotion during disjoint handoff.
[testing.md](testing.md) maps each obligation to its
tests. Maximum-size results
([open/test-maximum-size-results](open/test-maximum-size-results.md)),
demotion inside a disjoint handoff
([open/test-demotion-in-disjoint-handoff](open/test-demotion-in-disjoint-handoff.md)),
and measurement ([open/test-core-measurement](open/test-core-measurement.md))
are covered only in part.
