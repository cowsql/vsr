# Requests, replies, and reads

This page belongs to the [adapter reference](vsr-api.md): the request identity an adapter keeps, how replies are produced, and how reads are admitted and answered.

A request uses a nonzero client incarnation and nonzero increasing number. At
most one request per incarnation is outstanding. Retry the same identity, type,
and body after an uncertain outcome; only its routing epoch may follow redirects.
Known duplicate results are resolved before rejecting a stale routing epoch.
Do not change a command merely because its first attempt timed out.

Reply routes and read cookies are nonzero, generation-qualified local handles.
Closed routes fail delivery and must not be reassigned to another request while
referenced. They are never stored in the replicated log. An inherited request
without a local route retains its result for a client retry. A retry of a
pending request moves its reply to the retry's route; the earlier route receives
no REPLY. With all `pending_requests` routes in use, a REQUEST or CLIENT_QUERY
returns `VSR_AGAIN` with `INPUT_BLOCKED`, unconsumed.

| Reply | Contract |
| --- | --- |
| `OK` | Request committed and completed; `EXECUTED` set; result and op valid |
| `NOT_PRIMARY` | A request off the primary, one whose uncommitted entry was discarded, or any request or query on a witness; retry using the advertised primary, if known |
| `NEW_EPOCH` | Routing epoch differs; use returned membership and retry |
| `BUSY` | Not NORMAL, an earlier request of the client pending, a reconfiguration in progress, a primary that waits for its disk or its quorum (`waiting`), or one whose view no quorum confirmed within `view_timeout_ns` before a `LIMIT` |
| `INVALID` | Same ID with another type or body, RECONFIGURE not targeting routing epoch + 1, or a future CHECK_EPOCH target |
| `LIMIT` | From the primary, once a quorum has confirmed its view: a new client beyond `CLIENT_ROOM`; also free for an adapter's own rejection |
| `STALE_REQUEST` | A newer request is known; this request will not execute again |
| `CLIENT_STATE` | Latest locally known request, with result only if `EXECUTED` |
| `CLIENT_UNKNOWN` | No local completed or retained request; queried client, number/op zero |
| `TIMEOUT` | Read deadline expired before a read fence was emitted |
| `RESTARTED` | A read's nonzero `min_op` belongs to an earlier restart not covered by the local survival report: `restart < origin` or `min_op > survived` |

Ordinary replies echo the submitted request ID. Client queries instead report
the latest locally known ID for the queried client. Read rejections use an
all-zero request ID and the cookie as the reply route. Absent results are empty
blobs with code zero; control requests also have empty successful results.
An unknown primary is `VSR_NO_REPLICA`. A malformed request returns `VSR_EINVAL`
and one over a configured limit, such as a body above `command_bytes`, returns
`VSR_ELIMIT`, both unconsumed and without a reply.

Every reply carries a view; `VSR_VIEW_RESTART(reply.view)` gives its restart
number. The [client library](../include/vsr-client.h) reports a newly learned
number in `outcome.restart` on any reply it acts on, not just `OK`. A notice
means earlier writes may be lost, not that the reply supplied a position in the
new history. The library keeps the observed position separately and orders it
by restart number before op.

`CLIENT_QUERY` is local observation and may reveal an uncommitted request that
later disappears. `CLIENT_UNKNOWN` does not prove global absence. A client that
keeps an incarnation must durably preserve its issued sequence and unresolved
command; a query alone cannot reconstruct a safe next number. A fresh incarnation
avoids number reuse but does not resolve an old command's uncertain outcome.
No client-record deletion API is provided: eviction removes a memory cache entry,
not persistent duplicate suppression.
Identity reuse with different contents violates the client contract. The core
can reject conflicts while the original entry is available; completed records
do not retain command bodies for indefinite comparison. A newer request cannot
overtake a known pending request from the same client: it receives `BUSY` until
that request resolves. Applications needing multiple outstanding commands use
independent client incarnations.

`CHECK_EPOCH` carries `struct vsr_check_epoch`, whose `epoch` is immutable across
retries. The target may equal or precede the routing epoch; a future target is
`INVALID`. Success certifies completion of handoff into the target, with epoch 0
trivially ready. The request is logged in the current epoch. Application progress
stops before a CHECK_EPOCH entry whose target handoff is unfinished; it produces
no completed client record or successful duplicate reply before readiness. Since
successive reconfigurations require the preceding handoff to complete, a target
older than the current epoch is already safe. RECONFIGURE similarly preserves
its target membership on retry; a fresh proposal must target routing epoch + 1.
The adapter also owns the availability of what it proposes: the core does not
reject a membership whose handoff can never complete (docs/protocol.md "Epoch
handoff and witnesses"). At most `f` of its members may be down, lack their state, or
be learners that aren't yet in the routing epoch ([vsr-api.md](vsr-api.md) "Initialization").

`READ` carries an applied minimum, the restart number under which the caller
saw it, and an absolute deadline or `VSR_NO_DEADLINE`. The 24-byte
`vsr_read_barrier` has a `restart` field, at most `VSR_MAX_RESTART`. Use
`VSR_VIEW_RESTART` on the reply or fence view from which `min_op` was taken
(zero in the initial history). A zero `min_op` ignores `restart`.

For both kinds of read, the core checks role and state first (`NOT_PRIMARY`
or `BUSY`). A dependency from the local restart proceeds as usual. An older
one does so only if covered by the survival report; otherwise the read gets
`RESTARTED` without waiting for application progress. A newer dependency
waits as for an unapplied position. The core checks the dependency again
before emitting the fence. See [Read barriers](protocol.md#read-barriers).
A zero deadline is already expired once time is established. Waiting reads
occupy `pending_reads`; with all in use a READ returns `VSR_AGAIN` unconsumed,
and a cookie already outstanding returns `VSR_EINVAL`.

A successful barrier emits `READ_READY`, freezing application mutation at
`fence.applied >= min_op`. Capture a snapshot or finish the read, then complete
the operation. Evaluation and delivery may continue independently on that
snapshot. No APPLY, INSTALL, or CAPTURE overlaps the fence. Once READ_READY is
emitted, its deadline no longer cancels the pin; the adapter must complete it.
Failed read delivery abandons the local route. The core produces no read value.
Fences are serialized; each READY describes the exact captured boundary, not a
promise that the live application will remain there after completion. Causal
reads provide dependency ordering only when the caller propagates committed
positions from this cluster. They do not establish cross-cluster causality.
Pass `fence.view` and `fence.applied` to `vsr_client_observe` to record the
position and detect any newly learned restart. Handle `RESTARTED` as a read
rejection, not as a request reply: tell the user the requested position may be
gone, then retry with a position from the new history or explicitly set
`min_op` to zero to read without the old dependency.
