# A read reporting more bytes than asked is parsed as data

Kind: bug
Affects: `src/io/snapshot.c`

A load of a clients file checks each READ's result only against the room
left in the reader's slab (`load_done`, `STEP_READ`), not against the
length it asked for. The capture writer's cold read (`writer_done`)
likewise checks its result against the slab's size, not the length
asked. A read that reports more bytes than asked but fits the slab is
parsed as data. In a load, the bytes past the trailer then fail it
`CORRUPT`, though the result is an I/O error that should fail `FAILED`.

To close it: compare each READ's result with the length asked, and fail
`FAILED` with `-EIO` when it is larger.
