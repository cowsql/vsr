# No test reaches the step loop's skip after a blocked MESSAGE or caller event

Kind: gap
Affects: `src/io/loop.c`, `tests/unit/engine.c`, `tests/lib/io_world.c`

`replica_step` in `src/io/loop.c` handles a MESSAGE, or another caller
event, that the core reports `INPUT_BLOCKED`: that queue sits out the rest
of the poll (`skip_messages`, `skip_normal`). No test reaches either
branch. With `__builtin_trap()` in place of `skip_messages = true`, every
test in `make check` still passed, `tests/integration/uring_faults`
included; with it in place of `skip_normal = true` instead, likewise. A
mutant that drops either skip therefore survives.

The unit tests' budgets never block a MESSAGE or a caller event while
completions are pending. The harness in `tests/lib/io_world.c` can give
its replicas the minimum core budgets: its `limits` default is applied at
attach. A test, or an engine-level cluster run, under those budgets that
blocks a MESSAGE or a REQUEST and checks that TIME and the other queues
still reach the core would close it.
