# A foreign base that lacks a record freed under the previous base

Kind: question
Affects: `src/io/store.c`, `src/io/snapshot.c`

When a segment is freed under a client base, the client records it held can
be read only from that base file. `base_apply` points each entry at the new
base file's offset. For a file the store did not capture itself (a fetched
or loaded one), an entry the file does not cover keeps no offset.
`base_apply` then lowers `client_base` below that entry's record, but the
record's slot may already be free. Its CLIENT load then ends `CORRUPT`
(`resolve_client`: only a base file held it, and none does). The store also
serves from the base file records that the old base held and the log no
longer does (decisions/base-files).

An own capture copies such records from the old base
(`vsr_io_store_snapshot_clients`), so it covers them. It is not settled
whether the core can publish a foreign base that omits a client the
previous base covered.

To close it: show from the core that a published base covers every client
of the base before it, or have the store keep the previous base file
until the new one covers its entries.
