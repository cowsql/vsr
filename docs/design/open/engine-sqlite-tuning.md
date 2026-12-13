# No tuning yet for the replicated SQLite database

Kind: gap
Affects: `include/vsr-io.h`

The I/O host is generic. The application that motivated it, a replicated
SQLite database, is out of scope until the generic layer exists. Nothing in
the repository is tuned for it yet: not the limits, not the slab sizes, not
the store's options, nor the client and request shapes.

A pass measured against that application's real workload would close it.
Where defaults or options change, they go in `include/vsr-io.h`.
