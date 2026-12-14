# Times recorded at a completion lag the clock

Kind: gap
Affects: `src/io/link.c`, `src/io/loop.c`

A completion carries no clock, so code run inside `vsr_io_complete` sees
`io->now` at the time of the previous poll. The engine moves the timers
armed during completions (`deadlines.rebasing`) by the time that passed,
when the next poll calls `vsr_io_engine_advance`
(decisions/engine-kernel-for-links). It does not move times that completions
store in fields: `link->last_active_ns` and `link->established_ns`, and a
node's `next_dial_ns`, `linked_since_ns` and `last_received_ns`. These stay
at the previous poll's time.

As a result, the lazily checked idle timeout counts from slightly before
the completion. `vsr_io_node_status` can also report a `next_dial_ns` that
is earlier than the armed DIAL deadline, and link and receive times a
little earlier than the events they record.

To close it: record those fields with the poll's time, through the same
rebase as the armed timers.
