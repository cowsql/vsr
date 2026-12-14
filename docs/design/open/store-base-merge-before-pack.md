# A base file's records change the client table before its transaction packs

Kind: gap
Affects: `src/io/store.c`, `src/io/store.h`

A RESTORE, or a PUBLISH of a snapshot other than the latest capture and
the current base, is held while the snapshot module loads its clients
file (decisions/base-files). The comment on `vsr_io_store_base_begin` in
`src/io/store.h` says the merge then applies once `base_resume` packs the
transaction. The code applies part of it at once:

- `vsr_io_store_base_record` replaces an entry's `current` with the
  file's record (sequence 0, the new file's offset) when the file's
  number is greater, and inserts an entry for a client the table doesn't
  hold.
- Only the entries' `base_offset` and `client_base` wait for the packing
  (`base_apply`).

LOADs are answered at once, never behind a held STORE. A CLIENT load in
that window finds a record of sequence 0 that the log doesn't hold:

- for an entry with no base offset (one the file inserted, or one whose
  record only the log held), `base_offset` is unset, and
  `resolve_client` completes the load `CORRUPT`;
- for an entry with an older base, `base_offset` still names the older
  file's record, and the load reads it, a record with a lower number than
  the table's.

The inserted entries also count against `max_clients` from then on, so
admission can refuse a client while the transaction is held. If the
transaction then fails, the store fences, so a failed load leaves nothing
behind.

No test drives a CLIENT load or an admission between `base_record` and
`base_resume`. Whether the core issues a CLIENT load while such a
transaction is held is not shown.

To close it: stage the file's records in `next_offset` and a staged
number, and replace `current` in `base_apply`. Or complete a CLIENT load
`RETRY` while a base load is under way. Then correct the comment.
