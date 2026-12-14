# Recovery rebuilds every index by scanning the log

Governs: `src/io/store.c`, `src/io/wire.h`
Formerly: io-design 18

The log format holds no index records. Recovery loads the newer valid
superblock, reads every slot's header to map segment numbers to slots,
loads the logical state of the start segment's header and replays the
records after it in sequence order, across segments in number order
(decisions/recovery-successor-rule), rebuilding every index in memory.
It also sweeps what the chain did not visit for durable floors
(decisions/durable-floor).

Why: at NVMe speeds a scan of a few gigabytes takes seconds, and fewer
format elements mean fewer bugs. Index records that shorten the scan can
be added later as an optimization.

Rejected: periodic index records in the format, which add format
elements and their failure cases to save seconds of recovery.
