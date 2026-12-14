# The store is plain files laid out like a device

Governs: `src/io/store.c`, `include/vsr-io.h`
Formerly: io-design 6

A group's store is files in its directory, never a block device. The log
is one preallocated file, `log`, laid out the way a device would be: the
two superblocks A and B, then a ring of fixed-size segment slots that the
file grows into by fallocate up to `max_segments`. Beside it, each retained
checkpoint has one small `clients-<id>` file
(decisions/client-table-files).

The layout is the one a block device would take at a fixed size, so a
block device can replace the log file later without a format change. That
needs a different open call and a metadata area for the clients files,
and neither is built.

Why: files are simple now, and the device-style layout keeps the format
ready for a block device without paying for one today.

Rejected:

- One file per segment: the device layout is what lets a block device
  replace the file unchanged.
- Block devices in the first version: a different open call and a
  metadata area for the checkpoint files, with no user yet.
