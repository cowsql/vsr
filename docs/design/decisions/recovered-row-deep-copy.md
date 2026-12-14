# A recovered row is a deep copy in its lease region

Governs: `src/io/store.c`, `src/io/codec.c`, `src/io/replica.c`
Formerly: io-design 91

The RECOVERY load's recovered row lives in its lease region as deep
copies: the row's hard state, its epoch and its anchor checkpoint with
the manifest bytes. The load region (`vsr_io_codec_load_region`) is sized
to hold them, the manifest bytes included.

The same holds for every engine lease region: it holds a copy, never a
span into state that changes later. Regions are sized for the largest of
a message, a LOAD result with a recovered row, and a snapshot op's
checkpoint (`vsr_io_snapshots_region_bytes`), since an OK SNAPSHOT_CAPTURE
or SNAPSHOT_FETCH completion carries a deep copy of the caller's
checkpoint the same way (decisions/snapshot-op-leases).

Why: the core retains the recovered checkpoint under the lease
(`vsr_checkpoint_recover`), while later PUBLISH and RESTORE records
replace the store's own copies of that state. `vsr.h` requires a nonzero
lease covering the whole graph of non-NULL event data, and the core keeps
a checkpoint by shallow copy until it drops it.

Rejected: spans into the store's state copies, which later records
overwrite while the core still reads the row.
