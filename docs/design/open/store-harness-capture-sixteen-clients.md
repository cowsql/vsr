# The store's unit harness captures at most 16 clients

Kind: gap
Affects: `tests/unit/store.c`

The harness's capture (`harness_capture`) and its base-file feed
(`struct base_feed`) hold 16 entries, and `harness_capture` checks that
`vsr_io_store_snapshot_clients` returns no more. The store's unit tests
therefore never capture, publish or load a client table larger than 16
entries.

To close it: size the harness's capture and feed arrays from the store's
`max_clients`.
