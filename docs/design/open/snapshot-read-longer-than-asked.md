# A base load parses as data the bytes a read reports beyond what it asked

Kind: bug
Affects: `src/io/snapshot.c`

A base load asks each READ for the room left in the reader's slab, or for
the bytes left before the file's size when fewer. `load_done`
(`STEP_READ`) checks the result only against the room left in the slab,
not against the length it asked. A last read that reports more bytes than
asked, but fits the slab, is parsed as data: the bytes past the trailer
then fail the load `CORRUPT`, though the result is an I/O error that
should fail `FAILED`.

The capture writer's cold read (`writer_done`) is not affected. A read of
a base-file record asks for a whole slab, so its check against the slab's
size is the check against the length asked. A read of a log record asks
for the record's block-aligned range, and only the record's own bytes,
which the result must cover, are parsed.

To close it: compare each load READ's result with the length asked, and
fail `FAILED` with `-EIO` when it is larger.
