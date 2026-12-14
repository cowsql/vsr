# vsr-client.h comments say less than the client does

Kind: bug
Affects: `include/vsr-client.h`, `src/client/client.c`

Four comments in `include/vsr-client.h`, the client's public contract, do
not match `src/client/client.c`:

- `vsr_client_export` says it returns OK, or ELIMIT with `*written` set to
  the required size. It also returns EINVAL: for a NULL client or
  `written`, and for a NULL buffer or one that overlaps the client's arena,
  with `*written` set to zero.
- `vsr_client_reply` says a `NEW_EPOCH` older than the attempt's routing
  epoch yields WAIT for `backoff_ns`. When the client's routing epoch has
  moved past the attempt's in the meantime, through another lane's reply
  or a hint, it yields RETRY with the newer epoch instead. A `NEW_EPOCH`
  with no membership is handled as a lagging one.
- `vsr_client_learn` says a primary of `VSR_NO_REPLICA` leaves the primary
  unknown. That holds only with a membership of a newer epoch; otherwise
  the primary the client holds is kept. A primary that is not a full member
  of the hint's membership, or of the held one when the hint has none, is
  EINVAL, which the comment does not say.
- The opening comment says the same code drives a production client and a
  simulated one. Nothing in the simulation (`include/vsr-sim.h`,
  `src/sim/`) or the tests other than `tests/unit/client.c` uses the
  client.

`docs/design/client.md` describes what the code does. To close it, correct
the four comments to match the code (or change the code, if a comment
states the intended behaviour), and delete this record.
