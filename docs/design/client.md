# Client

Covers: `include/vsr-client.h`, `src/client/client.c`
Contract: `include/vsr-client.h`; `docs/design/model.md` "Client and read semantics"; `docs/vsr-api.md` "Requests, replies, and reads"
Tests: `tests/unit/client.c`, `tests/fuzzy/iocluster.c`

## Purpose

The client bookkeeping is the logic a remote client of a VSR group needs,
with no I/O in it. The application embeds it in its own client, carries its
fields in its own protocol, and feeds back the `struct vsr_reply` its server
received from a local replica. It keeps:

- lanes, each one incarnation with its own request counter and at most one
  request in flight (decisions/client-lanes);
- the pending request of each lane, by reference, for retry;
- the interpretation of each reply into a next action: done, retry at a
  target, wait, fail or ignore (decisions/client-redirect-judgement,
  decisions/stale-request-closes-lane);
- attempt timeouts and BUSY backoff, from times the caller passes in;
- a topology cache: routing epoch, view, primary and membership;
- the latest known restart number and the greatest observed position
  `(min_restart, min_op)`, for causal reads;
- an export image of all this, and its import after a restart.

It has no sockets, framing, clock, randomness or allocation
(decisions/client-header-is-bookkeeping). The remote client, not the node
it talks to, owns the incarnations and request numbers, so that a retry at
a new primary is deduplicated (decisions/remote-owned-client-identities).
Clients are topology-aware and nodes never forward
(decisions/topology-aware-clients).

What a client must do and what each reply means are the public contract:
[vsr-client.h](../../include/vsr-client.h),
[model.md](model.md) "Client and read semantics",
[vsr-api.md](../vsr-api.md) "Requests, replies, and reads" and
[protocol.md](../protocol.md). This doc says how `src/client/client.c`
carries it out.

## Invariants

1. **One request per lane.** A lane holds at most one request. While the
   lane is PENDING, WAITING, DETACHED or QUERYING, `pending_number` is
   `next_number - 1`; while it is IDLE, `pending_number` is zero.
2. **Identical attempts.** Every attempt of one request carries the lane's
   incarnation, the pending number, and the type and body the request
   began with (or that `vsr_client_resume` reattached). Only
   `request.epoch` changes: each attempt takes the client's routing epoch
   at that moment.
3. **Numbers never repeat.** `next_number` only grows, by one per
   `vsr_client_begin`, and never wraps: `UINT64_MAX - 1` is the last
   request number, after which begin is ELIMIT. No two open lanes of one
   client hold the same incarnation.
4. **Deadlines only on timed lanes.** A PENDING or WAITING lane has a
   deadline below `VSR_NO_DEADLINE`; every other lane has
   `VSR_NO_DEADLINE`. `vsr_client_deadline` is the minimum over the timed
   lanes.
5. **IGNORE changes nothing.** A reply to `vsr_client_reply` whose outcome
   is IGNORE leaves the client unchanged and reports no restart. A
   `vsr_client_queried` IGNORE changes nothing but the state of a QUERYING
   lane, which goes back to DETACHED; it also reports no restart.
6. **Replies never move the topology back.** A reply whose membership
   epoch is older than the routing epoch copies no membership and moves
   neither the routing epoch nor the view. Within one epoch, a reply's view
   and primary replace the client's only when no reply has reported its
   view and primary in that epoch yet, when the reply's view is newer, or
   when its view is the same and it names a primary. Besides this, a reply
   can only make the primary unknown ("Topology" below).
7. **Hints never override replies.** `vsr_client_learn` sets the primary
   only while no reply has reported a view and primary in the current
   epoch, and the seed sets none. A learned membership of a newer epoch
   starts that epoch afresh.
8. **The held membership never runs ahead.** The membership copy fits the
   `members` capacity, and its epoch is never above the routing epoch.
9. **The restart number and position only advance.** The client tracks
   the latest known restart and a position `(min_restart, min_op)` ordered
   by restart number first. A reply can advance the known number without
   advancing the position. Only DONE replies and valid observations in the
   latest known restart can advance the position, apart from import, which
   merges the number and the position independently. `min_restart` never
   exceeds `restart`, and `min_op` is never `UINT64_MAX`.
10. **Terminal actions free the lane.** DONE and FAILED return the lane to
    IDLE with no pending number, body, type, attempts, backoff streak or
    deadline.
11. **A stale lane takes no new request.** After FAILED with
    `STALE_REQUEST` the lane refuses `vsr_client_begin` with EINVAL until
    it is closed.
12. **Only bodies are borrowed.** Apart from its arena, the client keeps a
    pointer only to the body of a PENDING or WAITING lane. A body must lie
    outside the arena.
13. **Errors change nothing.** Every entry point checks its arguments
    before it changes the client; `vsr_client_import` checks the whole image
    before it writes anything. On error only the outputs the contract names
    are written: `*layout` zeroed, `*out` set to NULL, `*written`, and an
    outcome set to IGNORE. A reply with a membership that cannot be copied
    for lack of capacity can still be applied: ELIMIT then carries a valid
    outcome, including any restart notice.

## How it works

### Arena

`vsr_client_layout` plans and `vsr_client_init` lays out one caller-owned
arena: `struct vsr_client`, then the lane array aligned to the cache line,
then the member array (`members` records, sized by `vsr_shape_members_size`
of `src/shapes.h`), with the total rounded up to the cache line. The
alignment is `cache_line_bytes`, 64 when it is zero, and at least
`alignof(max_align_t)`.

The options must have nonzero `lanes` and `members`, `members` at most
`VSR_MAX_MEMBERS`, nonzero `request_timeout_ns` and `backoff_ns`, a `backoff_max_ns` at least
`backoff_ns`, `request_timeout_ns` and `backoff_max_ns` below
`VSR_NO_DEADLINE`, a power-of-two cache line and zero `reserved`;
otherwise EINVAL. A size overflow is ELIMIT. The seed, when given, is
validated as a membership and then against `members` as its capacity: ELIMIT
when it holds more, and also when it holds more than `VSR_MAX_MEMBERS`, which
validation refuses first. `vsr_client_layout` refuses a NULL
`layout` or options with EINVAL and zeroes `*layout` on every error but the
first.

`vsr_client_init` refuses with EINVAL a NULL `out`, memory or options, a
misaligned arena, and options, `out` or a seed that overlap the arena; a
short arena is ELIMIT. It checks `out` and the options' place first, then
the options, then alignment, size and the seed's place. It writes
`*out = NULL` on every error except when `out` is NULL or lies in the
arena. The arena's extent for every later overlap check is the `size` the
caller passed, not the planned size. It zeroes the planned bytes, copies the
options with `seed` cleared, marks every lane CLOSED, and copies the seed
as the membership, with its epoch as the routing epoch and the primary
unknown. Nothing needs to be released: the arena is the caller's.

One owner calls every function; there is no locking or reentrancy.

### Lanes

```text
CLOSED ──open──▶ IDLE ──close──▶ CLOSED
IDLE ──begin──▶ PENDING
PENDING, WAITING ──OK──▶ IDLE (DONE)
PENDING, WAITING ──INVALID, LIMIT, STALE_REQUEST──▶ IDLE (FAILED)
PENDING ──NOT_PRIMARY, NEW_EPOCH──▶ PENDING (RETRY) | WAITING (WAIT)
PENDING ──BUSY──▶ WAITING
PENDING, WAITING ──deadline──▶ PENDING (RETRY)
import: idle lane ──▶ IDLE, pending lane ──▶ DETACHED
DETACHED, QUERYING ──resume──▶ PENDING
DETACHED, QUERYING ──query──▶ QUERYING
DETACHED, QUERYING ──queried──▶ IDLE (DONE, FAILED) | DETACHED
```

`vsr_client_open` takes the lowest CLOSED lane for a new incarnation. It
refuses a zero incarnation, a `next_number` of zero or `UINT64_MAX`, and an
incarnation open on any lane of the client in any state (EINVAL;
decisions/client-open-and-counter), and returns ELIMIT when every lane is
open; the EINVAL checks come first. `vsr_client_close` refuses a closed or
out-of-range lane (EINVAL), accepts only an IDLE lane (EBUSY otherwise),
and clears the slot, the incarnation and the stale mark with it, so only
the caller can keep the incarnation from being opened again.

`vsr_client_lane_status` reports a closed or out-of-range lane, or a NULL
client, as CLOSED with zero fields, `VSR_NO_DEADLINE` and
`VSR_NO_REPLICA`, and reports the lane's target only while it is PENDING,
WAITING or QUERYING. `vsr_client_get_status` reports the routing epoch, the
primary, `min_op`, a pointer to the membership copy (NULL when none is
known), the open lanes and the lanes that are neither CLOSED nor IDLE. Both
do nothing for a NULL status.

### Attempts and routing

`vsr_client_begin` refuses, in this order, a closed or out-of-range lane, a
NULL attempt or a `now_ns` of `VSR_NO_DEADLINE` (EINVAL), a lane that is
not IDLE (EBUSY), a stale lane (EINVAL,
decisions/stale-request-closes-lane), a NOOP or a body that fails
`vsr_validate_request` with no admission limits (EINVAL; the check also
refuses a body inside the arena, a blob above `VSR_MAX_SPANS` spans and a
membership above `VSR_MAX_MEMBERS` members), and an exhausted counter (ELIMIT). It
then takes `next_number` as the pending number, keeps the type and the body
pointer, clears the attempt count and the backoff streak, and starts the
first attempt.

Every attempt, from begin, resume, a redirect or a deadline, is made the
same way:

- its target is the primary when one is known; otherwise the first member
  after the lane's previous target in ID order, wrapping, with witnesses
  included; otherwise `VSR_NO_REPLICA`, when no membership is known;
- it records the client's routing epoch as the lane's attempt epoch and
  puts it in `request.epoch`;
- its deadline is `now + request_timeout_ns`, saturating at
  `VSR_NO_DEADLINE - 1`;
- the attempt count rises by one, saturating at `UINT32_MAX`.

The lane keeps its previous target across requests, so the rotation over
members goes on from where the last request left it. A newly opened lane,
like one brought back by import, starts from no target
(`VSR_NO_REPLICA`, which is zero), so its rotation begins at the first
member.

The body check is `vsr_validate_request` on the lane's incarnation and
number 1, with no limit on command bytes and the arena as the region a body
must not overlap. The caps `VSR_MAX_SPANS` and `VSR_MAX_MEMBERS` still hold,
since validation reads them, not a limit. A RECONFIGURE body's epoch and a
CHECK_EPOCH body's epoch are not checked against the routing epoch: the
core judges those.

### Replies

`vsr_client_reply` returns EINVAL for a NULL outcome, and otherwise first
sets the outcome to IGNORE. It returns EINVAL for a NULL client or reply,
a closed or out-of-range lane, `now_ns` equal to `VSR_NO_DEADLINE`, and a
malformed reply, whatever the lane's state: a status past `RESTARTED`, a
flag other than `VSR_REPLY_EXECUTED`, a view or op of `UINT64_MAX`, a
membership that fails `vsr_validate_membership` (one above
`VSR_MAX_MEMBERS` members included, which no replica can hold) or overlaps the
arena, or `OK` without `EXECUTED`. A membership that is well formed, within
`VSR_MAX_MEMBERS`, but larger than the `members` capacity is interpreted without being copied, and the call
returns ELIMIT with a valid outcome, unless the outcome is IGNORE.

A reply is IGNORE unless the lane is PENDING or WAITING and the reply's
request ID is the lane's incarnation and pending number. Otherwise:

| Status | PENDING lane | WAITING lane |
| --- | --- | --- |
| `OK` | adopt the topology, record the reply's position, DONE | same |
| `INVALID`, `LIMIT`, `STALE_REQUEST` | adopt the topology, FAILED with the status; `STALE_REQUEST` marks the lane stale | same |
| `NOT_PRIMARY` | see below | IGNORE |
| `NEW_EPOCH` | see below | IGNORE |
| `BUSY` | adopt the topology, raise the streak, WAIT for the backoff | IGNORE |
| `CLIENT_STATE`, `CLIENT_UNKNOWN`, `TIMEOUT`, `RESTARTED` | IGNORE | IGNORE |

Every non-IGNORE reply is evidence of its view's restart number, given by
`VSR_VIEW_RESTART`. If it advances the latest known number, the outcome's
`restart` reports the new number once; otherwise it is zero. This applies
regardless of what routing topology the reply can supply. Only a DONE
reply can establish an operation position, and its number must not be
older than the latest known one.

A `NOT_PRIMARY` is weighed against what the client knows
(decisions/client-redirect-judgement). If, once weighed, the primary the
client would hold is the attempt's own target in the attempt's routing
epoch, the reply is a duplicate or comes from a primary that isn't ready yet
or has discarded the request's entry, and it is IGNORE: the attempt's
deadline covers it. Otherwise the topology is adopted and the streak
cleared; the lane then retries at the primary if one is known, and else
waits `backoff_ns`, after which its retry goes to the next member.

A `NEW_EPOCH` whose membership carries the attempt's own routing epoch is
IGNORE: a replica in that epoch never answers the attempt with
`NEW_EPOCH`, so the reply answered an earlier attempt. Otherwise the
topology is adopted and the streak cleared. If the routing epoch is now
past the attempt's, by this reply or earlier by another lane's reply or a
hint, the lane retries with it. If it is not, the replica lags behind the
routing epoch: the client forgets the attempt's target as primary if it is
the primary, and the lane waits `backoff_ns`. A `NEW_EPOCH` with no
membership (the core always attaches one) is never a duplicate and moves
no epoch, so it is handled as a lagging one unless the routing epoch has
already moved. The routing epoch never falls below an attempt's, so
"past" and "not equal" are the same test.

The backoff for a streak of n BUSY replies is `backoff_ns` doubled n - 1
times, saturating at `backoff_max_ns`. The streak is cleared by a
`NOT_PRIMARY` or `NEW_EPOCH` that is acted on, by begin, by resume and by
the end of the request; a deadline keeps it.

### Topology

The client holds a routing epoch, a view, a primary (`VSR_NO_REPLICA` when
unknown), a membership copy when one is known, and a flag, `witnessed`,
set once a reply has reported the view and primary in this epoch.

Adopting a reply's topology works from the reply's membership epoch, or
from the routing epoch when the reply has no membership:

- an epoch older than the routing epoch changes nothing;
- otherwise a membership that fits is copied;
- the epoch, view and primary are taken from the reply, and `witnessed`
  set, when the epoch is newer, when nothing is witnessed yet, when the
  reply's view is newer, or when the view is the same and the reply names
  a primary.

A membership too large to copy still moves the routing epoch, so the client
then routes in the new epoch over the membership it held.

The routing epoch only grows: replies, hints and imports each move it
only forward, and import runs only with no lane open. A reply's primary is
not checked against any membership, and a primary of `VSR_NO_REPLICA` in a
reply that is adopted makes the primary unknown.

Two other events forget the primary: an attempt that expires at the
primary, and a lagging `NEW_EPOCH` from the primary.

`vsr_client_learn` takes a hint. Its membership must be valid within
capacity (ELIMIT when larger than the capacity or `VSR_MAX_MEMBERS`, checked
before the members themselves) and
lie outside the arena, and its primary, when given, must be a full member
of that membership, or of the held one when the hint has none (EINVAL); a
primary given with no membership at all is unchecked. A membership older
than the routing epoch is then ignored with its primary. A newer one is
copied and starts the epoch: view zero, nothing witnessed, and the hint's
primary, unknown when it gives none. One of the same epoch is copied. In
the current epoch the hint's primary is set only while nothing is
witnessed, and a hint with no primary keeps the one held. A NULL client is
EINVAL.

### Deadlines

`vsr_client_time` finds the PENDING or WAITING lane with the earliest
deadline at or before `now_ns`, the lowest lane index on a tie, and returns
1 with a RETRY for it, or 0 with an IGNORE outcome for
`VSR_CLIENT_NO_LANE` when none is due. It returns EINVAL for a NULL client
or outcome and a `now_ns` of `VSR_NO_DEADLINE`. A PENDING lane whose target
is the primary first makes the primary unknown, so the retry goes to the
next member, and a live backup's `NOT_PRIMARY` names the primary again. The
caller calls it until it returns 0. DETACHED and QUERYING lanes have no
deadline: the caller times a query itself. `vsr_client_deadline` is
`VSR_NO_DEADLINE` for a NULL client or when no lane is timed.

### Detached requests

A pending lane comes back from import DETACHED, with its pending number,
type and attempt count but without its body, which is the caller's.

- `vsr_client_resume` checks the body against the lane's type, as begin
  does, reattaches it, clears the streak and starts an attempt; the
  attempt count goes on from the imported one. It cannot tell whether the
  body is the original one; the caller must supply the identical body,
  and the core answers `INVALID` to a retry whose type or body differs
  from the request it knows.
- `vsr_client_query` returns the lane's incarnation and a target, routed
  as an attempt is (so it advances the lane's rotation when no primary is
  known), and moves the lane to QUERYING with no deadline. The caller
  submits a `CLIENT_QUERY` for that incarnation. A query again from
  QUERYING routes again.
- `vsr_client_queried` returns EINVAL as `vsr_client_reply` does, except
  that it accepts `OK` without `EXECUTED`, and never returns ELIMIT. It
  ignores a reply for another incarnation or a lane that is neither
  DETACHED nor QUERYING. A `CLIENT_STATE` for the pending number with
  `EXECUTED` is DONE with status `CLIENT_STATE` and records its position
  as `vsr_client_reply` does. A `CLIENT_STATE` for a later number is FAILED with
  `STALE_REQUEST`, which marks the lane stale. Anything else, including
  `CLIENT_UNKNOWN`, a `CLIENT_STATE` for the pending number without
  `EXECUTED` (known but not completed) and a witness's `NOT_PRIMARY`,
  returns the lane to DETACHED with IGNORE: a query reports one node's
  local knowledge and cannot prove the request never ran. A query reply
  never changes the topology. DONE and FAILED can report a restart as
  `vsr_client_reply` does.

A DETACHED lane cannot be closed. A caller that has neither the body nor a
conclusive query leaves the lane as it is and opens a fresh incarnation for
new work.

### Reads and `min_op`

Reads are not requests, and the client keeps no state per read.
`vsr_client_read` returns EINVAL for a NULL argument or a consistency that
is neither LINEARIZABLE nor CAUSAL. It zeroes the barrier, fills in the
caller's deadline, copied as it is, and the consistency, and names a
target:

- LINEARIZABLE: the primary, or `VSR_NO_REPLICA` when it is unknown; the
  barrier's `min_op` and `restart` are zero;
- CAUSAL: the next full member after the client's read cursor in ID order,
  wrapping, which becomes the cursor; `VSR_NO_REPLICA`, leaving the cursor,
  when no full member is known. The barrier's `min_op` and `restart` come
  from the client's position pair, not the latest restart number known.

The library interprets no read rejection. On `RESTARTED`, the caller tells
its user that the requested position may be gone. The caller can retry
once it has a position in the new history, or explicitly retry with
`min_op` zero to read without the old dependency. The library never drops
the position on its own.

`vsr_client_observe` takes the fence's view and applied op. It ignores a
fence from an earlier restart than the latest known one, and ignores
`UINT64_MAX` for either argument. Otherwise it advances the position if
the pair is greater, and returns a newly learned restart number just as a
reply's outcome does. Observing a fence does not change the topology.

### Export and import

The image layout, with every offset, is in the comment above the
persistence functions in `src/client/client.c`. All integers are
little-endian with no padding:

- an 80-byte header: the magic `0x43525356` (`VSRC` in byte order),
  `VSR_CLIENT_STATE_VERSION` (2), the lane and member record counts, the
  image size with the trailer, the routing epoch, view, primary, `min_op`,
  the membership's epoch and faults, a flags word (1 membership known,
  2 primary witnessed), and two 32-bit numbers, `restart` and `min_restart`;
- one 48-byte record per open lane, in lane index order: index, a flags
  word (1 pending), the incarnation's `hi` then `lo`, `next_number`,
  `pending_number`, and the type and attempt count of a pending request;
- one 16-byte record per member, in ID order: ID, role and a zero word;
- a trailing 4-byte CRC32C (`vsr_io_crc32c` from `src/io/crc32c.h`, from
  zero) of every byte before it.

The image is `84 + 48 × lanes + 16 × members` bytes. With no membership
known, the member count, membership epoch and faults are zero. An idle lane
has zero pending number, type and attempts; an exhausted one has
`next_number` `UINT64_MAX`. A lane that is not IDLE (PENDING, WAITING,
DETACHED or QUERYING) is exported as pending. The image leaves out the
bodies, the stale mark, each lane's target, attempt epoch, backoff streak
and deadline, the read cursor and the options. `tests/unit/client.c`
(`image_checksum`) pins the trailer of one fixed state, so a change to the
layout or to the checksum fails it; such a change must bump
`VSR_CLIENT_STATE_VERSION`, and import refuses any other version.

`vsr_client_export_size` is the image's size, zero for a NULL client.
`vsr_client_export` returns EINVAL for a NULL client or `written`. It then
sets `*written` to the size and returns ELIMIT when the buffer is short,
before it looks at the buffer, so a NULL buffer of size zero asks for the
size. A NULL or arena-overlapping buffer that is long enough is EINVAL
with `*written` zero. Export changes nothing in the client.

`vsr_client_import` returns, in this order:

1. EINVAL for a NULL client, or a NULL or arena-overlapping image;
2. EBUSY when any lane is open;
3. EINVAL for a bad magic or version, a size other than the one the
   record counts give or the header states, or a bad checksum;
4. EINVAL for bad topology or position fields: unknown flags; an epoch,
   view or `min_op` of `UINT64_MAX`; `restart` above `VSR_MAX_RESTART`;
   `min_restart` or the view's restart number above `restart`;
   membership fields without the known flag, or
   no members with it; a membership epoch above the routing epoch; a
   membership that is not strictly ordered, has a zero ID, an unknown role
   or a nonzero reserved word, or has too few members or full members for
   its faults;
5. EINVAL for bad lane records: index order, flags, a zero incarnation, a
   zero `next_number`, a pending number other than `next_number - 1`, a
   pending type other than COMMAND, RECONFIGURE or CHECK_EPOCH, fields set
   on an idle lane, or a repeated incarnation; else ELIMIT for a lane index
   beyond capacity;
6. ELIMIT for more members than capacity.

A malformed image is therefore EINVAL even when it would not fit either.
Import does not check the image's primary, the view against the
`witnessed` flag, or a pending lane's attempt count. Once checked, each
lane is restored at its index, IDLE or DETACHED, with no target, attempt
epoch, streak, stale mark or deadline. The image's topology (epoch, view,
primary, `witnessed`) replaces the client's unless the client's routing
epoch is newer, so an image of the same epoch replaces a newer view the
client holds; its membership is copied only when the image has one, and
otherwise the client keeps the membership it held. The latest known
restart and the position each become the greater of both, independently.
The read cursor is the client's own.

## Edges

- **The core's client table ([core/requests.md](core/requests.md)
  "Client routes").** The core deduplicates by incarnation and number,
  answers `BUSY` to a newer number while an older one is outstanding,
  `STALE_REQUEST` to an older number, `INVALID` to a retry whose type or
  body differs from the request it knows, `NEW_EPOCH` to a request whose
  epoch is not its own, and `CLIENT_STATE` or `CLIENT_UNKNOWN` to a
  `CLIENT_QUERY`; a witness answers `NOT_PRIMARY` to requests and queries
  alike. Every reply to a request or a query carries the replica's current
  membership, view and primary. Invariants 1 to 3 are what its
  deduplication relies on across node failure. It keeps every
  incarnation's latest record forever, which is why lanes are long-lived
  (decisions/client-lanes).
- **Core types and validation (`include/vsr.h`;
  [core/overview.md](core/overview.md), [core/validate.md](core/validate.md)).**
  The client builds `struct vsr_request` and `struct vsr_read_barrier` and
  reads `struct vsr_reply` and `struct vsr_membership`. It checks bodies
  with `vsr_validate_request` and memberships with
  `vsr_validate_membership` (`src/validate.h`), and uses the size
  arithmetic of `src/checked.h` and the ID and member helpers of
  `src/objects.h`. `VSR_NO_REPLICA` is zero, so member IDs are nonzero.
- **Reads ([core/reads.md](core/reads.md)).** The barrier the client fills
  is the one a replica admits as a `READ` event; the caller passes its
  fence's view and applied op to `vsr_client_observe`.
- **The engine's local submission ([io/engine.md](io/engine.md)).** The
  application's server decodes its own protocol and submits
  `VSR_EVENT_REQUEST`, `VSR_EVENT_CLIENT_QUERY` and `VSR_EVENT_READ` to its
  local replica through `vsr_io_submit`. The library has no client-facing
  surface (decisions/no-client-facing-surface): the engine and this module
  never call each other, and the application carries every field between
  them.
- **The codec ([io/codec.md](io/codec.md)).** The image checksum is
  `vsr_io_crc32c` from `src/io/crc32c.h` (decisions/client-open-and-counter).
- **The simulation and the tests ([sim.md](sim.md),
  [testing.md](testing.md)).** The simulation leaves this module unused,
  and so does every test but two. `tests/unit/client.c` drives it alone, with
  `tests/lib/check.h` and the generator in `tests/lib/random.c`. The seeded
  I/O scheduler, `tests/fuzzy/iocluster`, runs it in client programs against
  real engines, under its flag 256 ([iocluster.md](iocluster.md) "Clients").

## Failure handling

The client never fails on its own: every error is a return code for one
call, and invariant 13 holds for each.

- EINVAL: a NULL argument; a closed or out-of-range lane; a `now_ns` equal
  to `VSR_NO_DEADLINE` (begin, reply, time, resume, queried); malformed
  options, bodies, replies, memberships or images; a misaligned arena; at
  open, a zero incarnation, a `next_number` of zero or `UINT64_MAX`, or an
  incarnation already open; a stale lane at begin; a hint's primary that is
  not a full member; an unknown read consistency; and resume or query on a
  lane that is neither DETACHED nor QUERYING. The overlap checks cover the
  options, `out` and seed at init, a body, a reply's or hint's membership,
  the export buffer and the import image; other output pointers (attempt,
  outcome, status, barrier) are not checked against the arena.
- EBUSY: begin on a lane that is not IDLE, close on a lane that is not
  IDLE, and import while a lane is open.
- ELIMIT: an arena too small or too large to plan, every lane open, an
  exhausted counter, a seed, hint, reply membership or image beyond
  capacity, and an export buffer too short. Only `vsr_client_reply`
  returns ELIMIT with a valid outcome, and only export with a useful
  output (`*written`).

Functions that return no code (`vsr_client_lane_status`,
`vsr_client_get_status`, `vsr_client_deadline`, `vsr_client_min_op`,
`vsr_client_observe`, `vsr_client_export_size`) treat a NULL client as an
empty one and a NULL status as nothing to fill.

Arithmetic saturates: deadlines at `VSR_NO_DEADLINE - 1`, attempt counts
and BUSY streaks at `UINT32_MAX`, and the backoff at `backoff_max_ns`.

A request's outcome stays unknown in two cases, and the client reports
them rather than guessing: FAILED with `STALE_REQUEST`, and a query that
cannot settle a DETACHED lane. A caller that does not persist the image
opens fresh incarnations after a restart and cannot learn the outcome of
the request it had in flight.

## Tests

`tests/unit/client.c` checks the module against its own model of the
contract:

- `layout_errors`, `init_errors`: option checks, alignment, overlap, short
  arenas, the zeroed layout and `*out` on error.
- `lane_lifecycle`, `begin_attempt`, `counter_limits`: opening until
  ELIMIT, closing only IDLE lanes, slot reuse, the first attempt's fields,
  a repeated incarnation, and the exhausted counter across export and
  import (invariants 1, 3).
- `reply_done`, `failed`, `stale_request_lane`: DONE, FAILED, IGNORE of
  stale and mismatched replies, and the stale lane (invariants 5, 10, 11).
- `not_primary`, `new_epoch`, `stale_new_epoch`, `busy_backoff`: redirect
  judgement, lagging and duplicated `NEW_EPOCH`, a membership over
  capacity, backoff doubling and its cap (invariants 2, 6, 8).
- `time_expiry`: retries at the primary, forgetting a primary that timed
  out, the walk over members, and the earliest of two deadlines first
  (invariant 4).
- `detached`: resume, query and queried after import.
- `learn`, `reads`: hints against replies, read targets and `min_op`
  (invariants 7, 9).
- `restart_position`, `restart_replies`: accepted replies and fences report
  a newly known restart once; a position can lag that number and cannot
  advance on late replies or fences of an older restart (invariants 5, 9).
- `persistence`, `image_checksum`, `image_rejections`: round trips, the
  pinned trailer, and rejection of every truncation, extension, single-bit
  flip and inconsistent field, leaving the client unchanged (invariant 13).
- `independent_lanes`: lanes share the topology but not their attempts or
  numbering.
- `randomized`: eight consecutive seeds, from 1 or the first argument, of
  six lanes over 20000 steps each (or the second argument), driven through
  random replies, late and duplicated replays, hints, timeouts, group
  restarts, client restarts through export and import, and resolutions,
  checking lane states, numbers, targets, deadlines, the latest restart,
  the position pair and the routing epoch after every step (invariants 1 to 11).

`tests/fuzzy/iocluster`, under its flag 256, runs client programs on this module
against a group of real engines that crash and lose messages: lanes, redirects,
timeouts and backoff, export and import across program crashes, resumes and
queries, and both kinds of read. Its I8 to I10 ([iocluster.md](iocluster.md)
"Oracles") check that no lane fails, that a request resumed says the same again,
that `min_op` bounds each causal read, and that what the programs observe is
linearizable. With flag 32 the group changes its membership meanwhile: the module
follows it by the replies alone as long as one member it knows is left, and is
given a hint only when none is.

`tests/integration/header.c` compiles `vsr-client.h` under the strict
flags.

## Known limits

- The cluster keeps every incarnation's record forever, so the client
  table grows by one record per lane for each process start that does not
  resume its lanes from an exported image (open/client-bounded-lanes,
  open/core-retire-client-incarnation).
- A DETACHED lane that neither a body nor a query settles cannot be closed.
  It keeps its slot and is exported in every image.
- The stale mark is not exported: a caller must close a stale lane before
  exporting, or the imported lane accepts a number the cluster judges
  stale.
- Backoff has no jitter; the caller adds its own.
- When the primary is unknown, attempts and queries walk every member,
  witnesses included; a witness only redirects.
- The read cursor is shared by all causal reads and is not exported.
- Lane lookups, the deadline scan and the member walk are linear scans,
  bounded by `lanes` and `members`; import's check for a repeated
  incarnation is quadratic in the image's lanes. A full-member check is a
  binary search.
- Only a hint's primary is checked against the membership. A reply's
  primary and an imported one are taken as they are, and the primary can
  lie outside the held membership after a membership too large to copy.
- An import of an image in the client's own routing epoch replaces the
  view and primary the client holds, even with older ones. Import runs only
  with no lane open, so this matters only for a client that is reused.
