# Times recorded during completions are the previous poll's

Kind: gap
Affects: `src/io/engine.c`, `src/io/link.c`

Completions carry no clock, so `vsr_io_complete` runs with `io->now`, the
time of the previous poll. The engine moves the deadlines armed during
`vsr_io_complete` by the time that passed (`vsr_io_engine_advance`,
`vsr_io_deadlines_rebase`; decisions/engine-kernel-for-links). It does not
move the times a completion records in fields of its own:

- `link->last_active_ns` and `established_ns`;
- a node's `next_dial_ns` and `last_received_ns`.

These stay at the previous poll's time. Checks made later against them run
early. The idle timeout in `vsr_io_links_deadline` counts from a little
before the completion. A redial compares `next_dial_ns` with `io->now`.

Recording the poll's time needs the same rebase for these fields. Another
way is to mark them during completion and stamp them at the next poll.

The link area's open/link-completion-recorded-times records the same
problem from the link module's side; one change closes both.
