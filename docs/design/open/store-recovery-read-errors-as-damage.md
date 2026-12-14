# Recovery reports some read errors as damage

Kind: question
Affects: `src/io/store.c`

Recovery reads every range a second time before judging it
(decisions/durable-floor). A superblock read that fails twice ends `CORRUPT`
(`recovery_superblocks`), though it is a read error, not damage; `FAILED`
would say more. Both fence the replica. Likewise, a range whose re-read is
still short is judged a bad range at that position. Only a file shorter than
STATX reported can cause that.

To close it: decide whether read errors at recovery end `FAILED`. If so,
report a superblock read that fails twice, and a re-read that stays
short, as `FAILED`.
