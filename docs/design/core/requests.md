# Application and client requests

Covers: nothing; [replication.md](replication.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/design/model.md "Client and read semantics"; docs/vsr-api.md "Requests, replies, and reads"
Tests: `tests/integration/clients.c`, `tests/integration/room.c`, `tests/integration/replication.c`, `tests/regression/reply_restore.c`, `tests/regression/restore_client_load.c`, `tests/regression/view_change_minimum.c`, `tests/regression/restart_without_refill.c`, `tests/regression/matching_retry_after_eviction.c`, `tests/regression/covered_request_route.c`, `tests/regression/limit_from_deposed_primary.c`

## Purpose

This doc gives how the core's protocol module, `src/protocol.c`, executes
committed entries and answers clients:

- application of committed entries and storage of their results;
- the client request routes, the client cache and replies.

[replication.md](replication.md) holds the module's numbered invariants, its
arena and poll, preparation and commitment, the edges, the failure handling
and what each test proves. [log.md](log.md) holds the log cache and
frontiers, the storage transactions, the hard state and boot.

## How it works

### Application and results

`apply_poll` collects consecutive cached committed entries from
`applied + 1`, up to `batch_entries` and to as many as the available payload
bytes can hold results of `result_bytes`, stopping at the first entry the
extension modules do not allow (`vsr_extension_apply_allowed`). A missing
first entry is loaded first, up to `stable_commit + 1`. Nothing is applied
while `application_busy` or `results_pending` is set, and while a
transition forbids application (`vsr_extension_apply_ready`) nothing is
loaded or applied either. The APPLY reserves the batch's result bytes only.
It carries the replay flag while `replay` is set and for every entry up to
`replay_through`, the commitment that the last restart or transfer ended with: one
in a handoff ends before it has applied all of that, and the replica may have
applied the rest before. Those entries are applied in any state, and share no
batch with later ones.

The APPLY completion clears `application_busy`, records one client record
per non-no-op entry, updates the client cache, sets `applied` and
`applied_view` (the last entry's view) and marks the results pending. The
next
`store_poll` transaction carries them as a CLIENTS change, with
`clients_through` set to the batch's last op. A batch whose records are all in
the store already is never pending: `clients_stored` moves to its last op at
once. That is one of only no-ops, which has none, and one that a replay runs
again (decisions/replay-keeps-stored-results). A batch that the stored records
cover in part is stored whole. The next APPLY waits until the
results' transaction is stored, and routes waiting on those entries move on
once `clients_stored` reaches them.

### Client routes

A REQUEST or CLIENT_QUERY takes a route among `pending_requests`
(`request_event`). A new attempt of a request already routed shares its route,
which then replies on the newest route handle; one with different contents
gets INVALID on a route of its own. Contents are compared only while the
route still holds its request or its proposal is cached; otherwise the
attempt shares the route. A request from a client with a different request
pending (on a route not yet replying) gets BUSY if newer, STALE_REQUEST if
older. A witness answers NOT_PRIMARY to everything, a backup to requests,
and a replica not in NORMAL answers BUSY, as does a NORMAL primary to a
request while it waits for its disk or its quorum ([replication.md](replication.md)
"Standing aside"). With no free route the event is
`VSR_AGAIN`. A route keeps loading and deciding after the replica leaves
NORMAL, except that it issues no load during a restoration (below).

A route then moves through these states:

| State | Work |
| --- | --- |
| CLIENT | load the client's completed record (CLIENT load) |
| REQUEST | load the client's latest retained entry (REQUEST load); skipped for a request whose completed record already reaches it |
| DECIDE | merge the loads with the cache and in-flight proposals, then reply, wait or propose |
| WAIT | proposed or known pending; wait until `clients_stored` reaches its op, then reload; BUSY while the primary waits for its disk or its quorum |
| REPLY | emit the reply and free the route |

A CLIENT load keeps the record's result (its lease) only for a query or for
the route's own request. A RETRY sends the route back to the state that
issued the load. A REQUEST load returning the route's own request with
different contents replies INVALID while the route holds its request.

During a later-number join, routes cannot answer from the old completed
table or from staged replay. Pending routes that are not loading release
those results and reply BUSY; a finishing load is revalidated rather than
used to execute a request or return its result.

While an ordinary RESTORE is emitted but not yet safe (`restore_pending`), no route
issues a CLIENT or REQUEST load, and a route in REPLY holds an executed
reply. The restored client base is readable once the RESTORE is stored, but
its records may lie above the commitment until the RESTORE is safe. Its
publication then starts every loading or deciding route and every held
executed reply again from CLIENT
([decisions/executed-reply-redecided-after-restore](../decisions/executed-reply-redecided-after-restore.md)).

`decide_route` merges the loaded records with the log cache, other waiting
routes and the client cache into the client's latest known request. A
stored completed record in the client cache (`completed_op <=
clients_stored`) newer than the loaded one sends the route back to reload. A
query then replies CLIENT_UNKNOWN if no request is known, else CLIENT_STATE
with the latest request, EXECUTED when that one is the completed one. A
request is answered under the
contract's reply table ([docs/vsr-api.md](../../vsr-api.md) "Requests,
replies, and reads"), checked in this order:

1. a completed match replies OK and EXECUTED; a CHECK_EPOCH match first
   waits for `vsr_epochs_ready`;
2. a newer known or completed request replies STALE_REQUEST;
3. a known pending match waits, or replies INVALID if its contents differ,
   or BUSY while the primary waits for its disk or its quorum;
4. a known request newer than the completed one replies BUSY;
5. the epoch and primary checks; then NOT_PRIMARY if the route gave up its
   request; then the RECONFIGURE target, boundary and CHECK_EPOCH target
   checks;
6. BUSY while the primary waits for its disk or its quorum;
7. a client with no known request at all replies LIMIT when the host's
   CLIENT_ROOM has no place for another, whatever the request's type, once the
   primary has confirmed its view;
8. a new proposal, which waits in DECIDE while there is no room for an entry.

A route that gave up its request (WAIT, below) has no body left to propose. It
gets to rule 5 when a restored checkpoint covers its op with another entry, so
its proposal was discarded. It is answered like the waiting routes of entries
that a transfer replaces, and the client sends the request again. No rule reads
the body of such a route: rule 3 compares nothing for it.

Rule 7 subtracts the new clients proposed and not yet emitted
([replication.md](replication.md) "Room",
[decisions/host-reports-room](../decisions/host-reports-room.md)). It comes after
every other refusal, so one of those takes no place. A route that waits for an
entry's room reserves none either: it is decided again when there is room.

LIMIT is final for the client, and a primary deposed without knowing it may lack
a request that a later view executed. So the route first waits in DECIDE for a
round of read probes that starts after it asked ([reads.md](reads.md) "Rounds
for a LIMIT"). A quorum still in the primary's view then proves that no later
view was established when the request came, and what earlier views executed is in
the primary's log or records. The route is then decided again from the start of
the list, so it is proposed if there is a place by then. A confirmation counts
only in the view and epoch it was asked in. A route whose round hasn't confirmed
`view_timeout_ns` after it asked replies BUSY, which is not final. A new attempt
that joins the route may come after its round started, or after it decided on a
LIMIT not yet emitted. So the route asks for another round then, but keeps its
deadline, which repeated attempts can't put off.

Rule 3 compares contents only with a log-cache entry of the route's own
request number. When the cache holds none, as after an eviction, it compares
nothing and the route waits for the op the merge found: a REQUEST load that
returned the entry has compared it already, and if none did, the original
isn't at hand ("Known limits").

The client cache (`client_cache_entries`) remembers each client's latest
known and completed request and op, evicting the least recently stamped.
Looking up a client it lacks, a decision included, takes that slot.
`vsr_protocol_history_changed` clears it and bumps `history_generation`; a
route whose generation is old starts again from CLIENT, whether it is
loading, deciding or holding an executed reply. A load completing for such
a route is dropped whatever its status. A WAIT route releases its
request payload once the append carrying it is stored, cached or not
([decisions/stored-proposal-releases-payload](../decisions/stored-proposal-releases-payload.md)).

## Known limits

- **LIMIT speaks for the moment it is confirmed.** An earlier attempt of the same
  request that is still in the network then can reach a later primary that has a
  place for the client, and execute there.
- **Conflicting retries are caught only while the original is at hand**: a
  route still holding its request, the cached entry, or the client's latest
  entry in the retained log. Completed records keep no body, as the contract
  allows.
- **Lookups scan.** Deciding a route scans the whole log cache and route
  table, and the client cache is searched linearly; each is bounded by its
  limit.
