# Three codec functions have no caller in the library

Kind: question
Affects: `src/io/codec.c`, `src/io/codec.h`, `src/io/snapshot.c`

Only the tests call these functions of `src/io/codec.h`:

- `vsr_io_codec_put_clients_record` and `vsr_io_codec_clients_record_bytes`
  encode and size one record of a clients file. The snapshot writer in
  `src/io/snapshot.c` builds the file's records itself. It copies each
  client record's bytes out of the store's CLIENTS payload, then appends
  their CRC32C. This repeats the record rule that the codec's function
  holds.
- `vsr_io_codec_get_entries` decodes an array of entries. The store's LOAD
  path uses `vsr_io_codec_get_entry_at`. `tests/fuzzy/entry.c` uses
  `get_entries` as the reference that `get_entry_at` must agree with.

A function with no caller in the library can drift from the code that
does the work. For the clients file, the codec's encoder and the snapshot
writer could disagree on a record's bytes without any library path showing
it.

Still to choose: either have the snapshot writer use the codec's record
encoder, or move the clients record rule into one place the writer calls.
Then remove what stays unused, or keep `get_entries` as a test reference
and say so in `src/io/codec.h`.
