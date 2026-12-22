# What orders a crashed host's last write before a new open?

Kind: question
Affects: `examples/kv-ring.c`, `examples/kv-server.c`, `include/vsr-io.h`

A clean stop detaches the replica and drains its I/O. A SIGKILL does not
run that code. `waitpid(2)` lets the supervisor establish that the old
process has ended, not read the terminal completions from its ring. The
question is not whether the last write *succeeded*, or survived a power
cut, but whether it can **still change the log file** when the next process
opens the same directory.

The borrowed-ring contract requires completion or cancellation and reaping
before reusing storage; closing the ring alone is asynchronous. That rule
about the lifetime of buffers doesn't settle the order of file effects at
process exit. `_exit(2)` leaves cancellation of pending I/O on termination
implementation-dependent. Neither a newly bindable listener nor a successful
buffer registration by the next process proves that a preceding write to
that inode has reached its terminal state.

There is no observed late write here. Nor does the existing same-directory
ring test establish that it is impossible: its executor attempts to cancel
and drain work during teardown. The kill harness waits for process exit and
keeps the node down for at least a second. That delay is a test condition,
not a storage fence promised to operators.

To close this question, identify a supported kernel ordering that puts all
file effects of the old kv ring before notification of its process's death,
including already dispatched direct writes. Otherwise the host contract
needs an observable quiescence condition before reusing the files. A clean
run after a long delay doesn't establish either.
