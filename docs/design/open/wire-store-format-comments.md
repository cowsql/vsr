# Two store comments in `src/io/wire.h` misstate superblock writes and the scan

Kind: doc
Affects: `src/io/wire.h`

The comments above the store's structs in `src/io/wire.h` disagree with
the store (docs/design/io/store-format.md):

- Above `struct vsr_io_wire_superblock`: "Written at creation, when the
  start segment changes, and when slots grow". The store also writes a
  superblock at recovery, once it packs the IDENTITY change of
  transaction 1, whenever a slot frees (even when the start segment stays
  the same), and for the idle floor (decisions/log-format,
  decisions/durable-floor).
- Above `struct vsr_io_wire_record`: "when fewer than 8 bytes remain in a
  block they are zero and the scanner skips to the next block without a
  marker". Records, headers and blocks are all multiples of 8, so a block
  never ends with 1 to 7 spare bytes (`ring_pad` asserts a PAD of at least
  8), and the scanner has no such skip.
- The same comment says the scanner "stops" at a bad header at a block
  boundary. Such a header ends the chain's walk of one segment, and the
  chain goes on in the successor (decisions/recovery-successor-rule).

Both comments also cite `docs/io-implementation.md`, "Store format" and
"Recovery", whose content is now in `docs/design/io/store-format.md`.

To close it: correct the three sentences as above and cite the design doc.
