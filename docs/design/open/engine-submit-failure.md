# A failed submission loses the records the engine built

Kind: gap
Affects: `src/io/loop.c`, `src/io/engine.c`, `include/vsr-io.h`

When the executor fails a submission (`submit_and_wait` returns below zero),
`vsr_io_run` returns that error at once. The records `vsr_io_prepare` built
for the batch are lost, and the slots they took stay taken, so the engine
cannot reach `closed` afterwards. A caller running its own loop is in the
same place.

The executor reports what a failed call took: `submit_and_wait`'s
`*taken`, the records taken from the batch's start (`include/vsr-io.h`).
`vsr_io_run` does not use it: it passes NULL.

A retry path would close it: the loop would keep the records not taken and
offer them again before the next prepare.
