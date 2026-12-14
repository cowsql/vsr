# A failed submission loses the records the engine built

Kind: gap
Affects: `src/io/loop.c`, `src/io/engine.c`, `include/vsr-io.h`

When the executor fails a submission (`submit_and_wait` returns below zero),
`vsr_io_run` returns that error at once. The records `vsr_io_prepare` built
for the batch are lost, and the slots they took stay taken, so the engine
cannot reach `closed` afterwards. A caller running its own loop is in the
same place.

The executor contract in `include/vsr-io.h` says that `submit_and_wait`
submits every record, but not which records a failed call took, so the
engine cannot tell what to build again.

A retry path would close it. The executor would report how many records it
took, and the engine would rebuild the rest, or complete them, before the
next prepare.
