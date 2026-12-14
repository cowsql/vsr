# No test reaches the step loop's skip after a blocked MESSAGE

Kind: gap
Affects: `src/io/loop.c`, `tests/unit/engine.c`, `tests/lib/io_world.c`

`replica_step` in `src/io/loop.c` handles a MESSAGE that the core reports
`INPUT_BLOCKED`: the MESSAGE queue sits out the rest of the poll
(`skip_messages`). No test reaches that branch. With `__builtin_trap()` in
place of `skip_messages = true`, every test in `make check` still passed;
`tests/integration/uring_faults`, which could not register its memory on
the machine that ran it, is the one test not covered by that run. A mutant
that drops the skip therefore survives.

The unit tests' budgets never block a MESSAGE while completions are
pending. The harness in `tests/lib/io_world.c` can give its replicas the
minimum core budgets: its `limits` default is applied at attach. A test, or an engine-level cluster run, under
those budgets that blocks a MESSAGE and checks that TIME and the other
queues still reach the core would close it.
