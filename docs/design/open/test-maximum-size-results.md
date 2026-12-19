# No test executes a result of the maximum size

Kind: gap
Affects: `tests/lib/memory_cluster.c`, `tests/lib/kv_application.c`

`docs/design/model.md` asks the validation matrix to cover maximum-size results under
completion backpressure. The planner's reservation of
`batch_entries * result_bytes` is checked (`tests/integration/api_contract`,
`tests/unit/layout`), but no APPLY ever returns `result_bytes` bytes:

- without an application, `application_apply` in
  `tests/lib/memory_cluster.c` returns no result data;
- the one application plugged into it, and into `tests/lib/io_world.c`, the
  key-value store of `tests/lib/kv_application.c`, returns short strings;
- the digest application of `tests/lib/io_world.c` returns an 8-byte
  digest under a 64-byte `result_bytes`.

So a reply, a cached client result or a transfer carrying a full-size
result runs in no test.

A test application that returns exactly `result_bytes` bytes, run with
APPLY completions held as `tests/integration/clients`
`payload_backpressure` does for commands, would close it.
