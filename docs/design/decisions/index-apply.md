# STOREs and recovery index a record through one function that bounds it first

Governs: `src/io/store.c`, `tests/unit/store.c`
Formerly: 77

`index_apply` applies a record from its bytes: the ring copy of a STORE,
or a recovery slab. It checks every change descriptor against the
record's length before it decodes any change.

- Bytes the codec rejects, or a change that contradicts the log, are
  `CORRUPT`.
- An index at capacity is `FAILED`; a recovery refuses the log instead
  (decisions/wrong-options-refuse-the-start).
- An empty log takes its bounds from the first APPEND, TRIM or RESTORE.

Why: recovery replays through the same function as STOREs. The codec
bounds neither a change's `offset + length` nor the descriptor area, so
the store checks them itself.

Rejected:

- Applying the core's graph and re-deriving locations: recovery has only
  bytes, so it would need another path.
- A second decoder for recovery: two decoders to keep in step.
