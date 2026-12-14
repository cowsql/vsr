# Recovery reads the whole log file, not just the live data

Kind: gap
Affects: `src/io/store.c`

Recovery replays the chain from the start segment. It then sweeps, for
durable floors, every slot the chain did not visit (`SCAN_REST`,
decisions/durable-floor), and sweeps to its end any slot where it judged a
range (`SCAN_SWEEP`). It reads each of those slots in full, and every
slot's header before the chain. decisions/recovery-by-full-scan chose
this scan over index records. Recovery time
therefore grows with the file's size, not with the retained data. This is
fine at NVMe speeds, but a very large retained log recovers slowly.

To close it: add index records that let recovery skip to the live data
and read the floors without a full sweep. The store format would gain a
record kind.
