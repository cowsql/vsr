# A promoted witness goes back to a checkpoint older than its log

Kind: bug
Affects: `src/transition.c`, `src/checkpoint.c`

No seed is known that reaches it; it is read from the code.

How it shows: the memory store refuses a RESTORE_CHECKPOINT that leaves a gap
between the checkpoint and the start of the log (H5).

Why it happens: an epoch makes a witness a full member. The witness has
anchored a checkpoint and trimmed its log up to it: say op 6, so its
log starts at op 7. To get the application's state it rebuilds from a donor
(`rebuild` in `snapshot_phase`). The donor's newest checkpoint is older, say
op 1, since an anchor needs only `f + 1` full members and this donor
isn't one of them. The witness restores that checkpoint, and entries 2 to
6 are missing. `snapshot_phase` keeps a newer checkpoint of its own only for a
replica that is already full.

The io_uring host's store doesn't refuse it: `apply_restore` in
`src/io/store.c` takes the older checkpoint and leaves the start of the log at
op 7, while `forget_prefix` in the core sets its own to op 2.

No committed entry is lost: the full members whose promises allowed the trim
hold the prefix.

What would close it: the witness passes over an offer whose checkpoint is
older than its own anchor and asks the next full member, or the restore
replaces the whole log with the donor's.
