# A source serves a damaged clients file raw

Kind: gap
Affects: `src/io/snapshot.c`

A serve opens the clients file and streams its bytes as they are. The reader
does not check the served bytes. If the source's own file is damaged, every
fetch from it fails verification and ends `FAILED`
(decisions/snapshot-fetch), until discovery picks another source. The source
learns of the damage only when it reads the file itself: a base load of it,
a store CLIENT load of one of its records while it is the base, or a
capture's read of a record only it holds.

To close it: verify on serve by running the reader over the served bytes,
and end the serve `NOT_FOUND`, or report a local `CORRUPT`, on failure.
