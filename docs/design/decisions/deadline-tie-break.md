# Deadlines due at one instant fire by kind, then by index, and an owner re-arms strictly after now

Governs: `src/io/deadline.c`, `src/io/deadline.h`, `src/io/engine.c`, `src/io/link.c`, `tests/unit/engine_tables.c`
Formerly: io-design 60

Deadline handle bases are assigned in `enum vsr_io_deadline_kind` order,
and an entry's handle is its kind's base plus its index. Entries due at
the same instant are therefore dispatched by kind, then by index. A node's
DIAL handle, for example, is `limits.links + node index`, after every LINK
handle (decisions/engine-kernel-limits).

An owner that re-arms its deadline when it fires arms it strictly after
`now`. This binds re-arming from the drain: an entry armed from prepare at
the poll's time, so that the loop polls again at once
(decisions/snapshot-fetch), fires at the next poll.

Why: Ties must break by a rule the engine and a replay both predict. A
re-arm at or before `now` would pop again in the same drain and livelock
`vsr_io_poll`.

Rejected: Heap position as the tie-break: it is not a rule the engine and
a replay both predict.
