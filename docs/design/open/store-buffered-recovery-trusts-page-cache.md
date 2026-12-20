# A buffered recovery can take for durable what only the page cache holds

Kind: bug
Affects: `src/io/store.c`

It needs `direct_io` 0. The default, `O_DIRECT`, keeps no log data in the
page cache.

When the writeback of a buffered page fails, Linux can mark the page clean
and report the error to one flush only. A later read still finds the data in
the cache, and a later flush succeeds without writing it. Recovery trusts
both:

- **The recovered prefix.** The process that ran before saw its flush fail,
  and ended before it had written the data again
  (decisions/failed-flush-writes-again). The next start reads the records from the cache,
  and its own flush succeeds. `durable` then covers records that are not on
  media.
- **A flush made again.** An open repeats an FDATASYNC that failed with a
  shortage or for lack of room (decisions/an-open-waits-for-resources). When
  that error came from a writeback, the second flush proves nothing about
  the pages of the first: the recovered prefix, or the superblock of the new
  run.

A power loss after that can take records the replica has acknowledged.
Failing the start instead of repeating the flush would not help, since the
next start reads the same cache. Nor would a new scan through the cache.

No test shows it: no test disk keeps in a cache what a failed flush lost, for
a later read to find.

To close it: make recovery read the log from the media in buffered mode too,
for example through a descriptor opened `O_DIRECT`, so that it judges only
what is there. After a failed flush, scan again that way, and write the
superblock again before its flush is repeated. Or remove `direct_io` 0.
