# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"
Tests: `tests/unit/store.c`, `tests/integration/uring_faults.c`, `tests/fuzzy/recovery.c`

The store's on-disk format and its recovery are in
[store-format.md](store-format.md).

Status: not yet migrated. The store's design is still in
`docs/io-design.md` section 6 "Store", "Write path", "Replicated mode",
"Indexes" and "Tunables", and in `docs/io-implementation.md` section 3
"Modules", "Store", and sections 6.1 "Tail ring and extents", 6.2 "Write
pipeline" and 6.3 "Indexes".
