# Times recorded during completions are the previous poll's

Kind: gap
Affects: `src/io/link.c`, `src/io/engine.c`, `src/io/loop.c`

A completion carries no clock, so code run inside `vsr_io_complete` sees
`io->now` at the time of the previous poll. The engine moves the deadlines
armed during completions (`deadlines.rebasing`) by the time that passed,
when the next poll or prepare calls `vsr_io_engine_advance`
(`vsr_io_deadlines_rebase`; decisions/engine-kernel-for-links). It does not
move the times a completion stores in fields of its own:

- `link->last_active_ns` and `link->established_ns`;
- a node's `next_dial_ns`, `linked_since_ns` and `last_received_ns`.

These stay at the previous poll's time, so checks made later against them
run early. The lazily checked idle timeout counts from a little before the
completion, and a redial compares `next_dial_ns` with `io->now`.
`vsr_io_node_status` can report a `next_dial_ns` earlier than the armed DIAL
deadline, and link and receive times a little earlier than the events they
record.

To close it: record those fields with the poll's time, through the same
rebase as the armed timers, or mark them during completion and stamp them at
the next poll.
