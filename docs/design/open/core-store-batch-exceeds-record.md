# A primary's STORE can exceed the store's record limit

Kind: bug
Affects: `src/protocol.c`

How it shows: `tests/fuzzy/iocluster` fails I4 before its first crash when
the drawn `batch_entries` times `command_bytes` is above `message_bytes`
and several clients ask at once. The primary's store fails its STORE with
`VSR_IO_FAILED` and fences, and the replica fails with
`VSR_FAILURE_STORAGE`, status `VSR_IO_FAILED`, on a STORE. Replay, from a
build directory:

```sh
./tests/fuzzy/iocluster 4 1 200 trace 0
```

(4 members, `VSR_DURABLE`, `batch_entries` 13, `command_bytes` 64,
`message_bytes` 128, five clients). Seeds 6, 10, 11 and 13 of profiles 0
and 1 fail the same way. Under flag 2 `message_bytes` is one command and its
manifest (`iow_largest_command`), so a seed with `batch_entries` above 1 and
several clients meets it, at any step: seeds 1, 2, 5, 7, 8, 9, 10 and 14 of
profile 2 do, and seed 7 passes with `batch_entries` set to 1. Replay:

```sh
./tests/fuzzy/iocluster 7 1 200 trace 2
```

Why: the STORE that `src/protocol.c` builds for the entries it appends
(the store poll that takes `written_end` up to `log_end`) packs up to
`batch_entries` entries and doesn't bound their command bytes. Every other
batch of entries stops at `message_bytes` of payload: the follower's STORE
of what it moved, PREPARE batches and log loads
([core/log.md](../core/log.md)). The store sizes its records for that:
`vsr_io_codec_record_limit` counts `message_bytes` of APPEND payload
([io/store-format.md](../io/store-format.md) "The record limit"), so a
record with more is refused as one no core within its limits produces.
The limits pass `vsr_layout`, since `docs/vsr-api.md` asks only that
`message_bytes` hold one command and one manifest. With the same draws and
`message_bytes` raised to `batch_entries` times `command_bytes`, seeds 4
and 6 pass.

What would close it: the primary's appending STORE stops at `message_bytes`
of payload, as the follower's does, with a regression test of a primary
that takes more than `message_bytes` of commands at once; or the record
limit counts what the core may pack. `make check` runs iocluster's seeds 3,
11 and 12 of profiles 2 and 1175, which don't meet it.
