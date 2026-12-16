# A CLIENT or REQUEST load can answer from another revision instead of RETRY

Kind: bug
Affects: `src/io/store.c`

Found by reading the code; no test keeps it.

A CLIENT or REQUEST load whose answer a later change rewrote should
complete `RETRY` (decisions/one-client-record-version). Three cases complete
`OK` instead:

- **CLIENT after a RESTORE.** `resolve_client` returns an empty result for
  a client with no entry or no record before it compares the load's
  sequence with `restored`. A load older than a RESTORE that left the
  client without a record is told that the client completed nothing.
- **REQUEST after a TRUNCATE, TRIM or RESTORE.** `resolve_request` does the
  same before it compares with `reindexed`, when the change left the client
  with no retained op.
- **CLIENT after a PUBLISH of a file this store didn't capture.** A file's
  greater number replaces the entry's record with a file-only one, whose
  sequence is 0. A PUBLISH doesn't set `restored`, so a load older than it
  is answered with the file's record.

After a RESTORE the core doesn't act on the answer. It starts no route load
while a RESTORE is emitted and not yet safe, and once it is safe the new
history generation starts every route again from its CLIENT load
(`load_route` and `route_load_complete` in `src/protocol.c`). Whether a
route can act on such an answer after a TRUNCATE or a PUBLISH is not
established.

To close it: compare the sequences before returning an empty result, and
have a PUBLISH that replaces records make older CLIENT loads `RETRY`, with a
unit test for each case.
