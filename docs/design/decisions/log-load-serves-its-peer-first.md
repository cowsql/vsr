# A log load for a lagging peer is followed by that peer's send

Governs: `src/protocol.c`, `src/protocol.h`

When the primary's next entry for a peer is not cached, `network_poll` loads
it and records the peer in `load_peer`. The load's completion moves
`peer_cursor` back to that peer, so the next network poll sends the loaded
entries to it first. A peer whose PREPARE or COMMIT lacks only an operation
slot keeps the cursor too, instead of the rotation moving past it.

`load_peer` is an index into the current membership, so
`vsr_protocol_configuration` forgets it. A load that completes after the
configuration changed still fills the cache but leaves the cursor alone: the
index may name another member of the new group, or none, and a cursor at or
beyond `current.count` never wraps. `tests/regression/load_across_epochs.c`
gives the case.

Why: a small log cache cannot hold every lagging peer's next entry at once.
Polls that run while the load is outstanding rotate past the loading peer.
If the rotation resumed anywhere else, another peer's load could evict the
loaded entry under the progress reserve before it was ever sent, and the
first peer's load would then evict that one in turn: load, evict, reload,
with no PREPARE ever built and no idle. Keeping the cursor on a peer blocked
only by an operation slot means the freed slot sends the cached entries
before another peer's load reserves room that evicts them. The code comments
in `network_poll` and `tests/regression/lagging_reload.c` give the case.
docs/vsr-api.md "Driving the core" requires that a drive never spend its
work undoing its own.

Rejected: plain round-robin over peers. At the minimum payload budget with a
busy operation slot it livelocks, as `tests/regression/lagging_reload.c`
shows.
